/*
 * SomnoTrace - Host tests for the Project S upload v2 client against a fake server
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 * A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

/* A small in-memory emulation of the upload v2 server (§9.2–§9.6) and of S3's
 * conditional, checksummed PUT, with fault injection.  It plays the routes
 * the device uses so projects_proto.c is exercised end to end: init, PUT,
 * re-mint, seal, receipt, status and activation. */

#include "projects_proto.h"
#include "projects_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "cJSON.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ── Fake server ──────────────────────────────────────────────────── */

#define MAXB 16
#define MAXU 16

typedef struct {
    char id[27];
    char unit_id[27];
    int  revision;
    char slots[3][12];
    char sha[3][48];
    long size[3];
    bool staged[3];
    int  n;
    bool sealed;
    char receipt[27];
} batch_t;

typedef struct { char unit_id[27]; int revision; char content[200]; } unit_t;
typedef struct { char id[27]; char unit_id[27]; int revision; char content[200]; char state[12]; } receipt_t;

static struct {
    batch_t b[MAXB]; int nb;
    unit_t  u[MAXU]; int nu;
    receipt_t r[MAXB]; int nr;
    struct { char key[27]; char batch[27]; char receipt[27]; } idem[MAXB]; int ni;
    int  next_id;
    /* knobs */
    int  fail_api[8]; int n_fail_api; int fail_api_retry_after;
    int  put_403_once, put_baddigest, put_412_pre, put_changed;
    bool ppg_ok, paused, revoked, offer_evil_header, offer_bad_len;
    bool reject_next;   /* the next validation rejects with schema_invalid */
    bool expire_batches;
    /* observations */
    int  api_calls, put_calls, sleeps, slept[16];
    char last_activate[256];
    char last_init[1024];
} S;

static void srv_reset(void)
{
    memset(&S, 0, sizeof(S));
    S.ppg_ok = true;
}

static void new_id(char out[27])
{
    snprintf(out, 27, "%026d", ++S.next_id);
    for (int i = 0; i < 26; i++) out[i] = (char)('a' + (out[i] - '0'));   /* [a-j] */
}

static char *sdup(const char *s) { char *p = malloc(strlen(s) + 1); strcpy(p, s); return p; }

static char *err(const char *code) {
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"error\":{\"code\":\"%s\",\"message\":\"x\"}}", code);
    return sdup(buf);
}

static batch_t *find_batch(const char *id)
{
    for (int i = 0; i < S.nb; i++) if (strcmp(S.b[i].id, id) == 0) return &S.b[i];
    return NULL;
}

static receipt_t *find_receipt(const char *id)
{
    for (int i = 0; i < S.nr; i++) if (strcmp(S.r[i].id, id) == 0) return &S.r[i];
    return NULL;
}

static char *puts_json(batch_t *b, int code)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "disposition", "upload");
    cJSON_AddStringToObject(o, "batch_id", b->id);
    cJSON_AddStringToObject(o, "expires_at", "2030-01-01T00:00:00Z");
    cJSON *arr = cJSON_AddArrayToObject(o, "puts");
    for (int i = 0; i < b->n; i++) {
        cJSON *p = cJSON_CreateObject();
        char url[160], len[24];
        snprintf(url, sizeof(url), "https://staging.s3.test/s/%s/%s?X-Amz-Signature=%d", b->id, b->slots[i], code);
        snprintf(len, sizeof(len), "%ld", S.offer_bad_len ? b->size[i] + 1 : b->size[i]);
        cJSON_AddStringToObject(p, "slot", b->slots[i]);
        cJSON_AddStringToObject(p, "url", url);
        cJSON *h = cJSON_AddObjectToObject(p, "headers");
        cJSON_AddStringToObject(h, "Content-Type", "application/octet-stream");
        cJSON_AddStringToObject(h, "Content-Length", len);
        cJSON_AddStringToObject(h, "x-amz-checksum-sha256", b->sha[i]);
        cJSON_AddStringToObject(h, "If-None-Match", "*");
        if (S.offer_evil_header) cJSON_AddStringToObject(h, "X-Forwarded-Host", "evil");
        cJSON_AddItemToArray(arr, p);
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

static char *sealed_json(const char *receipt)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"receipt_id\":\"%s\",\"state\":\"sealed\"}", receipt);
    return sdup(buf);
}

