/*
 * SomnoTrace - Project S upload v2 client protocol (transport-independent)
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

#include "projects_proto.h"
#include "projects_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"

const char *ps_outcome_name(ps_outcome_t o)
{
    static const char *const n[] = {
        "accepted", "sealed", "rejected", "invalid", "conflict", "too_large",
        "ppg_not_permitted", "restart", "stop", "pause", "transient", "changed",
    };
    return (unsigned)o < sizeof(n) / sizeof(n[0]) ? n[o] : "?";
}

static void copy_str(const cJSON *o, const char *key, char *out, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsString(v) && v->valuestring && strlen(v->valuestring) < cap) {
        memcpy(out, v->valuestring, strlen(v->valuestring) + 1);
    }
}

/* One request with the in-pass retry rule of §9.9: up to three attempts,
 * honouring Retry-After, exponential full jitter otherwise.  A wait longer
 * than PS_INPASS_MAX_WAIT_S ends the attempt; *hold_s says how long. */
static int call(const ps_io_t *io, const char *method, const char *path,
                const char *json, char **resp, char *code, size_t code_cap, int *hold_s)
{
    int st = -1;
    *hold_s = 0;
    for (int attempt = 0; attempt < PS_MAX_ATTEMPTS; attempt++) {
        int ra = -1;
        free(*resp);
        *resp = NULL;
        st = io->api(io->ctx, method, path, json, resp, &ra);
        ps_error_code(*resp, code, code_cap);
        if (ps_api_disposition(st, code) != PS_D_BACKOFF) return st;
        uint32_t wait = ps_backoff_s(attempt, ra, io->rand32(io->ctx));
        if (attempt == PS_MAX_ATTEMPTS - 1 || wait > PS_INPASS_MAX_WAIT_S) {
            *hold_s = (int)ps_backoff_s(PS_MAX_ATTEMPTS + attempt, ra, io->rand32(io->ctx));
            return st;
        }
        io->sleep_s(io->ctx, wait);
    }
    return st;
}

/* ── Status and activation ────────────────────────────────────────── */

bool ps_status_parse(const char *json, ps_status_t *out)
{
    memset(out, 0, sizeof(*out));
    cJSON *j = json ? cJSON_Parse(json) : NULL;
    if (!j) return false;
    copy_str(j, "state", out->state, sizeof(out->state));
    copy_str(j, "installation_id", out->installation_id, sizeof(out->installation_id));
    copy_str(j, "destination_id", out->destination_id, sizeof(out->destination_id));
    copy_str(j, "expires_at", out->expires_at, sizeof(out->expires_at));
    if (out->installation_id[0] && !ps_is_id(out->installation_id)) out->installation_id[0] = '\0';
    if (out->destination_id[0] && !ps_is_id(out->destination_id)) out->destination_id[0] = '\0';
    const cJSON *acc = cJSON_GetObjectItemCaseSensitive(j, "accept");
    if (cJSON_IsObject(acc)) {
        out->accept_cpap = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(acc, "cpap"));
        out->accept_ox = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(acc, "ox"));
        out->accept_ppg = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(acc, "ppg"));
        char iso[24] = "";
        copy_str(acc, "ppg_min_end", iso, sizeof(iso));
        if (!ps_iso_parse(iso, &out->ppg_min_end)) out->accept_ppg = false;
    }
    const cJSON *lim = cJSON_GetObjectItemCaseSensitive(j, "limits");
    const cJSON *mf = lim ? cJSON_GetObjectItemCaseSensitive(lim, "max_file") : NULL;
    static const char *const slots[PS_LIM_N] = {
        "overview", "flow", "vitals", "raw_ppg", "settings",
    };
    for (int i = 0; i < PS_LIM_N && mf; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(mf, slots[i]);
        if (cJSON_IsNumber(v) && v->valuedouble > 0) out->max_file[i] = (int64_t)v->valuedouble;
    }
    const cJSON *hk = cJSON_GetObjectItemCaseSensitive(j, "hw_key");
    const cJSON *hv = cJSON_GetObjectItemCaseSensitive(j, "hw_key_v");
    if (cJSON_IsString(hk) && cJSON_IsNumber(hv) && hv->valuedouble >= 1 &&
        hv->valuedouble <= 255 && hv->valuedouble == (double)(int)hv->valuedouble &&
        ps_b64url_decode(hk->valuestring, out->hw_key, sizeof(out->hw_key)))
        out->hw_key_v = (int)hv->valuedouble;
    else
        memset(out->hw_key, 0, sizeof(out->hw_key));
    cJSON_Delete(j);
    return out->state[0] != '\0';
}

