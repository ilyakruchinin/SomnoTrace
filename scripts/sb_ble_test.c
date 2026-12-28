/*
 * SomnoTrace - host test for the SomnoBridge wire helpers (sb_proto.c)
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

/* Covers the pieces of the SomnoBridge client that do not need BLE:
 *   - the 16-byte frame header (pack/parse round-trip, rejections),
 *   - the v2 block codecs (raw / raw-deflate / deflate+delta16),
 *   - the bridge-path → IMPORT/ mapping, including the drive-prefixed form
 *     the bridge canonicaliser demands,
 *   - stream response classification: the first GET_FILE reply may be a
 *     STREAM_BEGIN grant or an ok:false refusal (STALE/BUSY/therapy gates)
 *     that must be surfaced, never mistaken for stream admission,
 *   - the retry policy for those transient refusals.
 * The deflate fixtures are produced with zlib here, the same wire format the
 * firmware inflates through the ESP ROM.  Response trees are built with the
 * cJSON shim — its parser is a stub, but its constructors produce the same
 * trees the firmware sees after cJSON_Parse. */

#include <stdio.h>
#include <string.h>
#include <zlib.h>

#include "cJSON.h"
#include "sb_proto.h"
#include "sb_root.h"

static int checks, fails;

#define CHECK(cond, msg) do { \
        checks++; \
        if (!(cond)) { fails++; printf("FAILED: %s (line %d)\n", msg, __LINE__); } \
    } while (0)

#define CHECK_STR(got, want, msg) do { \
        checks++; \
        if (strcmp((got), (want)) != 0) { \
            fails++; printf("FAILED: %s (line %d)\n  got:  %s\n  want: %s\n", \
                            msg, __LINE__, (got), (want)); \
        } \
    } while (0)

/* Raw deflate (no zlib wrapper) — what codec 1/2 carry on the wire. */
static size_t raw_deflate(const uint8_t *src, size_t n, uint8_t *dst, size_t cap)
{
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return 0;
    zs.next_in = (Bytef *)src;
    zs.avail_in = (uInt)n;
    zs.next_out = dst;
    zs.avail_out = (uInt)cap;
    int rc = deflate(&zs, Z_FINISH);
    size_t produced = cap - zs.avail_out;
    deflateEnd(&zs);
    return (rc == Z_STREAM_END) ? produced : 0;
}

static void test_header(void)
{
    uint8_t hdr[SB_HDR_LEN];
    uint8_t kind;
    uint16_t flags;
    uint32_t rid;
    uint64_t off;

    sb_hdr_pack(hdr, SB_KIND_JSON_RSP, SB_FLAG_START | SB_FLAG_END,
                0xDEADBEEF, 0x0102030405060708ULL);
    CHECK(hdr[0] == 1, "header version is 1");
    CHECK(hdr[1] == SB_KIND_JSON_RSP, "header kind");
    CHECK(sb_hdr_parse(hdr, sizeof(hdr), &kind, &flags, &rid, &off),
          "header parses");
    CHECK(kind == SB_KIND_JSON_RSP, "kind round-trips");
    CHECK(flags == (SB_FLAG_START | SB_FLAG_END), "flags round-trip");
    CHECK(rid == 0xDEADBEEF, "request id round-trips");
    CHECK(off == 0x0102030405060708ULL, "offset round-trips");

    /* every kind and a stream offset */
    for (uint8_t k = SB_KIND_JSON_REQ; k <= SB_KIND_STREAM2; k++) {
        sb_hdr_pack(hdr, k, SB_FLAG_END, 7, 123456789ULL);
        CHECK(sb_hdr_parse(hdr, sizeof(hdr), &kind, &flags, &rid, &off) &&
              kind == k && flags == SB_FLAG_END && rid == 7 &&
              off == 123456789ULL, "kind/offset round-trip in the loop");
    }

    /* rejections */
    CHECK(!sb_hdr_parse(hdr, SB_HDR_LEN - 1, &kind, &flags, &rid, &off),
          "short buffer rejected");
    hdr[0] = 2;
    CHECK(!sb_hdr_parse(hdr, sizeof(hdr), &kind, &flags, &rid, &off),
          "wrong version rejected");
    CHECK(!sb_hdr_parse(NULL, sizeof(hdr), &kind, &flags, &rid, &off),
          "NULL rejected");
}

static void test_delta16(void)
{
    /* deltas {1, 5, 1, 127} → prefix sums {1, 6, 7, 134} */
    uint8_t buf[8] = { 0x01, 0x00, 0x05, 0x00, 0x01, 0x00, 0x7f, 0x00 };
    sb_delta16(buf, sizeof(buf));
    const uint16_t want[4] = { 1, 6, 7, 134 };
    for (int i = 0; i < 4; i++) {
        uint16_t got;
        memcpy(&got, buf + i * 2, 2);
        CHECK(got == want[i], "delta16 prefix sum");
    }
    /* odd length must not touch the trailing byte */
    uint8_t odd[5] = { 0x02, 0x00, 0x03, 0x00, 0xAA };
    sb_delta16(odd, sizeof(odd));
    CHECK(odd[4] == 0xAA, "delta16 leaves a trailing odd byte alone");
    sb_delta16(NULL, 4);      /* must not crash */
    CHECK(1, "delta16 NULL is safe");
}

