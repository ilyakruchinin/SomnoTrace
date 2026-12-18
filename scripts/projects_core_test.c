/*
 * SomnoTrace - Host tests for Project S core: domain, pairing, unit IDs, dispositions, ledger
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

#include "projects_core.h"
#include "projects_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { failures++; fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_STR(a, b) do { \
    checks++; \
    if (strcmp((a), (b)) != 0) { failures++; \
        fprintf(stderr, "%s:%d: FAIL \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); } \
} while (0)

static void hex(const uint8_t *d, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static void test_crypto(void)
{
    uint8_t d[32];
    char h[65];
    ps_sha256("abc", 3, d);
    hex(d, 32, h);
    CHECK_STR(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    ps_sha256("", 0, d);
    hex(d, 32, h);
    CHECK_STR(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const char *m56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    ps_sha256(m56, strlen(m56), d);
    hex(d, 32, h);
    CHECK_STR(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    /* RFC 4231 test case 2 */
    ps_hmac_sha256((const uint8_t *)"Jefe", 4, "what do ya want for nothing?", 28, d);
    hex(d, 32, h);
    CHECK_STR(h, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

static void test_domain(void)
{
    char out[PS_DOMAIN_MAX + 1];
    CHECK(ps_domain_canon("example.com", out, sizeof(out)) == PS_DOM_OK);
    CHECK_STR(out, "example.com");
    CHECK(ps_domain_canon("  Dev.Example.COM \n", out, sizeof(out)) == PS_DOM_OK);
    CHECK_STR(out, "dev.example.com");
    CHECK(ps_domain_canon("a-b.c9.example.org", out, sizeof(out)) == PS_DOM_OK);

    CHECK(ps_domain_canon("", out, sizeof(out)) == PS_DOM_EMPTY);
    CHECK(out[0] == '\0');
    CHECK(ps_domain_canon("   ", out, sizeof(out)) == PS_DOM_EMPTY);
    CHECK(ps_domain_canon(NULL, out, sizeof(out)) == PS_DOM_EMPTY);
    CHECK(ps_domain_canon("https://example.com", out, sizeof(out)) == PS_DOM_SCHEME);
    CHECK(ps_domain_canon("http://example.com/", out, sizeof(out)) == PS_DOM_SCHEME);
    CHECK(ps_domain_canon("example.com:8443", out, sizeof(out)) == PS_DOM_PORT);
    CHECK(ps_domain_canon("[::1]", out, sizeof(out)) == PS_DOM_PORT);
    CHECK(ps_domain_canon("example.com/upload", out, sizeof(out)) == PS_DOM_PATH);
    CHECK(ps_domain_canon("example.com?x=1", out, sizeof(out)) == PS_DOM_PATH);
    CHECK(ps_domain_canon("example.com.", out, sizeof(out)) == PS_DOM_TRAILING_DOT);
    CHECK(ps_domain_canon("192.168.1.10", out, sizeof(out)) == PS_DOM_IP);
    CHECK(ps_domain_canon("10.0.0.1", out, sizeof(out)) == PS_DOM_IP);
    CHECK(ps_domain_canon("localhost", out, sizeof(out)) == PS_DOM_ONE_LABEL);
    CHECK(ps_domain_canon("b\xc3\xbc" "cher.example", out, sizeof(out)) == PS_DOM_NOT_ASCII);
    CHECK(ps_domain_canon("-bad.example", out, sizeof(out)) == PS_DOM_BAD_LABEL);
    CHECK(ps_domain_canon("bad-.example", out, sizeof(out)) == PS_DOM_BAD_LABEL);
    CHECK(ps_domain_canon("a..example", out, sizeof(out)) == PS_DOM_BAD_LABEL);
    CHECK(ps_domain_canon(".example.com", out, sizeof(out)) == PS_DOM_BAD_LABEL);
    CHECK(ps_domain_canon("under_score.example", out, sizeof(out)) == PS_DOM_BAD_LABEL);
    CHECK(ps_domain_canon("user@example.com", out, sizeof(out)) == PS_DOM_BAD_LABEL);
    CHECK(ps_domain_canon("exa mple.com", out, sizeof(out)) == PS_DOM_BAD_LABEL);

    /* 63-character labels are fine, 64 are not. */
    char l63[80], l64[80];
    memset(l63, 'a', 63); strcpy(l63 + 63, ".example");
    memset(l64, 'a', 64); strcpy(l64 + 64, ".example");
    CHECK(ps_domain_canon(l63, out, sizeof(out)) == PS_DOM_OK);
    CHECK(ps_domain_canon(l64, out, sizeof(out)) == PS_DOM_BAD_LABEL);

    /* Exactly 200 characters is the maximum, and "upload." + it fits the host buffer. */
    char d200[256];
    memset(d200, 0, sizeof(d200));
    for (int i = 0; i < 3; i++) { memset(d200 + i * 50, 'a' + i, 49); d200[i * 50 + 49] = '.'; }
    memset(d200 + 150, 'z', 46); strcpy(d200 + 196, ".com");
    CHECK(strlen(d200) == 200);
    CHECK(ps_domain_canon(d200, out, sizeof(out)) == PS_DOM_OK);
    char host[PS_HOST_MAX + 1];
    CHECK(ps_upload_host(out, host, sizeof(host)));
    CHECK(strlen(host) == 207);
    CHECK(strncmp(host, "upload.", 7) == 0);
    char url[PS_HOST_MAX + 64];
    CHECK(snprintf(url, sizeof(url), "https://%s/v2/uploads/%026d/seal", host, 0) < (int)sizeof(url));
    char d201[256];
    strcpy(d201, "x");
    strcat(d201, d200);
    CHECK(ps_domain_canon(d201, out, sizeof(out)) == PS_DOM_TOO_LONG);
    CHECK(!ps_upload_host("example.com", host, 10));
    CHECK(strcmp(ps_domain_err_text(PS_DOM_SCHEME), "Invalid domain") != 0);
    /* Output buffer smaller than the maximum is refused outright. */
    char small[16];
    CHECK(ps_domain_canon("example.com", small, sizeof(small)) != PS_DOM_OK);
}

static void test_encodings(void)
{
    uint8_t b[16];
    for (int i = 0; i < 16; i++) b[i] = (uint8_t)i;
    char out[64];
    CHECK(ps_b32(b, 16, out, sizeof(out)) == 26);
    CHECK_STR(out, "aaaqeayeaudaocajbifqydiob4");
    CHECK(ps_is_id(out));
    CHECK(!ps_is_id("aaaqeayeaudaocajbifqydiob"));
    CHECK(!ps_is_id("aaaqeayeaudaocajbifqydiob1"));
    CHECK(!ps_is_id("AAAQEAYEAUDAOCAJBIFQYDIOB4"));
    CHECK(ps_b64((const uint8_t *)"f", 1, out, sizeof(out), false) == 4);
    CHECK_STR(out, "Zg==");
    CHECK(ps_b64((const uint8_t *)"fo", 2, out, sizeof(out), true) == 3);
    CHECK_STR(out, "Zm8");
    CHECK(ps_b64((const uint8_t *)"foo", 3, out, 4, false) == 0);
    uint8_t d[32];
    ps_sha256("abc", 3, d);
    CHECK(ps_b64(d, 32, out, sizeof(out), false) == PS_SHA_B64_LEN);
    CHECK_STR(out, "ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=");
}

/* Vectors computed with the reference client's formulas (Python stdlib). */
static void test_pairing(void)
{
    uint8_t rnd[32];
    for (int i = 0; i < 32; i++) rnd[i] = (uint8_t)i;
    char bearer[PS_BEARER_LEN + 1];
    ps_bearer_make(rnd, bearer, sizeof(bearer));
    CHECK_STR(bearer, "sc_dev_AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8");
    CHECK(ps_bearer_valid(bearer));
    CHECK(!ps_bearer_valid("sc_api_AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8"));
    CHECK(!ps_bearer_valid("sc_dev_AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh"));
    CHECK(!ps_bearer_valid("sc_dev_AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdH+8"));
    char small[20];
    ps_bearer_make(rnd, small, sizeof(small));
    CHECK(small[0] == '\0');

    char req[PS_REQUEST_MAX + 1];
    CHECK(ps_pairing_request(bearer, "example.com", req, sizeof(req)));
    CHECK_STR(req, "psr1.sEGnEIxB4z1iVZNGaVZcptbvuVqcITA0bNBa870SOO0.example.com");
    CHECK(strstr(req, bearer + 7) == NULL);   /* the secret never appears */
    CHECK(!ps_pairing_request("nope", "example.com", req, sizeof(req)));
    CHECK(!ps_pairing_request(bearer, "example.com", req, 20));

    char code[PS_CODE_LEN + 1];
    CHECK(ps_code_normalise("ab12-cd34", code, sizeof(code)));
    CHECK_STR(code, "AB12CD34");
    CHECK(ps_code_normalise(" oIlx 9z7q ", code, sizeof(code)));
    CHECK_STR(code, "011X9Z7Q");
    CHECK(!ps_code_normalise("ABCD-EFG", code, sizeof(code)));       /* 7 symbols */
    CHECK(!ps_code_normalise("ABCD-EFGHJ", code, sizeof(code)));     /* 9 symbols */
    CHECK(!ps_code_normalise("ABCD-EFGU", code, sizeof(code)));      /* U not in alphabet */
    CHECK(!ps_code_normalise("ABCD_EFGH", code, sizeof(code)));
    CHECK(!ps_code_normalise("ABCD-EFGH", code, 4));
}

/* The slot pairing state machine: activation outcomes and destination rule. */
static void test_state_machine(void)
{
    CHECK(ps_activate_classify(200, "", "active") == PS_ACT_RES_ACTIVE);
    CHECK(ps_activate_classify(200, "", "pending") == PS_ACT_RES_RETRY);
    CHECK(ps_activate_classify(401, "invalid_code", NULL) == PS_ACT_RES_WRONG_CODE);
    CHECK(ps_activate_classify(401, "pairing_expired", NULL) == PS_ACT_RES_RESTART);
    CHECK(ps_activate_classify(401, "invalid_credential", NULL) == PS_ACT_RES_RESTART);
    CHECK(ps_activate_classify(400, "invalid_request", NULL) == PS_ACT_RES_BAD_REQUEST);
    CHECK(ps_activate_classify(403, "pairing_paused", NULL) == PS_ACT_RES_RETRY);
    CHECK(ps_activate_classify(-1, "", NULL) == PS_ACT_RES_RETRY);
    CHECK(ps_activate_classify(503, "", NULL) == PS_ACT_RES_RETRY);

    CHECK(ps_activate_next_state(PS_ACT_RES_ACTIVE) == PS_ST_ACTIVE);
    CHECK(ps_activate_next_state(PS_ACT_RES_WRONG_CODE) == PS_ST_PENDING);
    CHECK(ps_activate_next_state(PS_ACT_RES_RETRY) == PS_ST_PENDING);
    CHECK(ps_activate_next_state(PS_ACT_RES_BAD_REQUEST) == PS_ST_PENDING);
    CHECK(ps_activate_next_state(PS_ACT_RES_RESTART) == PS_ST_NONE);

    const char *d1 = "aaaaaaaaaaaaaaaaaaaaaaaaaa", *d2 = "bbbbbbbbbbbbbbbbbbbbbbbbbb";
    CHECK(ps_dest_decide(d1, d1) == PS_DEST_KEEP);
    CHECK(ps_dest_decide(d1, d2) == PS_DEST_RESET);
    CHECK(ps_dest_decide("", d1) == PS_DEST_RESET);
    CHECK(ps_dest_decide(NULL, d1) == PS_DEST_RESET);
    CHECK(ps_dest_decide("", "") == PS_DEST_RESET);

    CHECK_STR(ps_state_name(PS_ST_NONE), "none");
    CHECK_STR(ps_state_name(PS_ST_PENDING), "pending");
    CHECK_STR(ps_state_name(PS_ST_ACTIVE), "active");
    CHECK_STR(ps_state_name(PS_ST_STOPPED), "stopped");
}

static void test_unit_ids(void)
{
    uint8_t salt[16], salt2[16];
    for (int i = 0; i < 16; i++) { salt[i] = (uint8_t)i; salt2[i] = (uint8_t)(i + 1); }
    const char *path = "/somnotrace/STREAMS/20261217/20261217_224100_overview.snt";
    char a[PS_ID_LEN + 1], b[PS_ID_LEN + 1];
    ps_unit_id(salt, path, 1766011260, a, sizeof(a));
    CHECK_STR(a, "v6f6lt2o4wve3uf6b4ko5yjxjw");
    ps_unit_id(salt, path, 1766011260, b, sizeof(b));
    CHECK_STR(a, b);                                   /* stable across retries */
    CHECK(ps_is_id(a));
    CHECK(strstr(a, "20261217") == NULL);
    ps_unit_id(salt, path, 1766011261, b, sizeof(b));
    CHECK(strcmp(a, b) != 0);                          /* start time is part of the key */
    ps_unit_id(salt2, path, 1766011260, b, sizeof(b));
    CHECK(strcmp(a, b) != 0);                          /* a new destination gets new IDs */

    uint8_t content[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    ps_idem_key(salt, "abcdefghijklmnopqrstuvwxyz", 1, content, 0, a, sizeof(a));
    CHECK_STR(a, "lcytjp5snwzpkodso4prq5nd5x");
    ps_idem_key(salt, "abcdefghijklmnopqrstuvwxyz", 1, content, 1, b, sizeof(b));
    CHECK(strcmp(a, b) != 0);
    ps_idem_key(salt, "abcdefghijklmnopqrstuvwxyz", 2, content, 0, b, sizeof(b));
    CHECK(strcmp(a, b) != 0);
}

static void test_time_history(void)
{
    char iso[24];
    ps_iso_utc(0, iso, sizeof(iso));
    CHECK_STR(iso, "1970-01-01T00:00:00Z");
    ps_iso_utc(1798000138, iso, sizeof(iso));
    int64_t t;
    CHECK(ps_iso_parse(iso, &t) && t == 1798000138);
    CHECK(ps_iso_parse("2026-12-18T03:08:58Z", &t));
    ps_iso_utc(t, iso, sizeof(iso));
    CHECK_STR(iso, "2026-12-18T03:08:58Z");
    CHECK(ps_iso_parse("2024-02-29T23:59:59Z", &t));
    ps_iso_utc(t + 1, iso, sizeof(iso));
    CHECK_STR(iso, "2024-03-01T00:00:00Z");
    CHECK(!ps_iso_parse("2026-12-18 03:08:58Z", &t));
    CHECK(!ps_iso_parse("2026-13-18T03:08:58Z", &t));
    CHECK(!ps_iso_parse("2026-12-18T03:08:58", &t));
    CHECK(!ps_iso_parse(NULL, &t));

    char night[11];
    CHECK(ps_night_label("20261217", night, sizeof(night)));
    CHECK_STR(night, "2026-12-17");
    CHECK(!ps_night_label("2026121", night, sizeof(night)));
    CHECK(!ps_night_label("2026121x", night, sizeof(night)));
    CHECK(ps_night_num("2026-12-17") == 20261217);
    CHECK(ps_night_num("20261217") == 20261217);
    CHECK(ps_night_num("2026-13-17") == 0);
    CHECK(ps_night_num("17/12/2026") == 0);
    CHECK(ps_night_num("") == 0);

    int64_t act = 1766000000;
    /* Default after activation: only recordings that start afterwards. */
    CHECK(!ps_history_includes(act - 1, 20251216, act, 0));
    CHECK(ps_history_includes(act, 20251217, act, 0));
    CHECK(ps_history_includes(act + 3600, 20251217, act, 0));
    /* "Upload earlier recordings" from a chosen night. */
    CHECK(ps_history_includes(act - 86400 * 10, 20251207, act, 20251207));
    CHECK(!ps_history_includes(act - 86400 * 11, 20251206, act, 20251207));
    CHECK(!ps_history_includes(act, 20251217, 0, 0));   /* never activated */

    int64_t min_end = act - 88 * 86400;
    CHECK(ps_ppg_allowed(true, min_end + 1, min_end));
    CHECK(!ps_ppg_allowed(true, min_end, min_end));
    CHECK(!ps_ppg_allowed(false, act, min_end));
    CHECK(!ps_ppg_allowed(true, act, 0));
}

/* §9.9 dispositions table. */
static void test_dispositions(void)
{
    CHECK(ps_api_disposition(200, "") == PS_D_CONTINUE);
    CHECK(ps_api_disposition(202, "") == PS_D_CONTINUE);
    CHECK(ps_api_disposition(400, "invalid_request") == PS_D_UNIT_INVALID);
    CHECK(ps_api_disposition(400, "checksum_mismatch") == PS_D_UNIT_INVALID);
    CHECK(ps_api_disposition(401, "invalid_credential") == PS_D_STOP);
    CHECK(ps_api_disposition(401, "credential_expired") == PS_D_STOP);
    CHECK(ps_api_disposition(403, "upload_paused") == PS_D_PAUSE);
    CHECK(ps_api_disposition(403, "consent_required") == PS_D_PAUSE);
    CHECK(ps_api_disposition(403, "ppg_not_permitted") == PS_D_PPG_NOT_PERMITTED);
    CHECK(ps_api_disposition(404, "not_found") == PS_D_NOT_FOUND);
    CHECK(ps_api_disposition(409, "revision_conflict") == PS_D_CONFLICT);
    CHECK(ps_api_disposition(409, "stale_revision") == PS_D_CONFLICT);
    CHECK(ps_api_disposition(409, "batch_expired") == PS_D_BATCH_EXPIRED);
    CHECK(ps_api_disposition(409, "busy") == PS_D_BACKOFF);
    CHECK(ps_api_disposition(409, "upload_incomplete") == PS_D_BACKOFF);
    CHECK(ps_api_disposition(413, "limit_exceeded") == PS_D_TOO_LARGE);
    CHECK(ps_api_disposition(429, "too_many_batches") == PS_D_BACKOFF);
    CHECK(ps_api_disposition(503, "") == PS_D_BACKOFF);
    CHECK(ps_api_disposition(500, "") == PS_D_BACKOFF);
    CHECK(ps_api_disposition(302, "") == PS_D_BACKOFF);   /* redirects are never followed */
    CHECK(ps_api_disposition(-1, "") == PS_D_BACKOFF);
    CHECK(ps_api_disposition(401, NULL) == PS_D_STOP);

    CHECK(ps_put_disposition(200, NULL) == PS_PUT_OK);
    CHECK(ps_put_disposition(412, "<Error>") == PS_PUT_EXISTS);
    CHECK(ps_put_disposition(403, "<Code>AccessDenied</Code>") == PS_PUT_REMINT);
    CHECK(ps_put_disposition(400, "<Code>BadDigest</Code>") == PS_PUT_BAD_DIGEST);
    CHECK(ps_put_disposition(400, "<Code>InvalidRequest</Code>") == PS_PUT_TERMINAL);
    CHECK(ps_put_disposition(400, NULL) == PS_PUT_TERMINAL);
    CHECK(ps_put_disposition(503, NULL) == PS_PUT_BACKOFF);
    CHECK(ps_put_disposition(429, NULL) == PS_PUT_BACKOFF);
    CHECK(ps_put_disposition(-1, NULL) == PS_PUT_BACKOFF);

    /* Back-off: Retry-After wins (clamped); otherwise full jitter 30 s .. 1 h. */
    CHECK(ps_backoff_s(0, 7, 12345) == 7);
    CHECK(ps_backoff_s(5, 99999, 0) == 3600);
    for (uint32_t r = 0; r < 2000; r += 7) {
        uint32_t d0 = ps_backoff_s(0, -1, r), d1 = ps_backoff_s(1, -1, r);
        uint32_t d9 = ps_backoff_s(9, -1, r), d99 = ps_backoff_s(99, -1, r);
        CHECK(d0 >= 1 && d0 <= 30);
        CHECK(d1 >= 1 && d1 <= 60);
        CHECK(d9 >= 1 && d9 <= 3600);
        CHECK(d99 >= 1 && d99 <= 3600);
    }
    CHECK(ps_backoff_s(7, -1, 3599) == 3600);

    char code[32];
    ps_error_code("{\"error\":{\"code\":\"ppg_not_permitted\",\"message\":\"x\"}}", code, sizeof(code));
    CHECK_STR(code, "ppg_not_permitted");
    ps_error_code("{\"error\": {\"code\" : \"busy\"}}", code, sizeof(code));
    CHECK_STR(code, "busy");
    ps_error_code("{\"code\":\"nope\"}", code, sizeof(code));
    CHECK_STR(code, "");
    ps_error_code(NULL, code, sizeof(code));
    CHECK_STR(code, "");
}

static const char *ID_A = "aaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char *ID_B = "bbbbbbbbbbbbbbbbbbbbbbbbbb";
static const char *ID_C = "cccccccccccccccccccccccccc";

static void test_ledger(void)
{
    psl_t a, b;
    psl_init(&a);
    psl_init(&b);
    CHECK(psl_get(&a, "not-an-id") == NULL);
    psl_entry_t *e = psl_get(&a, ID_A);
    CHECK(e && e->state == PSL_NONE && a.n == 1 && a.dirty);
    CHECK(psl_get(&a, ID_A) == e);
    e->state = PSL_ACCEPTED;
    e->revision = 2;
    e->flags = PSL_F_PPG_SENT;
    e->fp = 0x1122334455667788ULL;
    for (int i = 0; i < 8; i++) e->content[i] = (uint8_t)(0xA0 + i);
    memcpy(e->receipt, ID_C, PS_ID_LEN + 1);
    e->night = 20261217;
    e->end_s = 1766030000;
    e->ts = 1766031000;
    strcpy(e->reason, "bad reason!");
    strcpy(e->local, "20261217_224100");

    psl_entry_t *s = psl_get(&a, ID_B);
    s->state = PSL_SEALED;
    s->night = 20250101;
    s->revision = 1;

    /* Per-slot independence: slot B's ledger knows nothing of slot A's. */
    CHECK(psl_find(&b, ID_A) == NULL);
    psl_entry_t *eb = psl_get(&b, ID_A);
    eb->state = PSL_REJECTED;
    CHECK(psl_find(&a, ID_A)->state == PSL_ACCEPTED);

    /* Round trip through the file format. */
    FILE *f = tmpfile();
    CHECK(f && psl_write(&a, f));
    rewind(f);
    psl_t r;
    psl_init(&r);
    CHECK(psl_read(&r, f));
    fclose(f);
    CHECK(r.n == 2 && !r.dirty);
    psl_entry_t *x = psl_find(&r, ID_A);
    CHECK(x && x->state == PSL_ACCEPTED && x->revision == 2 && x->flags == PSL_F_PPG_SENT);
    CHECK(x && x->fp == 0x1122334455667788ULL && x->content[0] == 0xA0 && x->content[7] == 0xA7);
    CHECK(x && strcmp(x->receipt, ID_C) == 0 && x->night == 20261217);
    CHECK(x && x->end_s == 1766030000 && x->ts == 1766031000);
    CHECK(x && strcmp(x->reason, "bad_reason_") == 0);
    CHECK(x && strcmp(x->local, "20261217_224100") == 0);
    CHECK(psl_find_local(&r, "20261217_224100") == x);
    CHECK(psl_find(&r, ID_B) && psl_find(&r, ID_B)->receipt[0] == '\0');

    /* A damaged file loads nothing rather than garbage. */
    f = tmpfile();
    fputs("garbage\n", f);
    rewind(f);
    CHECK(!psl_read(&r, f));
    CHECK(r.n == 0);
    fclose(f);
    f = tmpfile();
    fputs("psl1\nshort line\nzzzzzzzzzzzzzzzzzzzzzzzzzz 1 9 0 0 0 0 - 1 0 0 - -\n", f);
    rewind(f);
    CHECK(psl_read(&r, f));
    CHECK(r.n == 0);
    fclose(f);

    /* Prune: old settled entries go; a sealed one still being polled stays. */
    psl_entry_t *old = psl_get(&a, "dddddddddddddddddddddddddd");
    old->state = PSL_ACCEPTED;
    old->night = 20240101;
    CHECK(psl_prune(&a, 20250601) == 1);
    CHECK(psl_find(&a, ID_B) != NULL);
    psl_find(&a, ID_B)->flags |= PSL_F_STALE;
    CHECK(psl_prune(&a, 20250601) == 1);
    CHECK(a.n == 1);

    psl_counts_t c;
    e = psl_find(&a, ID_A);
    e->flags |= PSL_F_PPG_NOT_REQ;
    psl_count(&a, &c);
    CHECK(c.accepted == 1 && c.ppg_not_requested == 1 && c.sealed == 0);

    psl_clear(&a);
    CHECK(a.n == 0 && a.dirty);
    psl_free(&a);
    psl_free(&b);
    psl_free(&r);
}

static void test_plan(void)
{
    psl_t l;
    psl_init(&l);
    uint8_t c1[8] = { 1 }, c2[8] = { 2 };
    int rev = 0;

    CHECK(ps_plan_cheap(NULL, 5) == PSP_HASH);
    psl_entry_t *e = psl_get(&l, ID_A);
    CHECK(ps_plan_cheap(e, 5) == PSP_HASH);
    CHECK(ps_plan_content(e, 5, c1, &rev) == PSP_UPLOAD && rev == 1);

    /* Accepted at revision 1: same fingerprint is skipped without hashing. */
    e->state = PSL_ACCEPTED; e->revision = 1; e->fp = 5; memcpy(e->content, c1, 8);
    CHECK(ps_plan_cheap(e, 5) == PSP_SKIP);
    /* Fingerprint moved but content did not: skip, adopt the new fingerprint. */
    CHECK(ps_plan_cheap(e, 6) == PSP_HASH);
    CHECK(ps_plan_content(e, 6, c1, &rev) == PSP_SKIP && e->fp == 6);
    /* Content changed after acceptance: next revision. */
    CHECK(ps_plan_content(e, 7, c2, &rev) == PSP_UPLOAD && rev == 2);

    /* Sealed: poll the receipt, until it goes stale. */
    e->state = PSL_SEALED; e->fp = 7; memcpy(e->content, c2, 8); e->revision = 2;
    CHECK(ps_plan_cheap(e, 7) == PSP_POLL);
    e->flags |= PSL_F_STALE;
    CHECK(ps_plan_cheap(e, 7) == PSP_SKIP);
    e->flags = 0;

    /* Terminal states are not retried for the same content. */
    e->state = PSL_REJECTED;
    CHECK(ps_plan_cheap(e, 7) == PSP_SKIP);
    CHECK(ps_plan_content(e, 8, c2, &rev) == PSP_SKIP);
    CHECK(ps_plan_content(e, 9, c1, &rev) == PSP_UPLOAD && rev == 3);
    e->state = PSL_CONFLICT;
    CHECK(ps_plan_cheap(e, 9) == PSP_HASH || ps_plan_cheap(e, 8) == PSP_SKIP);

    /* Nothing committed yet: retry the same revision. */
    e->state = PSL_NONE; e->revision = 4;
    CHECK(ps_plan_cheap(e, 8) == PSP_HASH);
    CHECK(ps_plan_content(e, 8, c2, &rev) == PSP_UPLOAD && rev == 4);
    psl_free(&l);
}

int main(void)
{
    test_crypto();
    test_domain();
    test_encodings();
    test_pairing();
    test_state_machine();
    test_unit_ids();
    test_time_history();
    test_dispositions();
    test_ledger();
    test_plan();
    printf("projects_core_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
