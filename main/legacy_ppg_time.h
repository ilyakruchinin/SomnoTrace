/*
 * SomnoTrace - When the raw PPG samples of a Gen1 ring were measured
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

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "legacy_ppg_schedule.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Samples of a Gen1 ring carry no time (spec/0017 §4.1).  The ring measures 150 a
 * second, keeps the last 256 and answers with the oldest 50 of them.  So only an
 * answer that is not full tells when its samples were measured: its last one is
 * the newest.  After a full answer up to 206 more were waiting, and its samples
 * are up to 1.4 s old.
 *
 * So full answers are held back until one comes that is not full, and all of
 * them are written together.  If samples can have been lost before them, they
 * are counted back from the last one, and the hole stays open and marked.
 *
 * No clock, no Bluetooth and no memory in here.  For every raw request:
 *
 *   if (!answered || legacy_time_lost(t, start_us, now_us)) {
 *       write what is held, with legacy_time_rest(); legacy_time_doubt(t);
 *   }
 *   if (answered and not empty) { hold it; if (legacy_time_add(...)) write; } */

#define LEGACY_TIME_RATE 150             /* samples a second */
#define LEGACY_TIME_FIFO 256             /* samples that the ring keeps */
#define LEGACY_TIME_HOLD 1500            /* written without waiting any longer */
#define LEGACY_TIME_CAP  (LEGACY_TIME_HOLD + LEGACY_SCHED_FULL)
#define LEGACY_TIME_QUICK_US 250000      /* a slower answer doesn't tell the time well */
#define LEGACY_TIME_HOLE_US  100000      /* a shorter hole is only a slower answer */

typedef struct {
    int64_t end_us;          /* wall clock: end of what was written, 0 = nothing yet */
    int64_t last_us;         /* wall clock: newest answer */
    int64_t first_us;        /* wall clock: oldest answer that is held, less its samples */
    int64_t last_start_us;   /* monotonic: request of the newest answer, 0 = none */
    int64_t ref_us;          /* monotonic: the ring's memory was emptied then... */
    uint32_t since;          /* ...and so many samples have come since */
    uint32_t held;           /* samples held back, they follow each other */
    bool ref_known;
    bool doubt;              /* samples can be missing before the held ones */
} legacy_time_t;

/* Where a run of samples belongs. */
typedef struct {
    int64_t start_us;
    uint32_t duration_us;
    bool hole;               /* it does not follow the one before */
} legacy_span_t;

/* The files were opened. */
void legacy_time_reset(legacy_time_t *t);

/* Has the ring overwritten samples before it answered the request of start_us
 * (monotonic clock), or was the wall clock set?  now_us: wall clock at the answer. */
bool legacy_time_lost(const legacy_time_t *t, int64_t start_us, int64_t now_us);

/* Samples can be missing from here on.  Nothing may be held any more. */
void legacy_time_doubt(legacy_time_t *t);

/* An answer with `samples` came to the request of start_us, took_us later, at
 * now_us (wall clock).  True: write everything that is held, this one included. */
bool legacy_time_add(legacy_time_t *t, uint32_t samples, int64_t start_us, int64_t took_us,
                     int64_t now_us, legacy_span_t *span);

/* What is held cannot wait: a loss comes after it, or the files are closed.
 * False if nothing is held. */
bool legacy_time_rest(legacy_time_t *t, legacy_span_t *span);

#ifdef __cplusplus
}
#endif