static void test_codecs(void)
{
    /* A night's worth of plausible stage bytes: 30 s epochs, 4 stages. */
    uint8_t raw[600];
    for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)(i % 4);

    /* codec 0: raw passthrough */
    uint8_t out[600];
    CHECK(sb_v2_block(0, raw, sizeof(raw), out, sizeof(raw)),
          "codec 0 accepts raw");
    CHECK(memcmp(out, raw, sizeof(raw)) == 0, "codec 0 copies verbatim");
    CHECK(!sb_v2_block(0, raw, sizeof(raw) - 1, out, sizeof(raw)),
          "codec 0 rejects a length mismatch");

    /* codec 1: raw deflate */
    uint8_t enc[700];
    size_t elen = raw_deflate(raw, sizeof(raw), enc, sizeof(enc));
    CHECK(elen > 0 && elen < sizeof(raw), "fixture compresses");
    memset(out, 0, sizeof(out));
    CHECK(sb_v2_block(1, enc, (uint32_t)elen, out, sizeof(raw)),
          "codec 1 inflates");
    CHECK(memcmp(out, raw, sizeof(raw)) == 0, "codec 1 output matches");

    /* codec 2: delta16 first, then deflate */
    uint8_t delta[600];
    memcpy(delta, raw, sizeof(raw));
    for (int i = (int)sizeof(raw) - 2; i > 0; i -= 2) {
        uint16_t cur, prev;
        memcpy(&cur, delta + i, 2);
        memcpy(&prev, delta + i - 2, 2);
        cur = (uint16_t)(cur - prev);
        memcpy(delta + i, &cur, 2);
    }
    elen = raw_deflate(delta, sizeof(delta), enc, sizeof(enc));
    CHECK(elen > 0, "delta fixture compresses");
    memset(out, 0, sizeof(out));
    CHECK(sb_v2_block(2, enc, (uint32_t)elen, out, sizeof(raw)),
          "codec 2 inflates");
    CHECK(memcmp(out, raw, sizeof(raw)) == 0, "codec 2 restores the prefix sums");

    /* unknown codec and a corrupt body */
    CHECK(!sb_v2_block(3, enc, (uint32_t)elen, out, sizeof(raw)),
          "unknown codec rejected");
    CHECK(!sb_v2_block(1, enc, (uint32_t)elen, out, sizeof(raw) - 1),
          "wrong raw_len rejected");

    /* Trailing bytes after the deflate stream mean the block boundary
     * was spliced (a lost frame) — the stream must fail, not accept
     * a cleanly-ending prefix.  Previously this returned true.      */
    uint8_t junk[800];
    memcpy(junk, enc, (size_t)elen);
    junk[elen] = 0xAA;
    memset(out, 0, sizeof(out));
    CHECK(!sb_v2_block(1, junk, (uint32_t)elen + 1, out, sizeof(raw)),
          "trailing byte after deflate stream rejected");
    /* and a truncated stream that ends early must also fail */
    CHECK(!sb_v2_block(1, enc, (uint32_t)elen - 1, out, sizeof(raw)),
          "truncated deflate stream rejected");
}

static void test_paths(void)
{
    char out[200], day[16];

    CHECK(sb_stage_path("A:\\DATALOG\\20261023", "x_BRP.edf", out, sizeof(out),
                        day, sizeof(day)), "canonical DATALOG path");
    CHECK_STR(out, "/somnotrace/IMPORT/DATALOG/20261023/x_BRP.edf", "DATALOG target");
    CHECK_STR(day, "20261023", "day extracted");

    /* spellings the reference client and the spec disagree on */
    CHECK(sb_stage_path("\\DATALOG\\20261023", "a.edf", out, sizeof(out), day,
                        sizeof(day)), "backslash, no drive");
    CHECK_STR(day, "20261023", "day extracted without drive");
    CHECK(sb_stage_path("DATALOG/20261023", "a.edf", out, sizeof(out), day,
                        sizeof(day)), "forward slashes, no drive");
    CHECK_STR(day, "20261023", "day extracted with forward slashes");

    CHECK(sb_stage_path("A:\\", "STR.edf", out, sizeof(out), day, sizeof(day)),
          "card root");
    CHECK_STR(out, "/somnotrace/IMPORT/STR.edf", "root target");
    CHECK_STR(day, "", "root has no day");
    CHECK(sb_stage_path("/", "Identification.json", out, sizeof(out), day,
                        sizeof(day)), "bare root");
    CHECK_STR(out, "/somnotrace/IMPORT/Identification.json", "bare root target");

    CHECK(sb_stage_path("A:\\SETTINGS", "CurrentSettings.json", out, sizeof(out),
                        day, sizeof(day)), "SETTINGS path");
    CHECK_STR(out, "/somnotrace/IMPORT/SETTINGS/CurrentSettings.json",
              "SETTINGS target");
    CHECK_STR(day, "", "SETTINGS has no day");

    /* anything else is refused rather than guessed */
    CHECK(!sb_stage_path("A:\\DATALOG", "x.edf", out, sizeof(out), day, sizeof(day)),
          "DATALOG without a day rejected");
    CHECK(!sb_stage_path("A:\\DATALOG\\20261023\\sub", "x.edf", out, sizeof(out),
                         day, sizeof(day)), "nested DATALOG rejected");
    CHECK(!sb_stage_path("A:\\OXIMETRY", "x.edf", out, sizeof(out), day, sizeof(day)),
          "unknown directory rejected");
    CHECK(!sb_stage_path(NULL, "x.edf", out, sizeof(out), day, sizeof(day)),
          "NULL directory rejected");
    CHECK(!sb_stage_path("A:\\", "", out, sizeof(out), day, sizeof(day)),
          "empty name rejected");
    CHECK(!sb_stage_path("A:\\DATALOG\\20261023", "x.edf", out, 8, day, sizeof(day)),
          "short output buffer rejected");
}

