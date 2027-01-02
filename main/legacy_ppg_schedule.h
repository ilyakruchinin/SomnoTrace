/*
 * SomnoTrace - When to ask a Gen1 ring for vitals and for raw PPG
 * Copyright (C) 2027 Ilya Kruchinin <https://github.com/ilyakruchinin>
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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* When to ask the ring in live mode (spec/0017 §4.1): vitals at the start of
 * every second, raw PPG 60, 300, 540 and 780 ms after it.  The ring measures 36
 * to 42 samples from one raw request to the next and keeps about 256, and a
 * reply holds up to 50.
 *
 * No clock, no Bluetooth and no memory in here.  The driver tells the time
 * (monotonic, in microseconds), makes one request at a time and reports it. */

#define LEGACY_SCHED_PERIOD_US 1000000
#define LEGACY_SCHED_SLOTS     4         /* raw requests in that time */
#define LEGACY_SCHED_FULL      50        /* samples in a full reply */

typedef enum {
    LEGACY_DO_VITALS,
    LEGACY_DO_RAW,
    LEGACY_DO_WAIT,      /* until legacy_action_t.until_us, or until something changes */
} legacy_do_t;

typedef struct {
    legacy_do_t what;
    int64_t until_us;
} legacy_action_t;

typedef struct {
    legacy_do_t what;
    bool ok;                     /* a complete answer that fits the request */
    int64_t start_us, end_us;
    int64_t first_us;            /* first part of the answer, 0 = none */
    uint16_t samples;            /* raw only */
    uint16_t parts;              /* notifications */
} legacy_result_t;

typedef struct {
    bool raw_on;                 /* the driver sets it: not without a finger, not if refused */
    bool owes_raw;               /* vitals came, and raw has not been asked for since */
    int64_t epoch_us;
    int64_t vitals_no;           /* next vitals request, seconds from the epoch */
    int64_t slot_no;             /* next raw slot, counted from the epoch */
    uint32_t vitals_missed;      /* seconds without a request */
    uint32_t slots_missed;       /* joined with a later one, or too close to the vitals */
} legacy_sched_t;

void legacy_sched_reset(legacy_sched_t *s, int64_t now_us, bool raw_on);
legacy_action_t legacy_sched_next(legacy_sched_t *s, int64_t now_us);
void legacy_sched_complete(legacy_sched_t *s, const legacy_result_t *r);

/* ── How the requests went, for the log only ─────────────────────────── */

#define LEGACY_USE_BINS   24
#define LEGACY_USE_BIN_US 25000          /* the last bin has everything above */
#define LEGACY_USE_LINE   256

typedef struct {
    int64_t from_us, elapsed_us;
    int64_t last_raw_us, last_vitals_us;            /* start of the last one, 0 = none */
    uint32_t full, part, empty, raw_failed, vitals, vitals_failed;
    uint32_t samples, parts, longest_full, full_now;
    uint32_t raw_gap_ms, vitals_gap_ms;             /* longest, start to start */
    uint32_t first_ms, first_max_ms;                /* request to first part: sum, longest */
    uint32_t raw_bins[LEGACY_USE_BINS], vitals_bins[LEGACY_USE_BINS];
} legacy_use_t;

void legacy_use_start(legacy_use_t *u, int64_t now_us);
void legacy_use_add(legacy_use_t *u, const legacy_result_t *r);
/* Adds what `u` has since its start to `sum`, and starts it again. */
void legacy_use_move(legacy_use_t *sum, legacy_use_t *u, int64_t now_us);
void legacy_use_line(const legacy_use_t *u, char *out, size_t outsz);

#ifdef __cplusplus
}
#endif
