/*
 * SomnoTrace - SomnoBridge wire helpers (pure, host-testable)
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

/* The parts of the SomnoBridge client that are pure logic: the 16-byte frame
 * header, the v2 block codecs, and the bridge-path → IMPORT/ mapping.  Kept
 * out of sb_ble.c so scripts/sb_ble_test.c can exercise them on the host
 * (sb_ble.c itself needs NimBLE and cannot be linked there). */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_HDR_LEN 16

#define SB_KIND_JSON_REQ  1
#define SB_KIND_JSON_RSP  2
#define SB_KIND_FILE      3
#define SB_KIND_ACK       4
#define SB_KIND_ABORT     5
#define SB_KIND_TIME_REQ  6
#define SB_KIND_TIME_RSP  7
#define SB_KIND_TIME_CMT  8
#define SB_KIND_EVIDENCE  9
#define SB_KIND_STREAM2   10

#define SB_FLAG_START 0x0001
#define SB_FLAG_END   0x0002

/* Little-endian frame header: ver(1) kind(1) flags(2) request_id(4) offset(8). */
void sb_hdr_pack(uint8_t *p, uint8_t kind, uint16_t flags, uint32_t rid,
                 uint64_t off);
bool sb_hdr_parse(const uint8_t *p, size_t n, uint8_t *kind, uint16_t *flags,
                  uint32_t *rid, uint64_t *off);

/* Inverse uint16 prefix-sum, in place (codec 2's second stage). */
void sb_delta16(uint8_t *buf, uint32_t len);

/* Decode one v2 block (codec 0 raw, 1 raw deflate, 2 deflate + delta16).
 * Returns true when exactly raw_len bytes were produced. */
bool sb_v2_block(uint8_t codec, const uint8_t *enc, uint32_t enc_len,
                 uint8_t *out, uint32_t raw_len);

/* Bridge directory → staging target under IMPORT/.
 *   "A:\DATALOG\20261023" → IMPORT/DATALOG/20261023/<name>, day="20261023"
 *   "A:\SETTINGS"         → IMPORT/SETTINGS/<name>,          day=""
 *   "A:\"                 → IMPORT/<name>,                   day=""
 * Accepts a missing drive prefix and either separator, because the reference
 * client and the spec's examples disagree on the spelling.  Returns false on
 * anything else (never guesses a path). */
bool sb_stage_path(const char *directory, const char *name, char *out,
                   size_t cap, char *day, size_t day_cap);

struct cJSON;

/* Stream-op response classification (STREAM_BEGIN / STREAM_END shapes).
 * SB_RSP_OK    — ok:true with a result object; *result receives it
 * SB_RSP_ERROR — a protocol rejection; error.code copied (bounded) to `code`
 * SB_RSP_BAD   — anything else: malformed or an unexpected shape          */
typedef enum {
    SB_RSP_OK = 0,
    SB_RSP_ERROR,
    SB_RSP_BAD
} sb_rsp_kind_t;
sb_rsp_kind_t sb_rsp_classify(const struct cJSON *root, struct cJSON **result,
                              char *code, size_t code_cap);

/* Validate a STREAM_BEGIN result against the requested source tuple before
 * granting credit.  `expected_size`/`expected_ts` may be NULL when the caller
 * has no listing tuple; the directory/name check still applies. */
bool sb_stream_begin_matches(const struct cJSON *result,
                             const char *directory, const char *name,
                             const char *expected_size,
                             const char *expected_ts, bool ts_is_null,
                             char *err, size_t err_cap);

/* How long to wait before retrying a transient stream error: STALE means
 * the bridge queued a day rescan (~10 s); BUSY means the previous stream
 * is still tearing down.  Local transport terminations (sequence gap,
 * decode failure, dead air, link loss) restart the whole file after a
 * short settle.  0 for anything not retryable. */
unsigned sb_stream_retry_ms(const char *code);