/* Build a response tree shaped like the bridge's replies:
 *   {"op":<op>,"ok":true,"result":{"size_unit_shift":<shift>}}
 *   {"op":<op>,"ok":false,"error":{"code":<code>}}                    */
static cJSON *mk_rsp(const char *op, bool ok, const char *code, int shift)
{
    cJSON *root = cJSON_CreateObject();
    if (op) cJSON_AddStringToObject(root, "op", op);
    cJSON_AddBoolToObject(root, "ok", ok);
    if (ok) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "size_unit_shift", shift);
        cJSON_AddItemToObject(root, "result", res);
    } else if (code) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddStringToObject(err, "code", code);
        cJSON_AddItemToObject(root, "error", err);
    }
    return root;
}

static void test_rsp_classify(void)
{
    cJSON *res;
    char code[16];

    /* admission granted: ok + result object, unit shift extractable */
    cJSON *r = mk_rsp("STREAM_BEGIN", true, NULL, 12);
    CHECK(sb_rsp_classify(r, &res, code, sizeof(code)) == SB_RSP_OK,
          "STREAM_BEGIN ok classifies");
    CHECK(res && cJSON_IsObject(res), "result object returned");
    cJSON *us = cJSON_GetObjectItem(res, "size_unit_shift");
    CHECK(cJSON_IsNumber(us) && us->valuedouble == 12, "unit shift visible");
    cJSON_Delete(r);

    /* refusals carry the real error code — the phantom-stall fix relies
     * on these reaching s_last_error instead of a stall timeout       */
    const char *errs[] = { "STALE", "BUSY", "THERAPY_UNKNOWN",
                           "THERAPY_ACTIVE", "SIZE_MISMATCH" };
    for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++) {
        code[0] = '\0';
        r = mk_rsp("GET_FILE", false, errs[i], 0);
        CHECK(sb_rsp_classify(r, &res, code, sizeof(code)) == SB_RSP_ERROR,
              "refusal classifies as error");
        CHECK(res == NULL, "refusal yields no result");
        CHECK_STR(code, errs[i], "error code preserved");
        cJSON_Delete(r);
    }

    /* a long code must still be copied bounded + NUL-terminated */
    char tiny[8];
    r = mk_rsp("GET_FILE", false, "THERAPY_UNKNOWN_LONG", 0);
    CHECK(sb_rsp_classify(r, NULL, tiny, sizeof(tiny)) == SB_RSP_ERROR,
          "long code still classifies");
    CHECK(strlen(tiny) < sizeof(tiny), "code copy is bounded");
    CHECK(tiny[sizeof(tiny) - 1] == '\0', "code copy is terminated");
    cJSON_Delete(r);

    /* malformed shapes are BAD, never OK or ERROR */
    CHECK(sb_rsp_classify(NULL, &res, code, sizeof(code)) == SB_RSP_BAD,
          "NULL response is malformed");
    r = mk_rsp("GET_FILE", false, NULL, 0);        /* ok:false, no error */
    CHECK(sb_rsp_classify(r, &res, code, sizeof(code)) == SB_RSP_BAD,
          "refusal without code is malformed");
    cJSON_Delete(r);
    r = cJSON_CreateObject();                      /* empty object */
    CHECK(sb_rsp_classify(r, &res, code, sizeof(code)) == SB_RSP_BAD,
          "empty response is malformed");
    cJSON_Delete(r);
    r = cJSON_CreateObject();                      /* ok:true, no result */
    cJSON_AddBoolToObject(r, "ok", true);
    CHECK(sb_rsp_classify(r, &res, code, sizeof(code)) == SB_RSP_BAD,
          "ok without result is malformed");
    cJSON_Delete(r);
    r = cJSON_CreateObject();                      /* ok:true, result≠object */
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddStringToObject(r, "result", "nope");
    CHECK(sb_rsp_classify(r, &res, code, sizeof(code)) == SB_RSP_BAD,
          "non-object result is malformed");
    cJSON_Delete(r);
}