int ps_get_status(const ps_io_t *io, ps_status_t *st, char *code, size_t code_cap)
{
    char *resp = NULL;
    int hold;
    memset(st, 0, sizeof(*st));
    int http = call(io, "GET", "/v2/device/status", NULL, &resp, code, code_cap, &hold);
    if (http >= 200 && http < 300 && !ps_status_parse(resp, st)) http = -1;
    free(resp);
    return http;
}

int ps_activate(const ps_io_t *io, const char *code_typed, const char *replaces,
                const char *fw, char slot_hint, ps_status_t *st, char *code, size_t code_cap)
{
    memset(st, 0, sizeof(*st));
    cJSON *b = cJSON_CreateObject();
    if (!b) return -1;
    char hint[2] = { slot_hint, '\0' };
    char fw32[33];
    snprintf(fw32, sizeof(fw32), "%s", fw ? fw : "");
    cJSON_AddStringToObject(b, "code", code_typed);
    if (replaces && ps_is_id(replaces)) cJSON_AddStringToObject(b, "replaces", replaces);
    else cJSON_AddNullToObject(b, "replaces");
    cJSON_AddStringToObject(b, "fw", fw32);
    cJSON_AddStringToObject(b, "slot_hint", hint);
    char *json = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    if (!json) return -1;

    /* No retry loop: a wrong code must reach the owner at once, and a lost
     * response is recovered by activating again (the server answers an
     * already-active credential with its status). */
    char *resp = NULL;
    int ra = -1;
    int http = io->api(io->ctx, "POST", "/v2/device/activate", json, &resp, &ra);
    cJSON_free(json);
    ps_error_code(resp, code, code_cap);
    if (http >= 200 && http < 300 && !ps_status_parse(resp, st)) http = -1;
    free(resp);
    return http;
}

/* ── Unit upload ──────────────────────────────────────────────────── */

bool ps_session_set(ps_unit_t *u, const char *start, const char *stop, bool recovered)
{
    u->session[0] = '\0';
    u->hashed = false;
    if (!start || !stop || (strcmp(start, "event") && strcmp(start, "heuristic")) ||
        (strcmp(stop, "event") && strcmp(stop, "standby") && strcmp(stop, "timeout") &&
         strcmp(stop, "interrupted")) || (recovered && strcmp(stop, "interrupted")))
        return false;
    int len = snprintf(u->session, sizeof(u->session),
                       "{\"start_reason\":\"%s\",\"stop_reason\":\"%s\",\"recovered\":%s}",
                       start, stop, recovered ? "true" : "false");
    return len > 0 && (size_t)len < sizeof(u->session);
}

static void content_digest(ps_unit_t *u)
{
    char buf[3 * (16 + PS_SHA_B64_LEN + 2) + sizeof(u->session)];
    size_t o = 0;
    for (int i = 0; i < u->n_files; i++) {
        o += (size_t)snprintf(buf + o, sizeof(buf) - o, "%s=%s\n",
                              u->files[i].slot, u->files[i].sha_b64);
    }
    uint8_t d[32];
    size_t n = strlen(u->session);
    memcpy(buf + o, u->session, n);
    ps_sha256(buf, o + n, d);
    memcpy(u->content, d, 8);
}

bool ps_unit_hash(ps_unit_t *u)
{
    for (int i = 0; i < u->n_files; i++) {
        uint8_t d[32];
        if (!ps_sha256_file(u->files[i].path, d, &u->files[i].size) || u->files[i].size == 0)
            return false;
        ps_b64(d, sizeof(d), u->files[i].sha_b64, sizeof(u->files[i].sha_b64), false);
    }
    content_digest(u);
    u->hashed = true;
    return true;
}

void ps_unit_drop_ppg(ps_unit_t *u)
{
    int w = 0;
    for (int i = 0; i < u->n_files; i++) {
        if (strcmp(u->files[i].slot, "raw_ppg") == 0) continue;
        if (w != i) u->files[w] = u->files[i];
        w++;
    }
    u->n_files = w;
    content_digest(u);
}

