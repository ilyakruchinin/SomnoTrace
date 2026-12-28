/*
 * SomnoTrace - Project S pure logic: domain, pairing, unit IDs, dispositions, ledger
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

#pragma once

/* Everything in here is plain C11 with no ESP-IDF dependency, so the host
 * suite exercises the same code the device runs.  Hashing goes through
 * projects_crypto.h (mbedTLS on the device, a small reference SHA-256 in the
 * host tests).
 *
 * Nothing here knows a service name or a domain: the destination is always
 * whatever the user typed into a slot. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS_DOMAIN_MAX     200   /* base domain, without "upload."            */
#define PS_HOST_MAX       (7 + PS_DOMAIN_MAX)   /* "upload." + base          */
#define PS_ID_LEN         26    /* lowercase base32 of 16 bytes / HMAC[:26]   */
#define PS_DIGEST_LEN     43    /* base64url(SHA-256), no padding             */
#define PS_BEARER_LEN     50    /* "sc_dev_" + base64url(32 bytes)            */
#define PS_REQUEST_MAX    (5 + PS_DIGEST_LEN + 1 + PS_DOMAIN_MAX)  /* psr1.<d>.<base> */
#define PS_CODE_LEN       8
#define PS_SHA_B64_LEN    44    /* standard base64 of 32 bytes, padded        */

/* ── Domain field (§11.2) ─────────────────────────────────────────── */

typedef enum {
    PS_DOM_OK = 0,
    PS_DOM_EMPTY,
    PS_DOM_TOO_LONG,
    PS_DOM_NOT_ASCII,
    PS_DOM_SCHEME,
    PS_DOM_PORT,
    PS_DOM_PATH,
    PS_DOM_TRAILING_DOT,
    PS_DOM_IP,
    PS_DOM_ONE_LABEL,
    PS_DOM_BAD_LABEL,
} ps_dom_err_t;

/* Canonicalise what the user typed into a base domain: trims surrounding
 * spaces, folds ASCII to lowercase and then accepts only a DNS name of at
 * least two labels.  `out` must hold PS_DOMAIN_MAX + 1 bytes. */
ps_dom_err_t ps_domain_canon(const char *in, char *out, size_t out_cap);
const char *ps_domain_err_text(ps_dom_err_t e);

/* "upload." + base.  False when it does not fit. */
bool ps_upload_host(const char *base, char *out, size_t out_cap);

/* ── Encodings ────────────────────────────────────────────────────── */

/* Base64 (standard alphabet, padded) or base64url (no padding).  Returns the
 * length written, 0 when `out` is too small. */
size_t ps_b64(const uint8_t *in, size_t n, char *out, size_t cap, bool url);
/* Lowercase RFC 4648 base32 without padding. */
size_t ps_b32(const uint8_t *in, size_t n, char *out, size_t cap);
/* 26 characters of [a-z2-7]: the shape of every server-issued ID. */
bool ps_is_id(const char *s);

/* ── Pairing (§10) ────────────────────────────────────────────────── */

/* Bearer "sc_dev_" + base64url(rnd).  `out` holds PS_BEARER_LEN + 1. */
void ps_bearer_make(const uint8_t rnd[32], char *out, size_t cap);
bool ps_bearer_valid(const char *bearer);
/* "psr1." + base64url(SHA-256(bearer)) + "." + base. */
bool ps_pairing_request(const char *bearer, const char *base, char *out, size_t cap);
/* Normalise a typed code the way the server does (uppercase, drop spaces
 * and hyphens, O→0, I/L→1) and check it is 8 Crockford base32 symbols.
 * `out` holds PS_CODE_LEN + 1. */
bool ps_code_normalise(const char *in, char *out, size_t cap);

/* Slot pairing states.  Persisted as a number: append only. */
typedef enum {
    PS_ST_NONE = 0,     /* no credential                                    */
    PS_ST_PENDING,      /* credential made, waiting for the code            */
    PS_ST_ACTIVE,       /* activated                                        */
    PS_ST_STOPPED,      /* rejected/expired/revoked: needs pairing again    */
} ps_slot_state_t;

const char *ps_state_name(ps_slot_state_t s);

/* What activation of a pending slot does with the local upload history
 * (§10.4, §11.4). */
typedef enum {
    PS_DEST_KEEP = 0,   /* same destination_id: keep ledger, salt, history  */
    PS_DEST_RESET,      /* new or different: new salt, empty ledger, new-only */
} ps_dest_decision_t;