static void test_retry_policy(void)
{
    /* transient refusals: bounded waits matching the reference client */
    CHECK(sb_stream_retry_ms("STALE") == 12000, "STALE waits out the rescan");
    CHECK(sb_stream_retry_ms("BUSY") == 1500, "BUSY waits out teardown");
    CHECK(sb_stream_retry_ms("HTTP_ERROR") == 1500, "card-side HTTP retry");
    CHECK(sb_stream_retry_ms("http_error") == 1500, "END http_error retry");
    CHECK(sb_stream_retry_ms("source_unverified") == 2000, "post-verify race");
    CHECK(sb_stream_retry_ms("journal_error") == 2000, "journal flush retry");
    /* local transport terminations: restart-at-0 after a short settle —
     * the stream is already dead, so retrying is the recovery path     */
    const char *transport[] = {
        "seq gap", "v2 decode", "rx overflow", "rx drop", "rx flatten",
        "stream stalled", "no STREAM_END", "no STREAM_BEGIN",
        "link lost", "initial credit", "write", "decode overflow",
        "size mismatch", "wire mismatch", "sha256 mismatch",
        "stream not ok", "aborted",
    };
    for (size_t i = 0; i < sizeof(transport) / sizeof(transport[0]); i++)
        CHECK(sb_stream_retry_ms(transport[i]) == 1000,
              "transport failure retries");
    /* everything else fails the attempt outright */
    CHECK(sb_stream_retry_ms("THERAPY_UNKNOWN") == 0, "therapy gate not retried");
    CHECK(sb_stream_retry_ms("THERAPY_ACTIVE") == 0, "active therapy not retried");
    CHECK(sb_stream_retry_ms("SIZE_MISMATCH") == 0, "source change not retried");
    CHECK(sb_stream_retry_ms("bad STREAM_BEGIN") == 0, "malformed not retried");
    CHECK(sb_stream_retry_ms("bad STREAM_END") == 0, "malformed END not retried");
    CHECK(sb_stream_retry_ms("expected size mismatch") == 0,
          "listing disagreement not retried");
    CHECK(sb_stream_retry_ms("truncated block") == 0, "residual not retried");
    CHECK(sb_stream_retry_ms("missing sha256") == 0, "missing field not retried");
    CHECK(sb_stream_retry_ms("") == 0, "empty code not retried");
    CHECK(sb_stream_retry_ms(NULL) == 0, "NULL code not retried");
    /* exact-match only: prefixes/truncations must not retry */
    CHECK(sb_stream_retry_ms("STAL") == 0, "truncated STALE not retried");
    CHECK(sb_stream_retry_ms("STALE ") == 0, "padded STALE not retried");
    CHECK(sb_stream_retry_ms("seq") == 0, "prefix of seq gap not retried");
}

static void test_get_drift_retry_policy(void)
{
    /* Transport failures (empty code) retry with a lengthening backoff —
     * the request typically lands while the bridge is still tearing the
     * previous stream down. */
    CHECK(sb_get_drift_retry_ms("", 0) == 1000, "transport retry 1 s");
    CHECK(sb_get_drift_retry_ms("", 1) == 2000, "transport retry 2 s");
    CHECK(sb_get_drift_retry_ms("", 2) == 3000, "transport retry 3 s");
    CHECK(sb_get_drift_retry_ms(NULL, 0) == 1000, "NULL code is transport");
    /* Deferrable bridge refusals mirror the stream policy. */
    CHECK(sb_get_drift_retry_ms("BUSY", 0) == 1500, "BUSY waits out teardown");
    CHECK(sb_get_drift_retry_ms("STALE", 0) == 12000, "STALE waits out rescan");
    /* Explicit bridge answers are final — the bridge cleanly refused, so
     * retrying can only return the same verdict. */
    CHECK(sb_get_drift_retry_ms("METADATA_UNAVAILABLE", 0) == 0,
          "metadata-unavailable is final");
    CHECK(sb_get_drift_retry_ms("BAD_REQUEST", 0) == 0, "bad request final");
    CHECK(sb_get_drift_retry_ms("THERAPY_ACTIVE", 0) == 0,
          "therapy gate is final");
    CHECK(sb_get_drift_retry_ms("SIZE_MISMATCH", 0) == 0, "mismatch final");
}

static void test_next_day(void)
{
    static const char *const ok[][2] = {
        {"20261226", "20261227"}, {"20261130", "20261201"},
        {"20261231", "20270101"}, {"20260228", "20260301"},
        {"20280228", "20280229"}, {"20280229", "20280301"},
        {"21000228", "21000301"}, {"20000228", "20000229"},
        {"20260430", "20260501"}, {"20260930", "20261001"},
    };
    char out[9];
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        out[0] = '\0';
        CHECK(sb_next_day(ok[i][0], out), ok[i][0]);
        CHECK_STR(out, ok[i][1], "next day");
    }
    static const char *const bad[] = {
        "", "2026122", "202612266", "2026122x", "20261301", "20260001",
        "20260100", "20260229", "20260431", "99991231",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!sb_next_day(bad[i], out), bad[i]);
    CHECK(!sb_next_day(NULL, out), "NULL day");
}

/* A scripted bridge: it answers for `session_day` only, like the real one,
 * after `fail_n` requests that fail with `fail_code`. */