static int limit_index(const char *slot)
{
    static const char *const s[PS_LIM_N] = { "overview", "flow", "vitals", "raw_ppg", "settings" };
    for (int i = 0; i < PS_LIM_N; i++) if (strcmp(slot, s[i]) == 0) return i;
    return -1;
}

static char *init_body(const ps_unit_t *u)
{
    cJSON *b = cJSON_CreateObject();
    if (!b) return NULL;
    cJSON_AddStringToObject(b, "idempotency_key", u->idem);
    cJSON *unit = cJSON_AddObjectToObject(b, "unit");
    char start[24], end[24];
    ps_iso_utc(u->start_s, start, sizeof(start));
    ps_iso_utc(u->end_s, end, sizeof(end));
    cJSON_AddStringToObject(unit, "kind", u->kind);
    cJSON_AddStringToObject(unit, "unit_id", u->unit_id);
    cJSON_AddNumberToObject(unit, "revision", u->revision);
    cJSON_AddStringToObject(unit, "night", u->night);
    cJSON_AddStringToObject(unit, "start", start);
    cJSON_AddStringToObject(unit, "end", end);
    cJSON_AddStringToObject(unit, "time_source", u->time_source);
    if (u->session[0]) cJSON_AddRawToObject(unit, "session", u->session);
    cJSON_AddBoolToObject(unit, "time_corrected", strcmp(u->time_source, "corrected") == 0);
    if (u->family && u->family[0]) cJSON_AddStringToObject(unit, "family", u->family);
    if (ps_is_id(u->hw) && u->hw_v >= 1) {
        cJSON *src = cJSON_AddObjectToObject(unit, "source");
        cJSON_AddStringToObject(src, "hw", u->hw);
        cJSON_AddNumberToObject(src, "v", u->hw_v);
    }
    cJSON *files = cJSON_AddArrayToObject(b, "files");
    for (int i = 0; i < u->n_files; i++) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "slot", u->files[i].slot);
        cJSON_AddNumberToObject(f, "size", (double)u->files[i].size);
        cJSON_AddStringToObject(f, "sha256", u->files[i].sha_b64);
        cJSON_AddItemToArray(files, f);
    }
    char *json = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    return json;
}

static void set(ps_result_t *r, ps_outcome_t o, int http, const char *reason)
{
    r->o = o;
    r->http = http;
    if (reason && reason[0]) snprintf(r->reason, sizeof(r->reason), "%s", reason);
}

/* Map an API answer that is not a success onto an outcome. */
static void fail_from(ps_result_t *r, int http, const char *code, int hold, bool batch_route)
{
    switch (ps_api_disposition(http, code)) {
    case PS_D_UNIT_INVALID:      set(r, PSO_INVALID, http, code[0] ? code : "invalid_request"); break;
    case PS_D_STOP:              set(r, PSO_STOP, http, code); break;
    case PS_D_PAUSE:             set(r, PSO_PAUSE, http, code); break;
    case PS_D_PPG_NOT_PERMITTED: set(r, PSO_PPG_NOT_PERMITTED, http, code); break;
    case PS_D_CONFLICT:          set(r, PSO_CONFLICT, http, code); break;
    case PS_D_BATCH_EXPIRED:     set(r, PSO_RESTART, http, code); break;
    case PS_D_TOO_LARGE:         set(r, PSO_TOO_LARGE, http, code[0] ? code : "limit_exceeded"); break;
    case PS_D_NOT_FOUND:
        set(r, batch_route ? PSO_RESTART : PSO_TRANSIENT, http, "not_found");
        break;
    default:
        set(r, PSO_TRANSIENT, http, code[0] ? code : "network");
        r->retry_after_s = hold;
        break;
    }
}

/* Find the PUT for one slot and turn its signed headers into a request
 * block.  Only the four headers §9.4 signs are allowed, and the length and
 * checksum must be the ones this device declared for the slot. */