static void content_of(cJSON *files, char *out, size_t cap)
{
    out[0] = '\0';
    cJSON *f;
    cJSON_ArrayForEach(f, files) {
        strncat(out, cJSON_GetObjectItem(f, "slot")->valuestring, cap - strlen(out) - 1);
        strncat(out, cJSON_GetObjectItem(f, "sha256")->valuestring, cap - strlen(out) - 1);
    }
}

static int srv_init(const char *json, char **resp)
{
    snprintf(S.last_init, sizeof(S.last_init), "%s", json);
    cJSON *j = cJSON_Parse(json);
    cJSON *unit = cJSON_GetObjectItem(j, "unit");
    cJSON *files = cJSON_GetObjectItem(j, "files");
    const char *key = cJSON_GetObjectItem(j, "idempotency_key")->valuestring;
    const char *uid = cJSON_GetObjectItem(unit, "unit_id")->valuestring;
    int rev = cJSON_GetObjectItem(unit, "revision")->valueint;
    cJSON *session = cJSON_GetObjectItem(unit, "session");
    if (!strcmp(cJSON_GetObjectItem(unit, "kind")->valuestring, "cpap")) {
        CHECK(cJSON_IsObject(session) && cJSON_GetArraySize(session) == 3);
        CHECK(cJSON_IsString(cJSON_GetObjectItem(session, "start_reason")));
        CHECK(cJSON_IsString(cJSON_GetObjectItem(session, "stop_reason")));
        CHECK(cJSON_IsBool(cJSON_GetObjectItem(session, "recovered")));
    } else {
        CHECK(!session);
    }
    int st = 200;
    if (!ps_is_id(key) || !ps_is_id(uid) || rev < 1 ||
        !cJSON_IsBool(cJSON_GetObjectItem(unit, "time_corrected"))) {
        *resp = err("invalid_request"); st = 400; goto out;
    }
    bool has_ppg = false;
    cJSON *f;
    cJSON_ArrayForEach(f, files) if (strcmp(cJSON_GetObjectItem(f, "slot")->valuestring, "raw_ppg") == 0) has_ppg = true;
    if (has_ppg && !S.ppg_ok) { *resp = err("ppg_not_permitted"); st = 403; goto out; }
    for (int i = 0; i < S.ni; i++) {
        if (strcmp(S.idem[i].key, key) != 0) continue;
        if (S.idem[i].receipt[0]) {
            char buf[128];
            snprintf(buf, sizeof(buf), "{\"disposition\":\"duplicate\",\"receipt_id\":\"%s\"}", S.idem[i].receipt);
            *resp = sdup(buf);
            goto out;
        }
        batch_t *b = find_batch(S.idem[i].batch);
        if (S.expire_batches) { *resp = err("batch_expired"); st = 409; goto out; }
        if (b->sealed) { *resp = sealed_json(b->receipt); st = 202; goto out; }
        *resp = puts_json(b, 0);
        goto out;
    }
    char content[200];
    content_of(files, content, sizeof(content));
    for (int i = 0; i < S.nu; i++) {
        if (strcmp(S.u[i].unit_id, uid) != 0) continue;
        if (rev < S.u[i].revision) { *resp = err("stale_revision"); st = 409; goto out; }
        if (rev == S.u[i].revision) {
            if (strcmp(content, S.u[i].content) != 0) { *resp = err("revision_conflict"); st = 409; goto out; }
            receipt_t *r = &S.r[S.nr++];
            new_id(r->id);
            strcpy(r->state, "duplicate");
            strcpy(S.idem[S.ni].key, key);
            strcpy(S.idem[S.ni++].receipt, r->id);
            char buf[128];
            snprintf(buf, sizeof(buf), "{\"disposition\":\"duplicate\",\"receipt_id\":\"%s\"}", r->id);
            *resp = sdup(buf);
            goto out;
        }
    }
    batch_t *b = &S.b[S.nb++];
    memset(b, 0, sizeof(*b));
    new_id(b->id);
    strcpy(b->unit_id, uid);
    b->revision = rev;
    cJSON_ArrayForEach(f, files) {
        strcpy(b->slots[b->n], cJSON_GetObjectItem(f, "slot")->valuestring);
        strcpy(b->sha[b->n], cJSON_GetObjectItem(f, "sha256")->valuestring);
        b->size[b->n] = (long)cJSON_GetObjectItem(f, "size")->valuedouble;
        b->n++;
    }
    strcpy(S.idem[S.ni].key, key);
    strcpy(S.idem[S.ni++].batch, b->id);
    *resp = puts_json(b, 0);
out:
    cJSON_Delete(j);
    return st;
}

