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

#include "legacy_ppg_time.h"

#include <string.h>

#define STEP_US 2500000                  /* an answer takes 2 s at most, so the clock was set */

static int64_t samples_us(uint32_t samples)
{
    return (int64_t)samples * 1000000 / LEGACY_TIME_RATE;
}

void legacy_time_reset(legacy_time_t *t)
{
    memset(t, 0, sizeof(*t));
    t->doubt = true;
}

/* Samples waiting in the ring at this time, if none was lost since ref_us. */
static int64_t waiting(const legacy_time_t *t, int64_t at_us)
{
    return (at_us - t->ref_us) * LEGACY_TIME_RATE / 1000000 - (int64_t)t->since;
}

bool legacy_time_lost(const legacy_time_t *t, int64_t start_us, int64_t now_us)
{
    if (t->last_start_us == 0) return false;
    int64_t step = (now_us - t->last_us) - (start_us - t->last_start_us);
    return step > STEP_US || step < -STEP_US ||
           start_us - t->last_start_us > samples_us(LEGACY_TIME_FIFO) ||
           (t->ref_known && waiting(t, start_us) > LEGACY_TIME_FIFO);
}

void legacy_time_doubt(legacy_time_t *t)
{
    t->doubt = true;
    t->ref_known = false;
}

/* Everything held ends at end_us.  Where does it start? */
static void place(legacy_time_t *t, int64_t end_us, legacy_span_t *span)
{
    int64_t start_us = end_us - samples_us(t->held);
    /* Later than they came?  Then more were lost between the held ones, which
     * only happens while the ring's memory is full. */
    if (start_us > t->first_us + LEGACY_TIME_HOLE_US)
        start_us = t->first_us - samples_us(LEGACY_TIME_FIFO - LEGACY_SCHED_FULL);
    bool apart = end_us <= t->end_us ||
                 (t->doubt && start_us > t->end_us + LEGACY_TIME_HOLE_US);
    span->start_us = apart ? start_us : t->end_us;
    span->duration_us = (uint32_t)(end_us - span->start_us);
    span->hole = apart;
    t->end_us = end_us;
    t->held = 0;
    t->doubt = false;
}

bool legacy_time_rest(legacy_time_t *t, legacy_span_t *span)
{
    if (t->held == 0) return false;
    int64_t end_us = t->last_us;
    if (!t->doubt) {
        /* They follow what was written, so their number tells the end.  But no
         * sample is older than the ring's memory lasts. */
        int64_t counted = t->end_us + samples_us(t->held);
        int64_t oldest = end_us - samples_us(LEGACY_TIME_FIFO);
        if (counted < end_us) end_us = counted > oldest ? counted : oldest;
    }
    place(t, end_us, span);
    return true;
}

bool legacy_time_add(legacy_time_t *t, uint32_t samples, int64_t start_us, int64_t took_us,
                     int64_t now_us, legacy_span_t *span)
{
    if (t->held == 0) t->first_us = now_us - samples_us(samples);
    t->held += samples;
    t->since += samples;
    t->last_us = now_us;
    t->last_start_us = start_us;
    if (samples < LEGACY_SCHED_FULL && took_us <= LEGACY_TIME_QUICK_US) {
        t->ref_us = start_us;
        t->since = 0;
        t->ref_known = true;
        if (t->held == 0) return false;
        place(t, now_us, span);
        return true;
    }
    return t->held >= LEGACY_TIME_HOLD && legacy_time_rest(t, span);
}
