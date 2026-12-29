/*
 * SomnoTrace - Live CPAP batch storage and transport gap provenance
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

#include <string.h>
#include "snt_format.h"
#include "snt4_writer.h"

#define BRP_CAP              1500   /* 60 s @ 25 Hz, per channel */
#define SA2_CAP               180   /* 180 s @ 1 Hz              */
#define PLD_CAP               300   /* 600 s @ 0.5 Hz            */

/* ── Stream batch ─────────────────────────────────────────────────────
 * Immutable once handed to the storage worker.  Flow and pressure share
 * n_brp: they are appended in lockstep and must be written in lockstep. */

typedef struct {
    int16_t  brp_flow[BRP_CAP];
    int16_t  brp_press[BRP_CAP];
    uint32_t n_brp;
    int16_t  sa2_hr[SA2_CAP];
    int16_t  sa2_spo2[SA2_CAP];
    uint32_t n_sa2;
    int16_t  pld[PLD_CAP][12];
    uint32_t n_pld;
    /* A bitmap per cadence. Ordinary unavailable channels are unmarked. */
    uint8_t  brp_gap[(BRP_CAP + 7) / 8];
    uint8_t  sa2_gap[(SA2_CAP + 7) / 8];
    uint8_t  pld_gap[(PLD_CAP + 7) / 8];
    int64_t  elapsed_us;      /* monotonic span covered by this batch */
    int64_t  last_stream_us;
} stream_batch_t;

static inline void batch_reset(stream_batch_t *b)
{
    b->n_brp = 0;
    b->n_sa2 = 0;
    b->n_pld = 0;
    memset(b->brp_gap, 0, sizeof(b->brp_gap));
    memset(b->sa2_gap, 0, sizeof(b->sa2_gap));
    memset(b->pld_gap, 0, sizeof(b->pld_gap));
    b->elapsed_us = 0;
    b->last_stream_us = 0;
}

static inline bool batch_is_gap(const uint8_t *bits, uint32_t row)
{
    return (bits[row / 8] & (1u << (row % 8))) != 0;
}

static inline void batch_mark_gap(uint8_t *bits, uint32_t row)
{
    bits[row / 8] |= (uint8_t)(1u << (row % 8));
}

/* Include the returning packet, even at the earliest possible decimation
 * phase. A short gap can add 245 BRP samples in one callback. */
static inline bool batch_gap_fits(const stream_batch_t *b, uint32_t lost, uint32_t pairs)
{
    return b->n_brp + 5u * lost + pairs <= BRP_CAP &&
           b->n_sa2 + (lost + 5u) / 5u <= SA2_CAP &&
           b->n_pld + (lost + 10u) / 10u <= PLD_CAP;
}

/* Advance the very same decimators as the returning packet. Caller reserves
 * room for the complete run and that packet before changing any counts. */
static inline void batch_append_gap(stream_batch_t *b, int notifications,
                                    uint8_t *sa2_countdown, uint8_t *pld_countdown)
{
    for (int m = 0; m < notifications; m++) {
        for (int j = 0; j < 5; j++) {
            batch_mark_gap(b->brp_gap, b->n_brp);
            b->brp_flow[b->n_brp] = b->brp_press[b->n_brp] = SNT_MISSING;
            b->n_brp++;
        }
        if (--*sa2_countdown == 0) {
            *sa2_countdown = 5;
            batch_mark_gap(b->sa2_gap, b->n_sa2);
            b->sa2_hr[b->n_sa2] = b->sa2_spo2[b->n_sa2] = SNT_MISSING;
            b->n_sa2++;
        }
        if (--*pld_countdown == 0) {
            *pld_countdown = 10;
            batch_mark_gap(b->pld_gap, b->n_pld);
            for (int k = 0; k < 12; k++) b->pld[b->n_pld][k] = SNT_MISSING;
            b->n_pld++;
        }
    }
}

/* Boundaries encode the lost sample positions without an index or sidecar.
 * All input planes are i16. A normal batch still writes a single block. */
static inline int batch_write_runs(snt4_writer_t *w, uint16_t stream_id,
                                   int64_t start_us, uint32_t period_us, uint32_t rows,
                                   const uint8_t *gap, const snt4_channel_desc_t *channels,
                                   const void *const *planes, int n_ch)
{
    const void *run[12];
    if (n_ch < 1 || n_ch > 12) return -1;
    for (uint32_t i = 0; i < rows; ) {
        bool lost = batch_is_gap(gap, i);
        uint32_t end = i + 1;
        while (end < rows && batch_is_gap(gap, end) == lost) end++;
        for (int c = 0; c < n_ch; c++) run[c] = (const int16_t *)planes[c] + i;
        if (snt4_writer_write_block(w, stream_id, start_us + (int64_t)i * period_us,
                                    (uint64_t)(end - i) * period_us, end - i,
                                    lost ? SNT4_BLOCK_TRANSPORT_GAP : 0,
                                    SNT4_ENC_PLANAR_DELTA_VARINT, channels, run, n_ch) != 0)
            return -1;
        i = end;
    }
    return 0;
}