static int srv_seal(batch_t *b, char **resp)
{
    if (b->sealed) { *resp = sealed_json(b->receipt); return 202; }
    for (int i = 0; i < b->n; i++) if (!b->staged[i]) { *resp = err("upload_incomplete"); return 409; }
    b->sealed = true;
    receipt_t *r = &S.r[S.nr++];
    new_id(r->id);
    strcpy(r->state, "sealed");
    strcpy(r->unit_id, b->unit_id);
    r->revision = b->revision;
    r->content[0] = '\0';
    for (int i = 0; i < b->n; i++) { strcat(r->content, b->slots[i]); strcat(r->content, b->sha[i]); }
    strcpy(b->receipt, r->id);
    *resp = sealed_json(r->id);
    return 202;
}

/* NightWorker: a sealed receipt is decided when it is first polled. */
static void srv_validate(receipt_t *r)
{
    if (strcmp(r->state, "sealed") != 0) return;
    if (S.reject_next) { strcpy(r->state, "rejected"); S.reject_next = false; return; }
    strcpy(r->state, "accepted");
    for (int i = 0; i < S.nu; i++) {
        if (strcmp(S.u[i].unit_id, r->unit_id) == 0) {
            S.u[i].revision = r->revision;
            strcpy(S.u[i].content, r->content);
            return;
        }
    }
    unit_t *u = &S.u[S.nu++];
    strcpy(u->unit_id, r->unit_id);
    u->revision = r->revision;
    strcpy(u->content, r->content);
}

static const char *STATUS_ACTIVE =
    "{\"state\":\"active\",\"installation_id\":\"iiiiiiiiiiiiiiiiiiiiiiiiii\","
    "\"destination_id\":\"dddddddddddddddddddddddddd\",\"expires_at\":\"2027-06-16T02:00:00Z\","
    "\"protocol\":2,\"accept\":{\"cpap\":true,\"ox\":true,\"ppg\":true,\"ppg_min_end\":\"2026-09-21T00:00:00Z\"},"
    "\"hw_key\":\"cZuR8vdKvLJfE2WcCvQahehZxan4JVCs2_azjGirGiE\",\"hw_key_v\":1,"
    "\"limits\":{\"max_file\":{\"overview\":8388608,\"flow\":33554432,\"vitals\":8388608,\"raw_ppg\":33554432,"
    "\"settings\":16384},\"max_open_batches\":4,\"put_url_seconds\":900}}";