ps_dest_decision_t ps_dest_decide(const char *old_dest, const char *new_dest);

/* Outcome of POST /v2/device/activate for the slot state machine. */
typedef enum {
    PS_ACT_RES_ACTIVE = 0,     /* paired                                      */
    PS_ACT_RES_WRONG_CODE,     /* stay pending, ask again                     */
    PS_ACT_RES_RESTART,        /* expired/failed/unknown: back to none        */
    PS_ACT_RES_RETRY,          /* network, 5xx, 429, paused: stay pending     */
    PS_ACT_RES_BAD_REQUEST,    /* client bug: stay pending                    */
} ps_activate_result_t;

ps_activate_result_t ps_activate_classify(int http_status, const char *error_code,
                                          const char *body_state);
/* The state a pending slot moves to for an activation result. */
ps_slot_state_t ps_activate_next_state(ps_activate_result_t r);

/* ── Unit IDs (§11.4) ─────────────────────────────────────────────── */

/* base32(HMAC-SHA256(unit_salt, "<path>|<start>"))[:26] */
void ps_unit_id(const uint8_t salt[16], const char *local_path, int64_t start_s,
                char *out, size_t cap);
/* Idempotency key for one attempt at one revision of one unit content.  It is
 * deterministic so a lost response is retried with the same key; `gen` moves
 * on only when the server says the batch it named has expired. */
void ps_idem_key(const uint8_t salt[16], const char *unit_id, int revision,
                 const uint8_t content[8], int gen, char *out, size_t cap);

/* ── Machine and ring identity (§11.7) ────────────────────────────── */

#define PS_HW_KEY_LEN     32
#define PS_SERIAL_MAX     48    /* longest serial accepted for coding        */
#define PS_CODE_SHOW      4     /* display code: first 4 characters of hw    */

/* Base64url without padding (padding tolerated) into exactly `want` bytes. */
bool ps_b64url_decode(const char *in, uint8_t *out, size_t want);
/* ASCII uppercase without spaces, '-', '_' and '.'; false when the result is
 * shorter than 6, longer than PS_SERIAL_MAX or not [A-Z0-9]. */
bool ps_serial_normalise(const char *in, char *out, size_t cap);
/* hw = base32(HMAC-SHA256(hw_key, "hw-v<v>" 0 kind 0 serial))[:26]; kind is
 * "cpap" or "ring".  False (no source) when the serial is unusable. */
bool ps_hw_id(const uint8_t key[PS_HW_KEY_LEN], int key_v, const char *kind,
              const char *serial, char *out, size_t cap);
/* First 4 characters of hw, uppercased.  `out` holds PS_CODE_SHOW + 1. */
void ps_display_code(const char *hw, char *out, size_t cap);

/* ── settings/2 (§9.10) ───────────────────────────────────────────── */

typedef enum {
    PS_MODE_UNKNOWN = 0, PS_MODE_CPAP, PS_MODE_APAP, PS_MODE_APAP_HER, PS_MODE_S,
    PS_MODE_ST, PS_MODE_T, PS_MODE_VAUTO, PS_MODE_ASV, PS_MODE_ASVAUTO,
    PS_MODE_IVAPS, PS_MODE_PAC,
    PS_MODE_COUNT
} ps_mode_t;

/* Every setting, in the order the file lists them. */
typedef enum {
    PS_SET_PRESSURE = 0, PS_SET_PRESSURE_MIN, PS_SET_PRESSURE_MAX, PS_SET_IPAP,
    PS_SET_EPAP, PS_SET_IPAP_MAX, PS_SET_EPAP_MIN, PS_SET_EPAP_MAX, PS_SET_PS,
    PS_SET_PS_MIN, PS_SET_PS_MAX, PS_SET_RESP_RATE, PS_SET_TI_MIN, PS_SET_TI_MAX,
    PS_SET_TI, PS_SET_RISE_MS, PS_SET_TRIGGER, PS_SET_CYCLE, PS_SET_EASY_BREATHE,
    PS_SET_EPR, PS_SET_EPR_TYPE, PS_SET_RESPONSE, PS_SET_RAMP_MIN,
    PS_SET_RAMP_PRESSURE, PS_SET_HUMIDITY, PS_SET_CLIMATE, PS_SET_TUBE_TEMP_MODE,
    PS_SET_TUBE_TEMP, PS_SET_MASK, PS_SET_SMART_START, PS_SET_AB_FILTER,
    PS_SET_PATIENT_VIEW,
    PS_SET_COUNT
} ps_setting_t;