typedef struct {
    const char *session_day, *fail_code, *fail_day;
    int fail_n, gets, waits;
    unsigned waited_ms;
    bool link_up;
    char asked[8][9];
} fake_bridge_t;

static cJSON *fake_get(void *ctx, const char *day, char *code, size_t cap)
{
    fake_bridge_t *b = ctx;
    if (b->gets < 8) snprintf(b->asked[b->gets], 9, "%s", day);
    b->gets++;
    if (b->fail_n > 0 && (!b->fail_day || !strcmp(b->fail_day, day))) {
        b->fail_n--;
        snprintf(code, cap, "%s", b->fail_code);
        return NULL;
    }
    if (!b->session_day || strcmp(b->session_day, day) != 0) {
        snprintf(code, cap, "METADATA_UNAVAILABLE");
        return NULL;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "schema", 5);
    return r;
}

static bool fake_wait(void *ctx, unsigned ms)
{
    fake_bridge_t *b = ctx;
    b->waits++;
    b->waited_ms += ms;
    return b->link_up;
}

static void test_drift_fetch(void)
{
    char code[32];

    /* The bridge's latest session is of the day asked for. */
    fake_bridge_t b = {.session_day = "20261226", .link_up = true};
    cJSON *r = sb_drift_fetch("20261226", fake_get, fake_wait, &b,
                              code, sizeof(code));
    CHECK(r != NULL && b.gets == 1, "own day answers at once");
    CHECK(r && !cJSON_GetObjectItem(r, "answered_day"),
          "own record is not marked");
    cJSON_Delete(r);

    /* #392: a mask-on after noon moved the bridge on to the next day. */
    b = (fake_bridge_t){.session_day = "20261227", .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r != NULL && b.gets == 2, "day before the latest session answers");
    if (r) {
        CHECK_STR(cJSON_GetStringValue(cJSON_GetObjectItem(r, "requested_day")),
                  "20261226", "requested day recorded");
        CHECK_STR(cJSON_GetStringValue(cJSON_GetObjectItem(r, "answered_day")),
                  "20261227", "answered day recorded");
    }
    cJSON_Delete(r);

    /* Two days back is unrelated: refused, and settled. */
    b = (fake_bridge_t){.session_day = "20261228", .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL && b.gets == 2 && b.waits == 0, "older day is refused");
    CHECK_STR(code, "METADATA_UNAVAILABLE", "refusal is settled");
    CHECK_STR(b.asked[1], "20261227", "only the following day is tried");

    /* The day after the latest session does not borrow from the past. */
    b = (fake_bridge_t){.session_day = "20261225", .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL, "earlier session is not borrowed");

    /* Transport failures retry; three in a row leave the day pending. */
    b = (fake_bridge_t){.session_day = "20261226", .fail_code = "",
                        .fail_n = 2, .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r != NULL && b.gets == 3 && b.waited_ms == 3000,
          "third attempt lands");
    cJSON_Delete(r);
    b = (fake_bridge_t){.session_day = "20261226", .fail_code = "",
                        .fail_n = 9, .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL && b.gets == 3 && !code[0], "transport failure is open");

    /* A failure on the following day is not a refusal either. */
    b = (fake_bridge_t){.session_day = "20261227", .fail_code = "",
                        .fail_day = "20261227", .fail_n = 9, .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL && b.gets == 4 && !code[0], "open on the second question");

    /* Other refusals are final and do not reach for the next day. */
    b = (fake_bridge_t){.session_day = "20261227", .fail_code = "BAD_REQUEST",
                        .fail_n = 1, .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL && b.gets == 1, "bad request is final");
    CHECK_STR(code, "BAD_REQUEST", "bad request code kept");

    /* A bridge short on memory has not answered: open, for either day. */
    static const char *const open_codes[] = {"RESOURCE_LIMIT", "BUSY", "STALE"};
    static const char *const fail_days[] = {"20261226", "20261227"};
    for (size_t i = 0; i < 3; i++) {
        for (size_t d = 0; d < 2; d++) {
            b = (fake_bridge_t){.session_day = "20261227",
                                .fail_code = open_codes[i],
                                .fail_day = fail_days[d],
                                .fail_n = 9, .link_up = true};
            r = sb_drift_fetch("20261226", fake_get, fake_wait, &b,
                               code, sizeof(code));
            CHECK(r == NULL && !code[0], open_codes[i]);
            CHECK_STR(b.asked[b.gets - 1], fail_days[d], "stops at that day");
            cJSON_Delete(r);
        }
    }

    /* Any other refusal for the following day settles on the first one. */
    b = (fake_bridge_t){.session_day = "20261227", .fail_code = "BAD_REQUEST",
                        .fail_day = "20261227", .fail_n = 1, .link_up = true};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL && b.gets == 2, "refused on the second question");
    CHECK_STR(code, "METADATA_UNAVAILABLE", "the first refusal is reported");

    /* A lost link stops the retries. */
    b = (fake_bridge_t){.session_day = "20261226", .fail_code = "",
                        .fail_n = 9, .link_up = false};
    r = sb_drift_fetch("20261226", fake_get, fake_wait, &b, code, sizeof(code));
    CHECK(r == NULL && b.gets == 1 && !code[0], "lost link stops");
}