static int fake_api(void *ctx, const char *method, const char *path, const char *json,
                    char **resp, int *retry_after)
{
    (void)ctx;
    S.api_calls++;
    *resp = NULL;
    *retry_after = -1;
    if (S.n_fail_api > 0) {
        int st = S.fail_api[0];
        memmove(S.fail_api, S.fail_api + 1, sizeof(S.fail_api) - sizeof(int));
        S.n_fail_api--;
        if (st == 429) *retry_after = S.fail_api_retry_after;
        if (st > 0) *resp = err(st == 429 ? "too_many_batches" : "unavailable");
        return st;
    }
    if (S.revoked) { *resp = err("invalid_credential"); return 401; }
    if (strcmp(path, "/v2/device/activate") == 0) {
        snprintf(S.last_activate, sizeof(S.last_activate), "%s", json);
        cJSON *j = cJSON_Parse(json);
        const char *code = cJSON_GetObjectItem(j, "code")->valuestring;
        bool ok = strcmp(code, "ABCD1234") == 0;
        cJSON_Delete(j);
        if (!ok) { *resp = err("invalid_code"); return 401; }
        *resp = sdup(STATUS_ACTIVE);
        return 200;
    }
    if (strcmp(path, "/v2/device/status") == 0) { *resp = sdup(STATUS_ACTIVE); return 200; }
    if (S.paused) { *resp = err("upload_paused"); return 403; }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/v2/uploads") == 0) return srv_init(json, resp);
    char id[27];
    if (sscanf(path, "/v2/uploads/%26[a-z]/", id) == 1) {
        batch_t *b = find_batch(id);
        if (!b) { *resp = err("not_found"); return 404; }
        if (strstr(path, "/seal")) return srv_seal(b, resp);
        if (strstr(path, "/urls")) {
            if (b->sealed) { *resp = sealed_json(b->receipt); return 202; }
            *resp = puts_json(b, 1);
            return 200;
        }
    }
    if (sscanf(path, "/v2/receipts/%26[a-z]", id) == 1) {
        receipt_t *r = find_receipt(id);
        if (!r) { *resp = err("not_found"); return 404; }
        srv_validate(r);
        char buf[160];
        snprintf(buf, sizeof(buf), "{\"receipt_id\":\"%s\",\"state\":\"%s\"%s}", r->id, r->state,
                 strcmp(r->state, "rejected") == 0 ? ",\"reason\":\"schema_invalid\"" : "");
        *resp = sdup(buf);
        return 200;
    }
    *resp = err("not_found");
    return 404;
}

static bool hdr_value(const char *hdrs, const char *name, char *out, size_t cap)
{
    const char *p = strstr(hdrs, name);
    if (!p) return false;
    p += strlen(name) + 2;
    const char *e = strstr(p, "\r\n");
    size_t n = (size_t)(e - p);
    if (n >= cap) return false;
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

/* S3: signed length and checksum, If-None-Match, expiring URLs. */
static int fake_put(void *ctx, const char *url, const char *hdrs, const char *path, char **resp)
{
    (void)ctx;
    S.put_calls++;
    *resp = NULL;
    char id[27], slot[12];
    int sig = -1;
    if (sscanf(url, "https://staging.s3.test/s/%26[a-z]/%11[a-z_]?X-Amz-Signature=%d", id, slot, &sig) != 3)
        return 400;
    batch_t *b = find_batch(id);
    if (!b) return 404;
    int k = -1;
    for (int i = 0; i < b->n; i++) if (strcmp(b->slots[i], slot) == 0) k = i;
    if (k < 0) return 400;
    if (S.put_changed) { S.put_changed = 0; return PS_IO_CHANGED; }
    if (S.put_403_once && sig == 0) { S.put_403_once = 0; *resp = sdup("<Code>AccessDenied</Code>"); return 403; }
    char inm[8], len[24], sum[64];
    if (!hdr_value(hdrs, "If-None-Match", inm, sizeof(inm)) ||
        !hdr_value(hdrs, "Content-Length", len, sizeof(len)) ||
        !hdr_value(hdrs, "x-amz-checksum-sha256", sum, sizeof(sum))) return 400;
    if (S.put_412_pre) { b->staged[k] = true; S.put_412_pre = 0; }
    if (b->staged[k]) return 412;
    if (S.put_baddigest > 0) { S.put_baddigest--; *resp = sdup("<Code>BadDigest</Code>"); return 400; }
    uint8_t d[32];
    uint64_t size;
    char b64[48];
    if (!ps_sha256_file(path, d, &size)) return 500;
    ps_b64(d, 32, b64, sizeof(b64), false);
    if (strcmp(b64, sum) != 0) { *resp = sdup("<Code>BadDigest</Code>"); return 400; }
    if ((long)size != atol(len)) return 400;
    b->staged[k] = true;
    return 200;
}

static void fake_sleep(void *ctx, uint32_t s) { (void)ctx; if (S.sleeps < 16) S.slept[S.sleeps] = (int)s; S.sleeps++; }
static uint32_t fake_rand(void *ctx) { (void)ctx; static uint32_t x = 12345; x = x * 1103515245u + 12345u; return x >> 8; }

static const ps_io_t IO = { NULL, fake_api, fake_put, fake_sleep, fake_rand };

/* ── Fixtures ─────────────────────────────────────────────────────── */

static char dir[256];

static void write_file(const char *name, const char *content)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    fputs(content, f);
    fclose(f);
}

