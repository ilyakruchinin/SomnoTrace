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

#include "legacy_ppg_schedule.h"

#include <stdio.h>
#include <string.h>

#define NEED_US 100000           /* time that a raw request needs before the next vitals */

static const int32_t SLOT_US[LEGACY_SCHED_SLOTS] = { 60000, 300000, 540000, 780000 };

static int64_t slot_time(const legacy_sched_t *s, int64_t no)
{
    return s->epoch_us + (no / LEGACY_SCHED_SLOTS) * LEGACY_SCHED_PERIOD_US +
           SLOT_US[no % LEGACY_SCHED_SLOTS];
}

static int64_t vitals_time(const legacy_sched_t *s)
{
    return s->epoch_us + s->vitals_no * LEGACY_SCHED_PERIOD_US;
}

void legacy_sched_reset(legacy_sched_t *s, int64_t now_us, bool raw_on)
{
    memset(s, 0, sizeof(*s));
    s->epoch_us = now_us;
    s->raw_on = raw_on;
}

/* Slots that have passed are one request, not several. */
static void join_slots(legacy_sched_t *s, int64_t now_us)
{
    while (slot_time(s, s->slot_no + 1) <= now_us) {
        /* far behind: whole seconds at once */
        int64_t behind = (now_us - slot_time(s, s->slot_no + 1)) / LEGACY_SCHED_PERIOD_US;
        int64_t by = behind > 0 ? behind * LEGACY_SCHED_SLOTS : 1;
        s->slot_no += by;
        if (s->raw_on) s->slots_missed += (uint32_t)by;
    }
}

legacy_action_t legacy_sched_next(legacy_sched_t *s, int64_t now_us)
{
    legacy_action_t a = { LEGACY_DO_WAIT, 0 };

    join_slots(s, now_us);

    /* On a slow link the next vitals can be due before raw was asked at all. */
    bool due = s->raw_on && now_us >= slot_time(s, s->slot_no);
    bool owed = due && s->owes_raw;
    if (now_us >= vitals_time(s) && !owed) {
        int64_t late = (now_us - vitals_time(s)) / LEGACY_SCHED_PERIOD_US;
        s->vitals_no += late;
        s->vitals_missed += (uint32_t)late;
        a.what = LEGACY_DO_VITALS;
        return a;
    }
    if (due) {
        if (owed || vitals_time(s) - now_us >= NEED_US) {
            a.what = LEGACY_DO_RAW;
            return a;
        }
        s->slot_no++;
        s->slots_missed++;
    }
    a.until_us = vitals_time(s);
    if (s->raw_on && slot_time(s, s->slot_no) < a.until_us) a.until_us = slot_time(s, s->slot_no);
    return a;
}

void legacy_sched_complete(legacy_sched_t *s, const legacy_result_t *r)
{
    if (r->what == LEGACY_DO_VITALS) {
        s->vitals_no++;
        s->owes_raw = r->ok;
    } else {
        s->slot_no++;
        s->owes_raw = false;
    }
}

/* ── For the log ─────────────────────────────────────────────────────── */

void legacy_use_start(legacy_use_t *u, int64_t now_us)
{
    int64_t raw = u->last_raw_us, vitals = u->last_vitals_us;
    uint32_t full = u->full_now;
    memset(u, 0, sizeof(*u));
    u->from_us = now_us;
    u->last_raw_us = raw;
    u->last_vitals_us = vitals;
    u->full_now = u->longest_full = full;
}

static void keep_longest(uint32_t *longest, uint32_t value)
{
    if (value > *longest) *longest = value;
}

static void since_last(int64_t *last, int64_t start, uint32_t *longest_ms)
{
    if (*last > 0) keep_longest(longest_ms, (uint32_t)((start - *last) / 1000));
    *last = start;
}