/* A borrowed record fills a gap; it never replaces the day's own record. */
static void test_drift_may_store(void)
{
    char code[32];
    fake_bridge_t b = {.session_day = "20261227", .link_up = true};
    cJSON *borrowed = sb_drift_fetch("20261226", fake_get, fake_wait, &b,
                                     code, sizeof(code));
    cJSON *own = sb_drift_fetch("20261227", fake_get, fake_wait, &b,
                                code, sizeof(code));
    CHECK(borrowed && own, "both records fetched");
    CHECK(sb_drift_may_store(borrowed, false, false), "borrowed: no sidecar");
    CHECK(sb_drift_may_store(borrowed, true, true), "borrowed: placeholder");
    CHECK(!sb_drift_may_store(borrowed, true, false),
          "borrowed never replaces a good record");
    CHECK(sb_drift_may_store(own, false, false), "own: no sidecar");
    CHECK(sb_drift_may_store(own, true, true), "own: placeholder");
    CHECK(sb_drift_may_store(own, true, false), "own: refreshes itself");
    cJSON_Delete(borrowed);
    cJSON_Delete(own);
}

/* Compact-frame sequence check, modulo 65536: duplicates behind the
 * expected position must be dropped, forward jumps are lost frames. */
static void test_seq_class(void)
{
    CHECK(sb_seq_class(0, 0) == SB_SEQ_ACCEPT, "first frame accepts");
    CHECK(sb_seq_class(7, 7) == SB_SEQ_ACCEPT, "in-order frame accepts");
    CHECK(sb_seq_class(6, 7) == SB_SEQ_DUP, "one-behind is a duplicate");
    CHECK(sb_seq_class(0, 7) == SB_SEQ_DUP, "re-send from far behind");
    CHECK(sb_seq_class(8, 7) == SB_SEQ_GAP, "one-ahead means a lost frame");
    CHECK(sb_seq_class(700, 7) == SB_SEQ_GAP, "large forward jump is a gap");
    /* wrap-around: the counter crosses 65535→0 continuously, and a frame
     * that stayed behind the wrap is still a duplicate, not a gap       */
    CHECK(sb_seq_class(0, 0) == SB_SEQ_ACCEPT, "wrapped position accepts");
    CHECK(sb_seq_class(65535, 0) == SB_SEQ_DUP, "pre-wrap frame is dup");
    CHECK(sb_seq_class(1, 0) == SB_SEQ_GAP, "post-wrap forward jump is gap");
    CHECK(sb_seq_class(65534, 65535) == SB_SEQ_DUP, "one before wrap dup");
    /* boundary: forward distances below half the space are gaps; the
     * exact midpoint is pinned to DUP (a real gap terminates on the next
     * in-order frame anyway, so the ambiguous edge must not)           */
    CHECK(sb_seq_class(32772, 5) == SB_SEQ_GAP,
          "forward distance 32767 is a gap");
    CHECK(sb_seq_class(32773, 5) == SB_SEQ_DUP,
          "midpoint 0x8000 is pinned to dup");
}

/* Strict u64 decimal parse — the whole string must be digits. */
static void test_parse_u64(void)
{
    uint64_t v = 0;
    CHECK(sb_parse_u64_str("0", &v) && v == 0, "zero parses");
    CHECK(sb_parse_u64_str("12345", &v) && v == 12345, "plain parses");
    CHECK(sb_parse_u64_str("18446744073709551615", &v) &&
          v == 18446744073709551615ULL, "u64 max parses");
    CHECK(!sb_parse_u64_str("18446744073709551616", &v),
          "u64 overflow rejected");
    CHECK(!sb_parse_u64_str("99999999999999999999", &v),
          "long overflow rejected");
    CHECK(!sb_parse_u64_str("12x", &v), "trailing junk rejected");
    CHECK(!sb_parse_u64_str("x12", &v), "leading junk rejected");
    CHECK(!sb_parse_u64_str("12 3", &v), "embedded space rejected");
    CHECK(!sb_parse_u64_str("", &v), "empty rejected");
    CHECK(!sb_parse_u64_str("-1", &v), "sign rejected");
    CHECK(!sb_parse_u64_str(NULL, &v), "NULL rejected");
    CHECK(sb_parse_u64_str("12", NULL), "NULL out is validate-only");
}

static void test_hex_str_ok(void)
{
    const char *h64 =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    CHECK(sb_hex_str_ok(h64, 64), "64-hex sha accepted");
    CHECK(sb_hex_str_ok(h64, 63) == false, "short sha rejected");
    CHECK(sb_hex_str_ok(h64, 65) == false, "long sha rejected");
    char bad[65];
    memcpy(bad, h64, 64);
    bad[63] = 'g';
    bad[64] = '\0';
    CHECK(!sb_hex_str_ok(bad, 64), "non-hex char rejected");
    memcpy(bad, h64, 64);
    bad[10] = 'F';
    CHECK(sb_hex_str_ok(bad, 64), "uppercase hex accepted");
    CHECK(!sb_hex_str_ok(NULL, 64), "NULL rejected");
    CHECK(sb_hex_str_ok("", 0), "empty with n=0 vacuously true");
}