static char paths[4][320];

static void unit_cpap(ps_unit_t *u, const char *uid, int rev, const char *idem)
{
    memset(u, 0, sizeof(*u));
    snprintf(paths[0], sizeof(paths[0]), "%s/ov.snt", dir);
    snprintf(paths[1], sizeof(paths[1]), "%s/fl.snt", dir);
    u->kind = "cpap";
    CHECK(ps_session_set(u, "event", "event", false));
    u->unit_id = uid;
    u->revision = rev;
    strcpy(u->night, "2026-12-17");
    u->start_s = 1766011260;
    u->end_s = 1766038000;
    u->time_source = "ntp";
    strcpy(u->idem, idem);
    u->n_files = 2;
    u->files[0].slot = "overview"; u->files[0].path = paths[0];
    u->files[1].slot = "flow";     u->files[1].path = paths[1];
}

static void unit_ox(ps_unit_t *u, const char *uid, const char *idem, bool ppg)
{
    memset(u, 0, sizeof(*u));
    snprintf(paths[2], sizeof(paths[2]), "%s/vi.snt", dir);
    snprintf(paths[3], sizeof(paths[3]), "%s/pp.snt", dir);
    u->kind = "ox";
    u->unit_id = uid;
    u->revision = 1;
    strcpy(u->night, "2026-12-17");
    u->start_s = 1766011260;
    u->end_s = 1766038000;
    u->time_source = "rtc";
    strcpy(u->idem, idem);
    u->n_files = ppg ? 2 : 1;
    u->files[0].slot = "vitals";  u->files[0].path = paths[2];
    u->files[1].slot = "raw_ppg"; u->files[1].path = paths[3];
}

static const char *U1 = "uuuuuuuuuuuuuuuuuuuuuuuuua";
static const char *U2 = "uuuuuuuuuuuuuuuuuuuuuuuuub";
static const char *K1 = "kkkkkkkkkkkkkkkkkkkkkkkkka";
static const char *K2 = "kkkkkkkkkkkkkkkkkkkkkkkkkb";
static const char *K3 = "kkkkkkkkkkkkkkkkkkkkkkkkkc";
static const char *K4 = "kkkkkkkkkkkkkkkkkkkkkkkkkd";

/* ── Scenarios ────────────────────────────────────────────────────── */

static void test_happy_and_duplicate(void)
{
    srv_reset();
    write_file("ov.snt", "overview-1");
    write_file("fl.snt", "flow-1");
    ps_unit_t u;
    ps_result_t r;
    unit_cpap(&u, U1, 1, K1);
    CHECK(ps_unit_hash(&u));
    uint8_t original[sizeof(u.content)];
    memcpy(original, u.content, sizeof(original));
    CHECK(ps_session_set(&u, "heuristic", "interrupted", true));
    CHECK(ps_unit_hash(&u) && memcmp(original, u.content, sizeof(original)) != 0);
    CHECK(!ps_session_set(&u, "event", "event", true));
    CHECK(!ps_session_set(&u, "unknown", "standby", false));
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_INVALID && S.put_calls == 0);
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED && ps_is_id(r.receipt));
    CHECK(S.put_calls == 2 && S.sleeps == 0);
    CHECK(u.hashed && strlen(u.files[0].sha_b64) == 44);

    char receipt[27];
    strcpy(receipt, r.receipt);
    ps_receipt(&IO, receipt, &r);
    CHECK(r.o == PSO_ACCEPTED);

    /* Lost response replay: same idempotency key gives the same receipt. */
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED && strcmp(r.receipt, receipt) == 0);

    /* A new attempt at the same committed content is a duplicate: no PUT. */
    int puts = S.put_calls;
    unit_cpap(&u, U1, 1, K2);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_ACCEPTED && S.put_calls == puts);

    /* Same revision, different bytes: conflict; next revision goes through. */
    write_file("fl.snt", "flow-2");
    unit_cpap(&u, U1, 1, K3);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_CONFLICT && strcmp(r.reason, "revision_conflict") == 0);
    unit_cpap(&u, U1, 2, K4);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);
    ps_receipt(&IO, r.receipt, &r);
    CHECK(r.o == PSO_ACCEPTED);
    unit_cpap(&u, U1, 1, "kkkkkkkkkkkkkkkkkkkkkkkkke");
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_CONFLICT && strcmp(r.reason, "stale_revision") == 0);
}

