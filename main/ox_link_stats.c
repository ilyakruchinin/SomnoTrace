/*
 * SomnoTrace - Counters for lost and late oximeter data (Gen1 & Gen2)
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

#include "ox_link_stats.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define COUNTS (sizeof(ox_link_counts_t) / sizeof(uint32_t))
_Static_assert(sizeof(ox_link_counts_t) % sizeof(uint32_t) == 0, "only uint32_t members");

/* Both known rings sample at 150 Hz (spec/0017 §4). */
#define RING_HZ 150u

void ox_link_open(ox_link_stats_t *s, bool fresh, int64_t now_us)
{
    if (fresh) {
        memset(&s->rec, 0, sizeof(s->rec));
        s->longest_ms = 0;
        s->paused_us = 0;
    }
    s->base = s->now;
    if (s->paused_us > 0 && now_us > s->paused_us)
        s->now.away_s += (uint32_t)((now_us - s->paused_us) / 1000000LL);
    s->now.parts++;
    s->paused_us = 0;
    s->last_ppg_us = 0;
    s->open = true;
}

void ox_link_ppg(ox_link_stats_t *s, int64_t rx_us, uint32_t samples,
                 uint32_t fifo_samples)
{
    s->now.ppg += samples;
    int64_t gap_us = rx_us - s->last_ppg_us;
    bool timed = s->last_ppg_us > 0 && gap_us >= 0;  /* < 0: the clock was set back */
    s->last_ppg_us = rx_us;
    if (!timed) return;

    uint32_t gap_ms = (uint32_t)(gap_us / 1000LL);
    s->now.timed_ppg += samples;
    /* What is left under 1 ms goes to the next packet, so the sum stays exact. */
    int64_t span_us = gap_us + s->span_rest_us;
    s->now.span_ms += (uint32_t)(span_us / 1000LL);
    s->span_rest_us = (uint32_t)(span_us % 1000LL);
    if (gap_us > 1000000LL) s->now.gap_1000++;
    if (gap_us > 2500000LL) s->now.gap_2500++;
    if (fifo_samples > 0 && (uint64_t)gap_us * RING_HZ > (uint64_t)fifo_samples * 1000000u)
        s->now.fifo_over++;
    if (gap_ms > s->longest_ms) s->longest_ms = gap_ms;
}

bool ox_link_pause(ox_link_stats_t *s, int64_t now_us)
{
    if (!s->open) return false;
    s->open = false;
    s->paused_us = now_us;
    uint32_t now[COUNTS], base[COUNTS], rec[COUNTS];
    memcpy(now, &s->now, sizeof(now));
    memcpy(base, &s->base, sizeof(base));
    memcpy(rec, &s->rec, sizeof(rec));
    for (size_t i = 0; i < COUNTS; i++) rec[i] += now[i] - base[i];
    memcpy(&s->rec, rec, sizeof(rec));
    return true;
}

static uint32_t rate_x100(const ox_link_counts_t *c)
{
    return c->span_ms ? (uint32_t)((uint64_t)c->timed_ppg * 100000u / c->span_ms) : 0u;
}

void ox_link_line(const ox_link_stats_t *s, int line, char *out, size_t outsz)
{
    const ox_link_counts_t *c = &s->rec;
    uint32_t hz = rate_x100(c);
    switch (line) {
    case 0:
        snprintf(out, outsz,
                 "link lost: no_mem=%" PRIu32 " overflow=%" PRIu32 " bad_frames=%" PRIu32
                 " decrypt=%" PRIu32 " queue_full=%" PRIu32 " (ppg=%" PRIu32 ") left=%" PRIu32
                 " cut_ppg=%" PRIu32,
                 c->no_mem, c->overflow, c->bad_frames, c->bad_decrypt,
                 c->q_full, c->q_full_ppg, c->q_left, c->cut_ppg);
        break;
    case 1:
        snprintf(out, outsz,
                 "link signs: ppg=%" PRIu32 " rate=%" PRIu32 ".%02" PRIu32 " Hz gaps>1s=%" PRIu32
                 " gaps>2.5s=%" PRIu32 " longest=%" PRIu32 " ms late_drain=%" PRIu32,
                 c->ppg, hz / 100u, hz % 100u, c->gap_1000, c->gap_2500,
                 s->longest_ms, c->fifo_over);
        break;
    case 2:
        snprintf(out, outsz,
                 "link frame numbers next/same/jump(missed): ppg %" PRIu32 "/%" PRIu32 "/%" PRIu32
                 "(%" PRIu32 ") all %" PRIu32 "/%" PRIu32 "/%" PRIu32 "(%" PRIu32 ")",
                 c->seq_next[0], c->seq_same[0], c->seq_jump[0], c->seq_missed[0],
                 c->seq_next[1], c->seq_same[1], c->seq_jump[1], c->seq_missed[1]);
        break;
    default:
        snprintf(out, outsz,
                 "link use: parts=%" PRIu32 " away=%" PRIu32 " s requests=%" PRIu32
                 " timeout=%" PRIu32 " failed=%" PRIu32 " stray=%" PRIu32 " asked_again=%" PRIu32
                 " to_polling=%" PRIu32,
                 c->parts, c->away_s, c->req, c->req_timeout, c->req_fail, c->req_stray,
                 c->rearm, c->fallback);
        break;
    }
}

void ox_link_total(const ox_link_stats_t *s, char *out, size_t outsz)
{
    const ox_link_counts_t *c = &s->now;
    uint64_t lost = (uint64_t)c->no_mem + c->overflow + c->bad_frames + c->bad_decrypt + c->q_full;
    snprintf(out, outsz,
             "link since start: parts=%" PRIu32 " ppg=%" PRIu32 " lost_events=%" PRIu64
             " gaps>1s=%" PRIu32 " gaps>2.5s=%" PRIu32 " timeout=%" PRIu32 " asked_again=%" PRIu32
             " to_polling=%" PRIu32,
             c->parts, c->ppg, lost, c->gap_1000, c->gap_2500, c->req_timeout,
             c->rearm, c->fallback);
}