static void test_root_names(void)
{
    CHECK(sb_root_name_index("STR.edf") == 0, "canonical STR index");
    CHECK(sb_root_name_index("str.EDF") == 0, "mixed-case STR index");
    CHECK_STR(sb_root_canonical_name("str.EDF"), "STR.edf",
              "mixed-case STR canonical name");
    CHECK_STR(sb_root_canonical_name("IDENTIFICATION.JSON"), "Identification.json",
              "mixed-case identification canonical name");
    CHECK_STR(sb_root_canonical_name("currentsettings.json"), "CurrentSettings.json",
              "mixed-case settings canonical name");
    CHECK(sb_root_canonical_name("other.edf") == NULL, "unknown root name");
    CHECK(sb_root_name_index("") == -1, "empty root name");
    CHECK(sb_root_name_index(NULL) == -1, "NULL root name");
    CHECK(sb_root_name_has_path_separator("A/STR.edf"), "slash rejected");
    CHECK(sb_root_name_has_path_separator("A\\STR.edf"), "backslash rejected");
    CHECK(!sb_root_name_has_path_separator("STR.edf"), "plain name accepted");
}

static void test_root_cache_action(void)
{
    int64_t checked = 0;
    CHECK(sb_root_cache_action(true, false, false, 100, &checked) == SB_ROOT_RESTORE,
          "uncommitted root is restored for retry");
    CHECK(sb_root_cache_action(false, true, false, 100, &checked) == SB_ROOT_RESTORE,
          "changed tuple is not skipped");
    CHECK(sb_root_cache_action(true, true, false, 100, &checked) == SB_ROOT_SKIP_COMMITTED &&
          checked == 100, "committed root starts bounded recheck window");
    CHECK(sb_root_cache_action(true, true, false, 101, &checked) == SB_ROOT_SKIP_COMMITTED,
          "unchanged committed root is not pulled again");
    CHECK(sb_root_cache_action(true, true, true, 101, &checked) == SB_ROOT_RESTORE,
          "staged settings can restore their previously committed identity");
    CHECK(sb_root_cache_action(true, true, true, 100 + SB_ROOT_RECHECK_MS, &checked) == SB_ROOT_RECHECK,
          "same tuple is periodically rechecked for rewrites");
    CHECK(sb_root_cache_action(true, true, false, 20, &checked) == SB_ROOT_SKIP_COMMITTED &&
          checked == 20, "clock restart begins a new recheck window");
}

static void test_stream_begin_match(void)
{
    char err[64];
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "directory", "A:\\");
    cJSON_AddStringToObject(r, "name", "STR.EDF");
    cJSON_AddStringToObject(r, "listed_size", "1024");
    cJSON *before = cJSON_CreateObject();
    cJSON_AddStringToObject(before, "size", "1024");
    cJSON_AddStringToObject(before, "ts", "2026-01-01");
    cJSON_AddItemToObject(r, "source_before", before);

    CHECK(sb_stream_begin_matches(r, "a:\\", "STR.EDF", "1024",
                                  "2026-01-01", false, err, sizeof(err)),
          "matching begin accepted");
    CHECK(!sb_stream_begin_matches(r, "A:\\", "STR.edf", "1024",
                                   "2026-01-01", false, err, sizeof(err)),
          "name is matched exactly");
    CHECK(!sb_stream_begin_matches(r, "A:\\", "STR.EDF", "2048",
                                   "2026-01-01", false, err, sizeof(err)),
          "listed size mismatch rejected");
    CHECK(!sb_stream_begin_matches(r, "A:\\", "STR.EDF", "1024",
                                   "2026-01-02", false, err, sizeof(err)),
          "source timestamp mismatch rejected");
    CHECK(!sb_stream_begin_matches(r, "A:\\", "STR.EDF", "1024",
                                   NULL, true, err, sizeof(err)),
          "non-null source timestamp rejected when null expected");
    cJSON_Delete(r);

    cJSON *n = cJSON_CreateObject();
    cJSON_AddStringToObject(n, "directory", "A:\\");
    cJSON_AddStringToObject(n, "name", "STR.edf");
    cJSON_AddStringToObject(n, "listed_size", "1024");
    cJSON *nb = cJSON_CreateObject();
    cJSON_AddStringToObject(nb, "size", "1024");
    cJSON_AddNullToObject(nb, "ts");
    cJSON_AddItemToObject(n, "source_before", nb);
    CHECK(sb_stream_begin_matches(n, "A:\\", "STR.edf", "1024",
                                  NULL, true, err, sizeof(err)),
          "null source timestamp accepted");
    CHECK(!sb_stream_begin_matches(n, "A:\\", "STR.edf", "1024",
                                   "2026-01-01", false, err, sizeof(err)),
          "null source timestamp rejected when a value is expected");
    cJSON_Delete(n);

    /* The bridge reports directories in logical form ("/", "/SETTINGS",
     * "/DATALOG/<day>") while the client requests drive-prefixed paths. */
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "directory", "/SETTINGS");
    cJSON_AddStringToObject(d, "name", "CurrentSettings.json");
    cJSON_AddStringToObject(d, "listed_size", "3072");
    cJSON *db = cJSON_CreateObject();
    cJSON_AddStringToObject(db, "size", "3072");
    cJSON_AddNullToObject(db, "ts");
    cJSON_AddItemToObject(d, "source_before", db);
    CHECK(sb_stream_begin_matches(d, "A:\\SETTINGS", "CurrentSettings.json",
                                  "3072", NULL, true, err, sizeof(err)),
          "logical SETTINGS directory matches drive-prefixed request");
    CHECK(!sb_stream_begin_matches(d, "A:\\", "CurrentSettings.json",
                                   "3072", NULL, true, err, sizeof(err)),
          "SETTINGS listing does not match root request");
    cJSON_Delete(d);

    cJSON *rl = cJSON_CreateObject();
    cJSON_AddStringToObject(rl, "directory", "/");
    cJSON_AddStringToObject(rl, "name", "STR.edf");
    cJSON_AddStringToObject(rl, "listed_size", "1024");
    cJSON *rb = cJSON_CreateObject();
    cJSON_AddStringToObject(rb, "size", "1024");
    cJSON_AddStringToObject(rb, "ts", "2026-01-01 00:00:00");
    cJSON_AddItemToObject(rl, "source_before", rb);
    CHECK(sb_stream_begin_matches(rl, "A:\\", "STR.edf", "1024",
                                  "2026-01-01 00:00:00", false,
                                  err, sizeof(err)),
          "logical root directory matches A:\\ request");

    cJSON *dd = cJSON_CreateObject();
    cJSON_AddStringToObject(dd, "directory", "/DATALOG/20240101");
    cJSON_AddStringToObject(dd, "name", "20240101_220000_BRP.edf");
    cJSON_AddStringToObject(dd, "listed_size", "1024");
    cJSON *db2 = cJSON_CreateObject();
    cJSON_AddStringToObject(db2, "size", "1024");
    cJSON_AddStringToObject(db2, "ts", "t");
    cJSON_AddItemToObject(dd, "source_before", db2);
    CHECK(sb_stream_begin_matches(dd, "A:\\DATALOG\\20240101",
                                  "20240101_220000_BRP.edf", "1024", "t",
                                  false, err, sizeof(err)),
          "logical day directory matches DATALOG request");
    cJSON_Delete(dd);
    cJSON_Delete(rl);
}