static bool put_headers(const cJSON *put, const ps_file_t *f, char *out, size_t cap)
{
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(put, "headers");
    if (!cJSON_IsObject(h)) return false;
    static const char *const allowed[] = {
        "Content-Type", "Content-Length", "x-amz-checksum-sha256", "If-None-Match",
    };
    bool have_len = false, have_sum = false;
    size_t o = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, h) {
        if (!cJSON_IsString(it) || !it->string) return false;
        bool ok = false;
        for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
            if (strcasecmp(it->string, allowed[i]) == 0) ok = true;
        }
        if (!ok || strpbrk(it->valuestring, "\r\n")) return false;
        if (strcasecmp(it->string, "Content-Length") == 0) {
            char want[24];
            snprintf(want, sizeof(want), "%llu", (unsigned long long)f->size);
            if (strcmp(it->valuestring, want) != 0) return false;
            have_len = true;
        }
        if (strcasecmp(it->string, "x-amz-checksum-sha256") == 0) {
            if (strcmp(it->valuestring, f->sha_b64) != 0) return false;
            have_sum = true;
        }
        int n = snprintf(out + o, cap - o, "%s: %s\r\n", it->string, it->valuestring);
        if (n < 0 || (size_t)n >= cap - o) return false;
        o += (size_t)n;
    }
    return have_len && have_sum;
}

static const cJSON *find_put(const cJSON *puts, const char *slot)
{
    const cJSON *p;
    cJSON_ArrayForEach(p, puts) {
        const cJSON *s = cJSON_GetObjectItemCaseSensitive(p, "slot");
        if (cJSON_IsString(s) && strcmp(s->valuestring, slot) == 0) return p;
    }
    return NULL;
}

/* Parse an init/re-mint answer: sealed batch, duplicate, or a PUT list. */
typedef enum { ANS_BAD = 0, ANS_PUTS, ANS_SEALED, ANS_DUPLICATE } answer_t;

static answer_t parse_answer(const char *body, cJSON **out, char *batch, char *receipt)
{
    *out = NULL;
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    if (!j) return ANS_BAD;
    char disp[16] = "", state[16] = "";
    copy_str(j, "disposition", disp, sizeof(disp));
    copy_str(j, "state", state, sizeof(state));
    copy_str(j, "receipt_id", receipt, PS_ID_LEN + 1);
    copy_str(j, "batch_id", batch, PS_ID_LEN + 1);
    answer_t a = ANS_BAD;
    if (strcmp(disp, "duplicate") == 0 && ps_is_id(receipt)) a = ANS_DUPLICATE;
    else if (strcmp(state, "sealed") == 0 && ps_is_id(receipt)) a = ANS_SEALED;
    else if (strcmp(disp, "upload") == 0 && ps_is_id(batch) &&
             cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(j, "puts"))) a = ANS_PUTS;
    if (a == ANS_PUTS) *out = j;
    else cJSON_Delete(j);
    return a;
}

static void seal(const ps_io_t *io, const char *batch, ps_result_t *r)
{
    char path[80], code[32];
    char *resp = NULL;
    int hold;
    snprintf(path, sizeof(path), "/v2/uploads/%s/seal", batch);
    int http = call(io, "POST", path, "{}", &resp, code, sizeof(code), &hold);
    if (http >= 200 && http < 300) {
        cJSON *j = cJSON_Parse(resp ? resp : "");
        char receipt[PS_ID_LEN + 1] = "";
        if (j) copy_str(j, "receipt_id", receipt, sizeof(receipt));
        cJSON_Delete(j);
        if (ps_is_id(receipt)) {
            memcpy(r->receipt, receipt, sizeof(receipt));
            set(r, PSO_SEALED, http, NULL);
        } else {
            set(r, PSO_TRANSIENT, http, "bad_response");
        }
    } else {
        fail_from(r, http, code, hold, true);
    }
    free(resp);
}

/* PUT one file, with the re-mint, BadDigest and back-off rules.  Returns
 * true when the object is staged (2xx or 412); false with *r set otherwise. */