static void test_put_faults(void)
{
    srv_reset();
    write_file("ov.snt", "overview-1");
    write_file("fl.snt", "flow-1");
    ps_unit_t u;
    ps_result_t r;

    /* 403 on an expired URL: re-mint once, then succeed. */
    S.put_403_once = 1;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);
    CHECK(S.put_calls == 3);

    /* The file changed size after hashing: stop, do not seal. */
    srv_reset();
    S.put_changed = 1;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_CHANGED);
    CHECK(S.nr == 0);

    /* 412: already staged, go to seal. */
    srv_reset();
    S.put_412_pre = 1;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);

    /* BadDigest once: recompute from the card, unchanged, retry. */
    srv_reset();
    S.put_baddigest = 1;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);

    /* BadDigest twice: terminal. */
    srv_reset();
    S.put_baddigest = 2;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_INVALID && strcmp(r.reason, "bad_digest") == 0);

    /* The file changed after hashing: S3 refuses the checksum, recompute shows it. */
    srv_reset();
    unit_cpap(&u, U1, 1, K1);
    CHECK(ps_unit_hash(&u));
    write_file("ov.snt", "overview-changed");
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_CHANGED);
    write_file("ov.snt", "overview-1");

    /* The device only sends the four signed headers, with its own length and checksum. */
    srv_reset();
    S.offer_evil_header = true;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_INVALID && S.put_calls == 0);
    srv_reset();
    S.offer_bad_len = true;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_INVALID && S.put_calls == 0);
}

static void test_api_dispositions(void)
{
    ps_unit_t u;
    ps_result_t r;
    write_file("ov.snt", "overview-1");
    write_file("fl.snt", "flow-1");
    write_file("vi.snt", "vitals-1");
    write_file("pp.snt", "ppg-1");

    srv_reset();
    S.revoked = true;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_STOP && r.http == 401);

    srv_reset();
    S.paused = true;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_PAUSE && strcmp(r.reason, "upload_paused") == 0);

    /* Raw PPG refused: the caller drops it and sends the vitals alone. */
    srv_reset();
    S.ppg_ok = false;
    unit_ox(&u, U2, K1, true);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_PPG_NOT_PERMITTED);
    uint8_t before[8];
    memcpy(before, u.content, 8);
    ps_unit_drop_ppg(&u);
    CHECK(u.n_files == 1 && memcmp(before, u.content, 8) != 0);
    strcpy(u.idem, K2);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);

    /* 503 twice, then fine: two short in-pass waits. */
    srv_reset();
    S.fail_api[0] = 503; S.fail_api[1] = -1; S.n_fail_api = 2;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);
    CHECK(S.sleeps == 2 && S.slept[0] >= 1 && S.slept[0] <= 30 && S.slept[1] >= 1 && S.slept[1] <= 60);

    /* Three failures: give up for this pass with a hold-off. */
    srv_reset();
    S.fail_api[0] = 500; S.fail_api[1] = 502; S.fail_api[2] = 504; S.n_fail_api = 3;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_TRANSIENT && r.retry_after_s >= 1 && r.retry_after_s <= 3600);
    CHECK(S.api_calls == 3);

    /* A long Retry-After is not slept inside the pass. */
    srv_reset();
    S.fail_api[0] = 429; S.n_fail_api = 1; S.fail_api_retry_after = 900;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_TRANSIENT && r.retry_after_s == 900 && S.sleeps == 0);

    /* Batch expired behind an idempotency key: restart with a new key. */
    srv_reset();
    unit_cpap(&u, U1, 1, K1);
    S.put_403_once = 0;
    ps_upload(&IO, &u, NULL, &r);
    S.b[0].sealed = false;
    S.expire_batches = true;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_RESTART);

    /* Over the advertised size: refused locally, nothing sent. */
    srv_reset();
    ps_status_t lim;
    memset(&lim, 0, sizeof(lim));
    lim.max_file[PS_LIM_FLOW] = 3;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, &lim, &r);
    CHECK(r.o == PSO_TOO_LARGE && S.api_calls == 0);

    /* Rejected after validation, and an unknown receipt. */
    srv_reset();
    S.reject_next = true;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    ps_receipt(&IO, r.receipt, &r);
    CHECK(r.o == PSO_REJECTED && strcmp(r.reason, "schema_invalid") == 0);
    ps_receipt(&IO, "zzzzzzzzzzzzzzzzzzzzzzzzzz", &r);
    CHECK(r.o == PSO_RESTART);
    ps_receipt(&IO, "bad", &r);
    CHECK(r.o == PSO_RESTART);
}