/* Option values. */
enum { PS_OFF = 0, PS_ON, PS_AUTO };              /* easy_breathe, smart_start, tube_temp_mode */
enum { PS_VERY_LOW = 0, PS_LOW, PS_MEDIUM, PS_HIGH, PS_VERY_HIGH };          /* trigger, cycle */
enum { PS_EPR_FULL_TIME = 0, PS_EPR_RAMP_ONLY };
enum { PS_RESPONSE_STANDARD = 0, PS_RESPONSE_SOFT };
enum { PS_CLIMATE_AUTO = 0, PS_CLIMATE_MANUAL };
enum { PS_MASK_FULL_FACE = 0, PS_MASK_NASAL, PS_MASK_PILLOWS };
enum { PS_FILTER_NO = 0, PS_FILTER_YES };
enum { PS_VIEW_ADVANCED = 0, PS_VIEW_SIMPLE };

#define PS_SET_UNKNOWN   (-1)   /* any setting: not known, left out          */
#define PS_RAMP_AUTO     (-2)   /* ramp_min: "auto"                          */
#define PS_SETTINGS_JSON_CAP 1024  /* the largest file is under 512 bytes    */

/* One session's settings.  Pressures and times in seconds are x 100, breath
 * rate and tube temperature x 10, options one of the values above. */
typedef struct {
    ps_mode_t mode;
    int       v[PS_SET_COUNT];
} ps_settings_t;

/* Every setting unknown. */
void ps_settings_clear(ps_settings_t *s);
/* Compact JSON: schema, mode, then the known settings that belong to the
 * mode.  Unknown and out-of-bounds values are left out, never clamped.
 * Returns the length, or 0 when the mode is unknown or `out` is too small. */
size_t ps_settings_json(const ps_settings_t *s, char *out, size_t cap);

/* ── Time ─────────────────────────────────────────────────────────── */

void ps_iso_utc(int64_t t, char *out, size_t cap);     /* 2026-12-18T03:08:58Z */
bool ps_iso_parse(const char *s, int64_t *out);
/* "20261217" -> "2026-12-17"; false when not 8 digits. */
bool ps_night_label(const char *yyyymmdd, char *out, size_t cap);
/* "2026-12-17" or "20261217" -> 20261217 (0 when invalid). */
uint32_t ps_night_num(const char *s);

/* ── History selection (§11.5) ────────────────────────────────────── */

/* A recording is offered when it started at or after `since_s` (the default
 * "new recordings only", set at activation), or when its night is on or after
 * the date the owner chose with "Upload earlier recordings" (`from_night`,
 * YYYYMMDD, 0 = not chosen). */
bool ps_history_includes(int64_t rec_start_s, uint32_t rec_night,
                         int64_t since_s, uint32_t from_night);
/* Raw PPG goes only where the destination accepts it and the recording ended
 * after accept.ppg_min_end. */
bool ps_ppg_allowed(bool accept_ppg, int64_t rec_end_s, int64_t ppg_min_end_s);

/* ── Device dispositions (§9.9) ───────────────────────────────────── */

typedef enum {
    PS_D_CONTINUE = 0,     /* 200/202                                       */
    PS_D_UNIT_INVALID,     /* 400: terminal for this unit (client bug)      */
    PS_D_STOP,             /* 401: stop the slot, "Pair again"              */
    PS_D_PAUSE,            /* 403 upload_paused/consent_required/other      */
    PS_D_PPG_NOT_PERMITTED,/* 403 ppg_not_permitted: resend without raw PPG */
    PS_D_CONFLICT,         /* 409 revision_conflict/stale_revision          */
    PS_D_BATCH_EXPIRED,    /* 409 batch_expired: new idempotency key        */
    PS_D_TOO_LARGE,        /* 413                                           */
    PS_D_NOT_FOUND,        /* 404                                           */
    PS_D_BACKOFF,          /* 429, 5xx, 3xx, network, 409 busy/incomplete   */
} ps_disp_t;

ps_disp_t ps_api_disposition(int http_status, const char *error_code);

