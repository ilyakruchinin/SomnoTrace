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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { OX_LINK_SEQ_PPG = 0, OX_LINK_SEQ_ALL = 1 };

/* Diagnostics only (spec/0017 §4.4).  Nothing here may change what is asked
 * of the ring, when it is asked, or what is written to the card.
 *
 * All members are uint32_t and only ever rise, so that one part of a recording
 * is the difference of two copies and no reader has to reset a counter that
 * the BLE callback is writing.  Every member has one writer: either the BLE
 * host task ("rx") or the driver's own task ("task"). */
typedef struct {
    /* Certain: these bytes, frames or samples did not reach the recording. */
    uint32_t no_mem;         /* rx: notifications without memory to copy them */
    uint32_t overflow;       /* rx: times the reassembly buffer was emptied */
    uint32_t bad_frames;     /* rx: times the decoder had to look for a new frame */
    uint32_t bad_decrypt;    /* rx: frames that could not be decrypted */
    uint32_t q_full;         /* rx: pushed frames dropped, no free slot */
    uint32_t q_full_ppg;     /* rx: PPG samples in those frames */
    uint32_t q_left;         /* task: pushed frames still waiting when the stream ended */
    uint32_t cut_ppg;        /* task: PPG samples that a frame announced but that were not taken */

    /* Signs: a loss is possible, a delay as well. */
    uint32_t ppg;            /* task: PPG samples written */
    uint32_t timed_ppg;      /* task: those with a packet before them, see span_ms */
    uint32_t span_ms;        /* task: time between packets, added up */
    uint32_t gap_1000;       /* task: PPG packets more than 1 s after the one before */
    uint32_t gap_2500;       /* task: of those, more than 2.5 s: a marked break in the file */
    uint32_t fifo_over;      /* task: drained later than the ring's memory lasts */
    /* Numbers of the pushed frames, [OX_LINK_SEQ_PPG] and [OX_LINK_SEQ_ALL]: */
    uint32_t seq_next[2];    /* rx: one above the frame before */
    uint32_t seq_same[2];    /* rx: the same number */
    uint32_t seq_jump[2];    /* rx: any other number */
    uint32_t seq_missed[2];  /* rx: numbers left out by those jumps */

    /* The link. */
    uint32_t req;            /* task: requests sent (without the login) */
    uint32_t req_timeout;    /* task: no answer in time */
    uint32_t req_fail;       /* task: refused, not sent, or the link was lost */
    uint32_t req_stray;      /* task: answers that came too late or to another request */
    uint32_t rearm;          /* task: pushed stream was silent and was asked for again */
    uint32_t fallback;       /* task: changes from the pushed stream to polling */
    uint32_t parts;          /* task: times the files were opened */
    uint32_t away_s;         /* task: seconds between those parts */
} ox_link_counts_t;

typedef struct {
    ox_link_counts_t now;    /* since start-up */
    ox_link_counts_t base;   /* copy of `now` at the start of this part */
    ox_link_counts_t rec;    /* finished parts of this recording */
    uint32_t longest_ms;     /* longest time between two PPG packets in this recording */
    int64_t last_ppg_us;     /* 0 = no PPG packet in this part yet */
    int64_t paused_us;       /* 0 = not paused */
    uint32_t span_rest_us;   /* under 1 ms, not yet in now.span_ms */
    bool open;               /* a part is running */
    volatile bool seq_known[2]; /* rx; the task clears it when a stream starts */
    uint8_t seq_last[2];     /* rx */
} ox_link_stats_t;

/* rx: the number of a pushed frame, among the PPG frames or among all of them.
 * Whether a ring numbers its frames, and how, is not documented.  Only if nearly
 * all frames of one kind end up in seq_next do its jumps prove a loss. */
static inline void ox_link_seq(ox_link_stats_t *s, int kind, uint8_t seq)
{
    if (s->seq_known[kind]) {
        uint8_t step = (uint8_t)(seq - s->seq_last[kind]);
        if (step == 1u) {
            s->now.seq_next[kind]++;
        } else if (step == 0u) {
            s->now.seq_same[kind]++;
        } else {
            s->now.seq_jump[kind]++;
            s->now.seq_missed[kind] += step - 1u;
        }
    }
    s->seq_last[kind] = seq;
    s->seq_known[kind] = true;
}

/* task: a pushed stream starts, so its numbers may start anywhere. */
static inline void ox_link_seq_restart(ox_link_stats_t *s)
{
    s->seq_known[OX_LINK_SEQ_PPG] = false;
    s->seq_known[OX_LINK_SEQ_ALL] = false;
}

/* The files of a recording were opened.  fresh: a new recording, not one that
 * goes on after a pause. */
void ox_link_open(ox_link_stats_t *s, bool fresh, int64_t now_us);

/* `samples` were written and arrived at `rx_us`.  fifo_samples: how many the
 * ring keeps for polling, 0 if it pushes them. */
void ox_link_ppg(ox_link_stats_t *s, int64_t rx_us, uint32_t samples,
                 uint32_t fifo_samples);

/* The files were closed.  False if none were open. */
bool ox_link_pause(ox_link_stats_t *s, int64_t now_us);

#define OX_LINK_LINES    4
#define OX_LINK_LINE_MAX 200   /* fits into one line of the log with its prefix */

/* One line of the summary of the recording so far, after ox_link_pause().
 * line: 0 = certain losses, 1 = signs, 2 = frame numbers, 3 = the link. */
void ox_link_line(const ox_link_stats_t *s, int line, char *out, size_t outsz);

/* Summary of everything since start-up, in one line. */
void ox_link_total(const ox_link_stats_t *s, char *out, size_t outsz);

#ifdef __cplusplus
}
#endif