static void test_catalog_window(void)
{
    sb_catalog_window_t w;
    sb_catalog_window_init(&w, 5, 2, true, true);
    CHECK(sb_catalog_window_accept(&w, "20240105"), "accept newest day");
    w.checked++;
    CHECK(sb_catalog_window_accept(&w, "20240101"), "accept next existing day");
    w.checked++;
    CHECK(sb_catalog_window_ready(&w), "complete existing-folder window succeeds");

    sb_catalog_window_init(&w, 5, 1, false, true);
    CHECK(sb_catalog_window_accept(&w, "20240105"), "accept warming catalog day");
    w.checked++;
    CHECK(!sb_catalog_window_ready(&w), "unknown parent coverage remains incomplete");

    sb_catalog_window_init(&w, 5, 1, true, true);
    CHECK(sb_catalog_window_accept(&w, "20240105"), "accept not-scanned day");
    sb_catalog_window_failed(&w, "NOT_SCANNED");
    CHECK(w.warming == 1 && w.failed == 0 && !sb_catalog_window_ready(&w),
          "not-scanned is aggregated as warming, not success");
    sb_catalog_window_failed(&w, "TIMEOUT");
    CHECK(w.failed == 1, "real failures remain errors");

    sb_catalog_window_init(&w, 5, 2, true, true);
    CHECK(sb_catalog_window_accept(&w, "20240105"), "accept first row");
    CHECK(!sb_catalog_window_accept(&w, "20240105") && !sb_catalog_window_ready(&w),
          "duplicate day cannot produce a complete window");
    sb_catalog_window_init(&w, 1, 2, true, true);
    CHECK(w.failed && !sb_catalog_window_ready(&w), "oversized listing is incomplete");
    CHECK(!sb_catalog_window_accept(&w, "2024x105"), "invalid day is rejected");

    cJSON *listing = cJSON_CreateObject();
    CHECK(sb_catalog_unpaged(listing), "current unpaged protocol accepted");
    cJSON_AddBoolToObject(listing, "has_more", true);
    CHECK(!sb_catalog_unpaged(listing), "partial paginated listing rejected");
    cJSON_Delete(listing);
}

int main(void)
{
    test_header();
    test_delta16();
    test_codecs();
    test_paths();
    test_rsp_classify();
    test_stream_begin_match();
    test_retry_policy();
    test_get_drift_retry_policy();
    test_next_day();
    test_drift_fetch();
    test_drift_may_store();
    test_seq_class();
    test_parse_u64();
    test_hex_str_ok();
    test_root_names();
    test_root_cache_action();
    test_catalog_window();
    printf("sb_ble_test: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