typedef enum {
    PS_PUT_OK = 0,         /* 2xx                                           */
    PS_PUT_EXISTS,         /* 412: object already staged, go to seal        */
    PS_PUT_REMINT,         /* 403: URL expired, re-mint with /urls          */
    PS_PUT_BAD_DIGEST,     /* 400 BadDigest: recompute once                 */
    PS_PUT_TERMINAL,       /* any other 4xx                                 */
    PS_PUT_BACKOFF,        /* network, 5xx, 429                             */
} ps_put_disp_t;

ps_put_disp_t ps_put_disposition(int http_status, const char *body);

/* Delay before retry `attempt` (0-based): Retry-After when given (clamped to
 * 1 s..1 h), otherwise full jitter over min(1 h, 30 s * 2^attempt). */
uint32_t ps_backoff_s(int attempt, int retry_after_s, uint32_t rnd);

/* Extract {"error":{"code":"..."}} from a response body. */
void ps_error_code(const char *body, char *out, size_t cap);

/* ── Upload ledger (per slot) ─────────────────────────────────────── */

typedef enum {
    PSL_NONE = 0,       /* tracked, nothing committed by the server yet     */
    PSL_SEALED,         /* durable receipt, processing not finished          */
    PSL_ACCEPTED,       /* accepted or duplicate                             */
    PSL_REJECTED,       /* receipt rejected: terminal for this revision     */
    PSL_CONFLICT,       /* 409 revision_conflict / stale_revision            */
    PSL_INVALID,        /* 400 / 413 / repeated BadDigest: terminal         */
} psl_state_t;

#define PSL_F_PPG_SENT      0x01   /* the committed revision carried raw PPG */
#define PSL_F_PPG_NOT_REQ   0x02   /* raw PPG exists but was not sent       */
#define PSL_F_STALE         0x04   /* sealed > 7 days: stop polling, warn   */
#define PSL_F_REOPEN        0x08   /* raw PPG became acceptable: resend once */

#define PSL_LOCAL_LEN   48
#define PSL_REASON_LEN  24
#define PSL_STALE_S     (7 * 86400)

typedef struct {
    char     unit_id[PS_ID_LEN + 1];
    char     local[PSL_LOCAL_LEN];      /* session/recording id (SD only)   */
    char     receipt[PS_ID_LEN + 1];
    char     reason[PSL_REASON_LEN];
    uint32_t night;                     /* YYYYMMDD                          */
    uint32_t ts;                        /* last change, epoch s              */
    int64_t  end_s;                     /* recording end                     */
    uint64_t fp;                        /* sizes + mtimes + paths            */
    uint8_t  content[8];                /* SHA-256 over the slot digests     */
    uint16_t revision;
    uint8_t  state;                     /* psl_state_t                       */
    uint8_t  flags;
    uint8_t  idem_gen;
} psl_entry_t;

typedef struct {
    psl_entry_t *e;
    int  n;
    int  cap;
    bool dirty;
} psl_t;

void         psl_init(psl_t *l);
void         psl_free(psl_t *l);
void         psl_clear(psl_t *l);
psl_entry_t *psl_find(psl_t *l, const char *unit_id);
psl_entry_t *psl_find_local(psl_t *l, const char *local);
/* Find or append (zeroed except unit_id).  NULL on allocation failure. */
psl_entry_t *psl_get(psl_t *l, const char *unit_id);
/* Drop entries whose night is before `min_night`, except sealed ones still
 * being polled.  Returns the number removed. */
int          psl_prune(psl_t *l, uint32_t min_night);
bool         psl_write(const psl_t *l, FILE *f);
bool         psl_read(psl_t *l, FILE *f);

typedef struct {
    int sealed, stale, accepted, rejected, conflict, invalid, ppg_not_requested;
} psl_counts_t;
void psl_count(const psl_t *l, psl_counts_t *c);

/* What to do with one local recording, given its ledger entry (may be NULL).
 * Step 1 uses only the cheap fingerprint; PSP_HASH means "compute the
 * content digest and call step 2". */
typedef enum { PSP_SKIP = 0, PSP_POLL, PSP_HASH, PSP_UPLOAD } ps_plan_t;

ps_plan_t ps_plan_cheap(const psl_entry_t *e, uint64_t fp);
/* Step 2: decides from the content digest and sets the revision to send.
 * Updates e->fp when only the fingerprint moved. */
ps_plan_t ps_plan_content(psl_entry_t *e, uint64_t fp, const uint8_t content[8],
                          int *revision);

#ifdef __cplusplus
}
#endif