static void test_status_activate(void)
{
    srv_reset();
    ps_status_t st;
    char code[32];
    int http = ps_activate(&IO, "WRONG000", NULL, "1.2.3", 'a', &st, code, sizeof(code));
    CHECK(http == 401 && strcmp(code, "invalid_code") == 0);
    CHECK(ps_activate_classify(http, code, st.state) == PS_ACT_RES_WRONG_CODE);
    CHECK(strstr(S.last_activate, "\"replaces\":null") != NULL);
    CHECK(strstr(S.last_activate, "\"slot_hint\":\"a\"") != NULL);

    http = ps_activate(&IO, "ABCD1234", "rrrrrrrrrrrrrrrrrrrrrrrrrr", "1.2.3", 'b', &st, code, sizeof(code));
    CHECK(http == 200);
    CHECK(ps_activate_classify(http, code, st.state) == PS_ACT_RES_ACTIVE);
    CHECK(strcmp(st.installation_id, "iiiiiiiiiiiiiiiiiiiiiiiiii") == 0);
    CHECK(strcmp(st.destination_id, "dddddddddddddddddddddddddd") == 0);
    CHECK(strstr(S.last_activate, "\"replaces\":\"rrrrrrrrrrrrrrrrrrrrrrrrrr\"") != NULL);
    /* A replaces value that is not an ID is never forwarded. */
    ps_activate(&IO, "ABCD1234", "../../etc", "1.2.3", 'a', &st, code, sizeof(code));
    CHECK(strstr(S.last_activate, "\"replaces\":null") != NULL);

    http = ps_get_status(&IO, &st, code, sizeof(code));
    CHECK(http == 200 && st.accept_cpap && st.accept_ox && st.accept_ppg);
    CHECK(st.max_file[PS_LIM_FLOW] == 33554432 && st.max_file[PS_LIM_OVERVIEW] == 8388608);
    int64_t t;
    CHECK(ps_iso_parse("2026-09-21T00:00:00Z", &t) && st.ppg_min_end == t);
    CHECK(strcmp(st.expires_at, "2027-06-16T02:00:00Z") == 0);

    /* §11.7 key: decoded from base64url; absent or malformed means none. */
    static const uint8_t key_a[8] = { 0x71, 0x9b, 0x91, 0xf2, 0xf7, 0x4a, 0xbc, 0xb2 };
    CHECK(st.hw_key_v == 1 && memcmp(st.hw_key, key_a, sizeof(key_a)) == 0);
    CHECK(st.max_file[PS_LIM_SETTINGS] == 16384);

    ps_status_t p;
    CHECK(ps_status_parse("{\"state\":\"active\",\"hw_key\":\"c2hvcnQ\",\"hw_key_v\":1}", &p));
    CHECK(p.hw_key_v == 0);
    CHECK(ps_status_parse("{\"state\":\"active\",\"hw_key\":\"cZuR8vdKvLJfE2WcCvQahehZxan4JVCs2_azjGirGiE\","
                          "\"hw_key_v\":0}", &p));
    CHECK(p.hw_key_v == 0);
    CHECK(ps_status_parse("{\"state\":\"pending\",\"pending_expires_at\":\"2026-12-18T10:10:00Z\"}", &p));
    CHECK(strcmp(p.state, "pending") == 0 && !p.accept_cpap && p.installation_id[0] == '\0');
    CHECK(ps_status_parse("{\"state\":\"active\",\"installation_id\":\"NOT-AN-ID\",\"accept\":{\"ppg\":true}}", &p));
    CHECK(p.installation_id[0] == '\0' && !p.accept_ppg);   /* no ppg_min_end: no raw PPG */
    CHECK(!ps_status_parse("not json", &p));
}