void legacy_use_add(legacy_use_t *u, const legacy_result_t *r)
{
    uint32_t bin = (uint32_t)((r->end_us - r->start_us) / LEGACY_USE_BIN_US);
    if (bin >= LEGACY_USE_BINS) bin = LEGACY_USE_BINS - 1u;

    if (r->what == LEGACY_DO_VITALS) {
        since_last(&u->last_vitals_us, r->start_us, &u->vitals_gap_ms);
        if (!r->ok) { u->vitals_failed++; return; }
        u->vitals++;
        u->vitals_bins[bin]++;
        return;
    }
    since_last(&u->last_raw_us, r->start_us, &u->raw_gap_ms);
    if (!r->ok) { u->raw_failed++; u->full_now = 0; return; }
    u->raw_bins[bin]++;
    u->parts += r->parts;
    u->samples += r->samples;
    uint32_t first = (uint32_t)((r->first_us - r->start_us) / 1000);
    u->first_ms += first;
    keep_longest(&u->first_max_ms, first);
    if (r->samples >= LEGACY_SCHED_FULL) {
        u->full++;
        keep_longest(&u->longest_full, ++u->full_now);
    } else {
        u->full_now = 0;
        if (r->samples > 0) u->part++; else u->empty++;
    }
}

void legacy_use_move(legacy_use_t *sum, legacy_use_t *u, int64_t now_us)
{
    u->elapsed_us = now_us - u->from_us;
    sum->elapsed_us += u->elapsed_us;
    sum->full += u->full;
    sum->part += u->part;
    sum->empty += u->empty;
    sum->raw_failed += u->raw_failed;
    sum->vitals += u->vitals;
    sum->vitals_failed += u->vitals_failed;
    sum->samples += u->samples;
    sum->parts += u->parts;
    sum->first_ms += u->first_ms;
    keep_longest(&sum->longest_full, u->longest_full);
    keep_longest(&sum->raw_gap_ms, u->raw_gap_ms);
    keep_longest(&sum->vitals_gap_ms, u->vitals_gap_ms);
    keep_longest(&sum->first_max_ms, u->first_max_ms);
    for (int i = 0; i < LEGACY_USE_BINS; i++) {
        sum->raw_bins[i] += u->raw_bins[i];
        sum->vitals_bins[i] += u->vitals_bins[i];
    }
    legacy_use_start(u, now_us);
}

/* Upper edge of the bin that holds this share of the requests, in ms.
 * The last bin has no upper edge, so it shows its lower one. */
static unsigned bin_ms(const uint32_t *bins, unsigned percent)
{
    uint64_t n = 0, sum = 0;
    for (int i = 0; i < LEGACY_USE_BINS; i++) n += bins[i];
    if (n == 0) return 0;
    int at = 0;
    while ((sum += bins[at]) * 100u < n * percent) at++;
    return (unsigned)(at + (at < LEGACY_USE_BINS - 1)) * (LEGACY_USE_BIN_US / 1000);
}

void legacy_use_line(const legacy_use_t *u, char *out, size_t outsz)
{
    uint64_t ms = (uint64_t)u->elapsed_us / 1000u;
    uint64_t rate = ms > 0 ? (uint64_t)u->samples * 100000u / ms : 0;
    uint32_t replies = u->full + u->part + u->empty, n = replies ? replies : 1u;
    snprintf(out, outsz,
             "%lu s rate=%lu.%02lu full/part/empty=%lu/%lu/%lu streak=%lu raw ms=%u/%u/%u "
             "first ms=%lu/%lu parts=%lu gap=%lu vitals=%lu ms=%u/%u/%u gap=%lu failed=%lu/%lu",
             (unsigned long)(ms / 1000u),
             (unsigned long)(rate / 100u), (unsigned long)(rate % 100u),
             (unsigned long)u->full, (unsigned long)u->part, (unsigned long)u->empty,
             (unsigned long)u->longest_full,
             bin_ms(u->raw_bins, 50), bin_ms(u->raw_bins, 95), bin_ms(u->raw_bins, 99),
             (unsigned long)(u->first_ms / n), (unsigned long)u->first_max_ms,
             (unsigned long)(u->parts / n), (unsigned long)u->raw_gap_ms,
             (unsigned long)u->vitals,
             bin_ms(u->vitals_bins, 50), bin_ms(u->vitals_bins, 95), bin_ms(u->vitals_bins, 99),
             (unsigned long)u->vitals_gap_ms,
             (unsigned long)u->raw_failed, (unsigned long)u->vitals_failed);
}