static bool put_one(const ps_io_t *io, const char *batch, cJSON *put, ps_file_t *f, ps_result_t *r)
{
    char hdrs[512];
    bool reminted = false, recomputed = false;
    cJSON *fresh = NULL;
    for (int attempt = 0; attempt < PS_MAX_ATTEMPTS + 2; attempt++) {
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(put, "url");
        if (!cJSON_IsString(url) || strncmp(url->valuestring, "https://", 8) != 0 ||
            !put_headers(put, f, hdrs, sizeof(hdrs))) {
            set(r, PSO_INVALID, 0, "bad_put_offer");
            cJSON_Delete(fresh);
            return false;
        }
        char *body = NULL;
        int st = io->put(io->ctx, url->valuestring, hdrs, f->path, &body);
        if (st == PS_IO_CHANGED) {
            free(body);
            set(r, PSO_CHANGED, 0, "file_changed");
            cJSON_Delete(fresh);
            return false;
        }
        ps_put_disp_t d = ps_put_disposition(st, body);
        free(body);
        switch (d) {
        case PS_PUT_OK:
        case PS_PUT_EXISTS:
            cJSON_Delete(fresh);
            return true;
        case PS_PUT_REMINT: {
            if (reminted) {
                set(r, PSO_TRANSIENT, st, "put_forbidden");
                cJSON_Delete(fresh);
                return false;
            }
            reminted = true;
            char path[80], code[32], b2[PS_ID_LEN + 1] = "", rc[PS_ID_LEN + 1] = "";
            char *resp = NULL;
            int hold;
            snprintf(path, sizeof(path), "/v2/uploads/%s/urls", batch);
            int http = call(io, "POST", path, "{}", &resp, code, sizeof(code), &hold);
            if (!(http >= 200 && http < 300)) {
                free(resp);
                fail_from(r, http, code, hold, true);
                cJSON_Delete(fresh);
                return false;
            }
            cJSON *j = NULL;
            answer_t a = parse_answer(resp, &j, b2, rc);
            free(resp);
            if (a == ANS_SEALED || a == ANS_DUPLICATE) {
                /* Someone (a lost earlier response) already sealed it. */
                memcpy(r->receipt, rc, sizeof(rc));
                set(r, a == ANS_SEALED ? PSO_SEALED : PSO_ACCEPTED, http, NULL);
                cJSON_Delete(fresh);
                return false;
            }
            const cJSON *np = (a == ANS_PUTS) ? find_put(cJSON_GetObjectItemCaseSensitive(j, "puts"), f->slot) : NULL;
            if (!np) {
                cJSON_Delete(j);
                set(r, PSO_TRANSIENT, http, "bad_response");
                cJSON_Delete(fresh);
                return false;
            }
            cJSON_Delete(fresh);
            fresh = cJSON_Duplicate(np, true);
            cJSON_Delete(j);
            if (!fresh) {
                set(r, PSO_TRANSIENT, http, "no_memory");
                return false;
            }
            put = fresh;
            continue;
        }
        case PS_PUT_BAD_DIGEST: {
            uint8_t d32[32];
            uint64_t size = 0;
            char sha[PS_SHA_B64_LEN + 1];
            if (recomputed) {
                set(r, PSO_INVALID, st, "bad_digest");
                cJSON_Delete(fresh);
                return false;
            }
            recomputed = true;
            if (!ps_sha256_file(f->path, d32, &size)) {
                set(r, PSO_TRANSIENT, st, "read_failed");
                cJSON_Delete(fresh);
                return false;
            }
            ps_b64(d32, sizeof(d32), sha, sizeof(sha), false);
            if (size != f->size || strcmp(sha, f->sha_b64) != 0) {
                set(r, PSO_CHANGED, st, "file_changed");
                cJSON_Delete(fresh);
                return false;
            }
            continue;
        }
        case PS_PUT_TERMINAL:
            set(r, PSO_INVALID, st, "put_rejected");
            cJSON_Delete(fresh);
            return false;
        case PS_PUT_BACKOFF:
        default: {
            uint32_t wait = ps_backoff_s(attempt, -1, io->rand32(io->ctx));
            if (attempt >= PS_MAX_ATTEMPTS - 1 || wait > PS_INPASS_MAX_WAIT_S) {
                set(r, PSO_TRANSIENT, st, "put_failed");
                r->retry_after_s = (int)ps_backoff_s(PS_MAX_ATTEMPTS + attempt, -1, io->rand32(io->ctx));
                cJSON_Delete(fresh);
                return false;
            }
            io->sleep_s(io->ctx, wait);
            continue;
        }
        }
    }
    set(r, PSO_TRANSIENT, 0, "put_failed");
    cJSON_Delete(fresh);
    return false;
}