/* Retry policy for the GET_DRIFT sidecar fetch that runs at the end of
 * each day's file sync.  An empty code is a transport failure (timeout,
 * dead air, invalid response) — observed when the request lands while the
 * bridge is still tearing the previous stream down.  BUSY/STALE are the
 * same deferrable bridge refusals as on the stream path.  Any other
 * explicit bridge answer — METADATA_UNAVAILABLE ("nothing for this day"),
 * BAD_REQUEST, therapy gates — is final and must not be retried.
 * `attempt` is the 0-based attempt index so waits can lengthen mildly. */
unsigned sb_get_drift_retry_ms(const char *code, int attempt);

/* The calendar day after `day` ("YYYYMMDD").  False for a malformed day. */
bool sb_next_day(const char *day, char out[9]);

/* One GET_DRIFT exchange.  Returns the record (caller frees), or NULL with
 * the bridge's error code in `code` — empty for a transport failure. */
typedef struct cJSON *(*sb_drift_get_fn)(void *ctx, const char *day,
                                         char *code, size_t code_cap);
/* Back off between attempts.  False when the link is gone: stop trying. */
typedef bool (*sb_drift_wait_fn)(void *ctx, unsigned ms);

/* Fetch the drift record that applies to `day`, with the retry policy above.
 *
 * The bridge keeps drift for its latest session only, and answers
 * METADATA_UNAVAILABLE for every other day.  A DATALOG day ends at noon, so
 * a mask-on just after noon makes the day that ended moments ago "another
 * day" before its files were ever synced (#392).  The machine's clock is the
 * same one, so in that case the record of the following day is used; it is
 * marked with "requested_day" and "answered_day".  Older days stay
 * unavailable, as the bridge intends.
 *
 * NULL when there is no record: `code` holds the final refusal for `day`, or
 * is empty when the question stays open, for either day: a transport failure,
 * or a bridge that is still BUSY/STALE after the retries or answers
 * RESOURCE_LIMIT (short on memory).  The caller asks again on a later pass. */
struct cJSON *sb_drift_fetch(const char *day, sb_drift_get_fn get,
                             sb_drift_wait_fn wait, void *ctx,
                             char *code, size_t code_cap);

/* Whether a record from sb_drift_fetch() may be written over what the day
 * already has.  The day's own record always may.  One borrowed from the
 * following day only fills a gap: no sidecar yet, or a pending placeholder. */
bool sb_drift_may_store(const struct cJSON *rec, bool have_sidecar,
                        bool sidecar_pending);

/* Compact-frame sequence check, modulo 65536.  Frames behind the expected
 * counter by >= 0x8000 (a backward distance) are duplicates of already
 * received frames — the sender never reuses seq — and must be dropped.
 * A forward jump means frames were lost; the splice that would follow is
 * unrecoverable, so the stream must be terminated rather than continued. */
typedef enum {
    SB_SEQ_ACCEPT = 0,
    SB_SEQ_DUP,
    SB_SEQ_GAP
} sb_seq_kind_t;
sb_seq_kind_t sb_seq_class(uint16_t seq, uint16_t expected);

/* Strict unsigned-64 decimal parse: the whole string must be 1-20 digits
 * and fit — partial parses and trailing junk are rejected. */
bool sb_parse_u64_str(const char *s, uint64_t *out);

/* True when s is exactly n hex digits (either case). */
bool sb_hex_str_ok(const char *s, size_t n);

/* The bridge lists existing folders, not every calendar day.  A complete
 * global catalog is still required because this protocol has no independent
 * parent-enumeration-complete or pagination marker. */
typedef struct {
    int offered, accepted, checked, warming, failed;
    bool catalog_complete, hot_ready;
    char previous[9];
} sb_catalog_window_t;
void sb_catalog_window_init(sb_catalog_window_t *window, int requested, int offered,
                            bool catalog_complete, bool hot_ready);
bool sb_catalog_window_accept(sb_catalog_window_t *window, const char *day);
void sb_catalog_window_failed(sb_catalog_window_t *window, const char *code);
bool sb_catalog_window_ready(const sb_catalog_window_t *window);
bool sb_catalog_unpaged(const struct cJSON *result);