/* family, source and the settings slot travel in init only when known. */
static void test_typed_fields(void)
{
    srv_reset();
    write_file("ov.snt", "overview-t");
    write_file("fl.snt", "flow-t");
    write_file("se.json", "{\"schema\":\"settings/1\",\"mode\":\"cpap\",\"pressure_set\":9.0,"
               "\"pressure_min\":null,\"pressure_max\":null,\"epr\":2,\"ramp_min\":0,\"mask\":null}");
    ps_unit_t u;
    ps_result_t r;
    unit_cpap(&u, U1, 1, K1);
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED);
    CHECK(strstr(S.last_init, "\"family\"") == NULL && strstr(S.last_init, "\"source\"") == NULL);
    CHECK(strstr(S.last_init, "\"settings\"") == NULL);

    char sp[320];
    snprintf(sp, sizeof(sp), "%s/se.json", dir);
    unit_cpap(&u, U1, 2, K2);
    u.family = "airsense11";
    strcpy(u.hw, "wwbuyaeqhiynqt5a7bncvu5uy6");
    u.hw_v = 1;
    u.files[u.n_files++] = (ps_file_t){ .slot = "settings", .path = sp };
    ps_upload(&IO, &u, NULL, &r);
    CHECK(r.o == PSO_SEALED && S.put_calls == 5);
    CHECK(strstr(S.last_init, "\"family\":\"airsense11\"") != NULL);
    CHECK(strstr(S.last_init, "\"source\":{\"hw\":\"wwbuyaeqhiynqt5a7bncvu5uy6\",\"v\":1}") != NULL);
    CHECK(strstr(S.last_init, "{\"slot\":\"settings\"") != NULL);

    /* A malformed coded ID is never sent. */
    unit_cpap(&u, U2, 1, K3);
    strcpy(u.hw, "NOT-A-CODE");
    u.hw_v = 1;
    ps_upload(&IO, &u, NULL, &r);
    CHECK(strstr(S.last_init, "\"source\"") == NULL);

    /* Over the advertised settings limit: refused before any PUT. */
    ps_status_t lim;
    memset(&lim, 0, sizeof(lim));
    lim.max_file[PS_LIM_SETTINGS] = 10;
    int puts = S.put_calls;
    unit_cpap(&u, U2, 2, K4);
    u.files[u.n_files++] = (ps_file_t){ .slot = "settings", .path = sp };
    ps_upload(&IO, &u, &lim, &r);
    CHECK(r.o == PSO_TOO_LARGE && S.put_calls == puts);
    remove(sp);
}

int main(void)
{
    snprintf(dir, sizeof(dir), "%s/ps_proto_XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 2; }
    test_happy_and_duplicate();
    test_put_faults();
    test_api_dispositions();
    test_status_activate();
    test_typed_fields();
    const char *names[] = { "ov.snt", "fl.snt", "vi.snt", "pp.snt" };
    for (int i = 0; i < 4; i++) {
        char p[320];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        remove(p);
    }
    rmdir(dir);
    printf("projects_proto_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