void ps_upload(const ps_io_t *io, ps_unit_t *u, const ps_status_t *limits, ps_result_t *r)
{
    memset(r, 0, sizeof(*r));
    if ((strcmp(u->kind, "cpap") == 0) != (u->session[0] != '\0')) {
        set(r, PSO_INVALID, 0, "invalid_session");
        return;
    }
    if (!u->hashed && !ps_unit_hash(u)) {
        set(r, PSO_TRANSIENT, 0, "read_failed");
        return;
    }
    for (int i = 0; limits && i < u->n_files; i++) {
        int k = limit_index(u->files[i].slot);
        if (k >= 0 && limits->max_file[k] > 0 && (int64_t)u->files[i].size > limits->max_file[k]) {
            set(r, PSO_TOO_LARGE, 0, "limit_exceeded");
            return;
        }
    }

    char *json = init_body(u);
    if (!json) {
        set(r, PSO_TRANSIENT, 0, "no_memory");
        return;
    }
    char *resp = NULL, code[32];
    int hold;
    int http = call(io, "POST", "/v2/uploads", json, &resp, code, sizeof(code), &hold);
    cJSON_free(json);
    if (!(http >= 200 && http < 300)) {
        free(resp);
        fail_from(r, http, code, hold, false);
        return;
    }
    char batch[PS_ID_LEN + 1] = "", receipt[PS_ID_LEN + 1] = "";
    cJSON *j = NULL;
    answer_t a = parse_answer(resp, &j, batch, receipt);
    free(resp);
    if (a == ANS_DUPLICATE || a == ANS_SEALED) {
        memcpy(r->receipt, receipt, sizeof(receipt));
        set(r, a == ANS_DUPLICATE ? PSO_ACCEPTED : PSO_SEALED, http, NULL);
        return;
    }
    if (a != ANS_PUTS) {
        set(r, PSO_TRANSIENT, http, "bad_response");
        return;
    }
    const cJSON *puts = cJSON_GetObjectItemCaseSensitive(j, "puts");
    for (int i = 0; i < u->n_files; i++) {
        cJSON *p = (cJSON *)find_put(puts, u->files[i].slot);
        if (!p) {
            set(r, PSO_INVALID, http, "bad_put_offer");
            cJSON_Delete(j);
            return;
        }
        if (!put_one(io, batch, p, &u->files[i], r)) {
            cJSON_Delete(j);
            return;
        }
    }
    cJSON_Delete(j);
    seal(io, batch, r);
}

void ps_receipt(const ps_io_t *io, const char *receipt_in, ps_result_t *r)
{
    char receipt_id[PS_ID_LEN + 1] = "";
    if (receipt_in && strlen(receipt_in) <= PS_ID_LEN) strcpy(receipt_id, receipt_in);
    memset(r, 0, sizeof(*r));   /* the caller may pass r->receipt as receipt_in */
    if (!ps_is_id(receipt_id)) {
        set(r, PSO_RESTART, 0, "no_receipt");
        return;
    }
    char path[64], code[32];
    char *resp = NULL;
    int hold;
    snprintf(path, sizeof(path), "/v2/receipts/%s", receipt_id);
    int http = call(io, "GET", path, NULL, &resp, code, sizeof(code), &hold);
    if (!(http >= 200 && http < 300)) {
        free(resp);
        fail_from(r, http, code, hold, true);
        return;
    }
    cJSON *j = cJSON_Parse(resp ? resp : "");
    free(resp);
    char state[16] = "", reason[PSL_REASON_LEN] = "";
    if (j) {
        copy_str(j, "state", state, sizeof(state));
        copy_str(j, "reason", reason, sizeof(reason));
    }
    cJSON_Delete(j);
    memcpy(r->receipt, receipt_id, PS_ID_LEN + 1);
    if (strcmp(state, "accepted") == 0 || strcmp(state, "duplicate") == 0) set(r, PSO_ACCEPTED, http, NULL);
    else if (strcmp(state, "sealed") == 0) set(r, PSO_SEALED, http, NULL);
    else if (strcmp(state, "rejected") == 0) set(r, PSO_REJECTED, http, reason[0] ? reason : "rejected");
    else set(r, PSO_TRANSIENT, http, "bad_response");
}
