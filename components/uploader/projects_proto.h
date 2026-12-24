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

#pragma once

/* The request sequence of upload v2 (status, activate, init, PUT, re-mint,
 * seal, receipt) and the §9.9 dispositions, written against a small I/O
 * table so the host suite drives it with a fake server and the device with
 * esp_tls.  No ESP-IDF dependency; cJSON for the bodies. */

#include <stdbool.h>
#include <stdint.h>
#include "projects_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Waits longer than this are not slept inside a pass: the unit fails with
 * a transient outcome and the slot is held off for the delay instead. */
#define PS_INPASS_MAX_WAIT_S  120
#define PS_MAX_ATTEMPTS       3
#define PS_IO_CHANGED         (-2)

typedef struct {
    void *ctx;
    /* JSON request to https://upload.<base><path>.  `json` may be NULL (GET).
     * Returns the HTTP status or -1 on a transport error.  *resp receives a
     * malloc'd body (or NULL); *retry_after the Retry-After seconds or -1. */
    int (*api)(void *ctx, const char *method, const char *path, const char *json,
               char **resp, int *retry_after);
    /* Presigned PUT of a local file.  `headers` is a CRLF-terminated block of
     * exactly the headers the server signed.  Returns the HTTP status, -1 on
     * a transport error, or PS_IO_CHANGED when the file no longer matches. */
    int (*put)(void *ctx, const char *url, const char *headers,
               const char *local_path, char **resp);
    void (*sleep_s)(void *ctx, uint32_t s);
    uint32_t (*rand32)(void *ctx);
} ps_io_t;

enum { PS_LIM_OVERVIEW = 0, PS_LIM_FLOW, PS_LIM_VITALS, PS_LIM_RAW_PPG, PS_LIM_SETTINGS, PS_LIM_N };

typedef struct {
    char    state[12];          /* active | pending | revoked | expired | failed */
    char    installation_id[PS_ID_LEN + 1];
    char    destination_id[PS_ID_LEN + 1];
    char    expires_at[24];
    bool    accept_cpap, accept_ox, accept_ppg;
    int64_t ppg_min_end;
    int64_t max_file[PS_LIM_N]; /* 0 = unknown                              */
    /* §11.7: per-account key for coded machine IDs (active credential only). */
    uint8_t hw_key[PS_HW_KEY_LEN];
    int     hw_key_v;           /* 0 = not given                            */
} ps_status_t;

bool ps_status_parse(const char *json, ps_status_t *out);

/* GET /v2/device/status.  Returns the HTTP status; `code` the error code. */
int ps_get_status(const ps_io_t *io, ps_status_t *st, char *code, size_t code_cap);

/* POST /v2/device/activate.  `replaces` may be NULL. */
int ps_activate(const ps_io_t *io, const char *code_typed, const char *replaces,
                const char *fw, char slot_hint, ps_status_t *st,
                char *code, size_t code_cap);

typedef struct {
    const char *slot;           /* overview | flow | settings | vitals | raw_ppg */
    const char *path;
    uint64_t    size;
    char        sha_b64[PS_SHA_B64_LEN + 1];
} ps_file_t;

typedef struct {
    const char *kind;           /* cpap | ox                                 */
    char        unit_id[PS_ID_LEN + 1];
    int         revision;
    char        night[11];      /* YYYY-MM-DD                                */
    int64_t     start_s, end_s;
    const char *time_source;    /* ntp | edf | corrected | rtc               */
    char session[96];           /* canonical CPAP session provenance */
    const char *family;         /* catalog family or NULL (§9.4)             */
    char        hw[PS_ID_LEN + 1]; /* coded machine ID or "" (§11.7)        */
    int         hw_v;
    char        idem[PS_ID_LEN + 1];
    int         n_files;
    ps_file_t   files[3];
    uint8_t     content[8];     /* filled by ps_unit_hash                    */
    bool        hashed;
} ps_unit_t;

/* Copy only the writer's canonical observations, never arbitrary manifest JSON. */
bool ps_session_set(ps_unit_t *u, const char *start, const char *stop, bool recovered);

/* Hash every file and derive the 8-byte content digest the ledger keeps. */
bool ps_unit_hash(ps_unit_t *u);
/* Drop the raw_ppg slot (after 403 ppg_not_permitted) and re-derive content. */
void ps_unit_drop_ppg(ps_unit_t *u);

typedef enum {
    PSO_ACCEPTED = 0,   /* duplicate or receipt accepted/duplicate          */
    PSO_SEALED,         /* durable receipt, final state unknown yet         */
    PSO_REJECTED,       /* receipt rejected (reason)                        */
    PSO_INVALID,        /* 400 or unusable PUT: terminal for this unit      */
    PSO_CONFLICT,       /* 409 revision_conflict / stale_revision           */
    PSO_TOO_LARGE,      /* 413 or over the advertised limit                 */
    PSO_PPG_NOT_PERMITTED,
    PSO_RESTART,        /* batch or receipt gone: retry with a new key      */
    PSO_STOP,           /* 401: pair again                                  */
    PSO_PAUSE,          /* 403: paused or consent missing                   */
    PSO_TRANSIENT,      /* back off (retry_after_s says how long)           */
    PSO_CHANGED,        /* the file changed while uploading                 */
} ps_outcome_t;

typedef struct {
    ps_outcome_t o;
    int          http;
    int          retry_after_s;
    char         receipt[PS_ID_LEN + 1];
    char         reason[PSL_REASON_LEN];
} ps_result_t;

const char *ps_outcome_name(ps_outcome_t o);

/* init → PUTs (re-mint on 403, recompute on BadDigest, 412 = staged) → seal. */
void ps_upload(const ps_io_t *io, ps_unit_t *u, const ps_status_t *limits, ps_result_t *r);

/* GET /v2/receipts/{id}. */
void ps_receipt(const ps_io_t *io, const char *receipt_id, ps_result_t *r);

#ifdef __cplusplus
}
#endif
