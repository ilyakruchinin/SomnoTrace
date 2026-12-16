/*
 * SomnoTrace - Wellue OxyII "Format A" trailer decoding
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

/* Byte layout of the 48-byte Format-A trailer, counted from its first byte. */
#define OXYII_TRAILER_BYTES               48
#define OXYII_TRAILER_CHECKSUM_OFFSET      0   /* u32 LE: byte sum of hdr10 + body   */
#define OXYII_TRAILER_MAGIC_OFFSET         4   /* 48 12 5A DA - finalisation mark    */
#define OXYII_TRAILER_TIMESTAMP_OFFSET     8   /* u32 LE: local wall-clock start (s) */
#define OXYII_TRAILER_COUNT_OFFSET        12   /* u32 LE: recording sample count     */
#define OXYII_TRAILER_INTERVAL_OFFSET     16   /* u8: seconds per sample             */
#define OXYII_TRAILER_AVG_SPO2_OFFSET     34   /* u8: rounded integer mean SpO2      */
#define OXYII_TRAILER_MIN_SPO2_OFFSET     35   /* u8: minimum valid SpO2             */
#define OXYII_TRAILER_DROPS_3_OFFSET      36   /* u8: count of >3% desat events      */
#define OXYII_TRAILER_DROPS_4_OFFSET      37   /* u8: count of >4% desat events      */
#define OXYII_TRAILER_PCT_BELOW_90_OFFSET 38   /* u8: integer percent with SpO2<90   */
#define OXYII_TRAILER_SEC_BELOW_90_OFFSET 39   /* u16 LE: valid seconds with SpO2<90 */
#define OXYII_TRAILER_EP_BELOW_90_OFFSET  41   /* u8: distinct SpO2<90 episodes      */
#define OXYII_TRAILER_O2_SCORE_OFFSET     42   /* u8: O2 Score x 10 (0..100, or 0xFF if <30 min) */
#define OXYII_TRAILER_AVG_HR_OFFSET       47   /* u8: integer mean HR (bpm)          */

#define OXYII_TRAILER_O2_SCORE_NA          0xffu
#define OXYII_TRAILER_O2_SCORE_MIN_SAMPLES 1800u
#define OXYII_STATS_SPO2_MIN               50u
#define OXYII_STATS_SPO2_MAX              100u
#define OXYII_STATS_SPO2_BINS              51u
#define OXYII_STATS_THRESH_CNT             47u

/* Cadences above this are rejected as implausible rather than trusted. The
 * interval is a one-byte field, so a corrupted trailer can present any value;
 * a minute between samples is already far outside anything the ring records. */
#define OXYII_TRAILER_MAX_INTERVAL_S   60

typedef struct {
    uint32_t start_wall_s;   /* local wall-clock epoch s, as stated by trailer   */
    uint32_t sample_count;   /* as STATED by the file, not derived from its size */
    uint8_t  interval_s;     /* seconds per sample, as stated                    */
    uint32_t period_us;      /* interval_s scaled, after validation              */
    bool     interval_valid; /* false => period_us fell back to 1 Hz             */
    uint32_t checksum;
    uint8_t  avg_spo2;
    uint8_t  min_spo2;
    uint8_t  drops_3;
    uint8_t  drops_4;
    uint8_t  pct_below_90;
    uint16_t seconds_below_90;
    uint8_t  episodes_below_90;
    uint8_t  o2_score_x10;
    uint8_t  avg_hr;
} oxyii_trailer_t;

typedef struct {
    uint32_t checksum;
    uint8_t  avg_spo2;
    uint8_t  min_spo2;
    uint8_t  drops_3;
    uint8_t  drops_4;
    uint8_t  pct_below_90;
    uint16_t seconds_below_90;
    uint8_t  episodes_below_90;
    uint8_t  o2_score_x10;
    uint8_t  avg_hr;
} oxyii_trailer_stats_t;

/* O(1)-RAM single-pass streaming accumulator for Format-A body checksum + session stats. */
typedef struct {
    uint32_t checksum;
    uint32_t n_total;
    uint64_t sum_spo2;
    uint32_t n_spo2;
    uint8_t  min_spo2;
    uint64_t sum_hr;
    uint32_t n_hr;
    uint32_t sec_below_90;
    uint32_t hist[OXYII_STATS_SPO2_BINS];
    uint64_t ev_active;
    uint16_t ev_count[OXYII_STATS_THRESH_CNT];
} oxyii_stats_acc_t;

void oxyii_stats_init(oxyii_stats_acc_t *acc, const uint8_t *hdr, size_t hdr_len);
void oxyii_stats_feed(oxyii_stats_acc_t *acc, uint8_t spo2, uint8_t hr, uint8_t flags);
void oxyii_stats_finish(oxyii_stats_acc_t *acc, oxyii_trailer_stats_t *out);

/* Build a 48-byte Format-A trailer with finalisation magic, local wall-clock
 * start timestamp (seconds), sample count, interval, optional summary stats
 * (`stats` may be NULL), and trailing type marker. */
void oxyii_trailer_build_with_stats(uint8_t trailer[OXYII_TRAILER_BYTES],
                                    uint32_t start_wall_s,
                                    uint32_t sample_count,
                                    uint8_t interval_s,
                                    const oxyii_trailer_stats_t *stats);

/* Parse a Format-A trailer from the LAST OXYII_TRAILER_BYTES bytes of a file.
 * Returns false when the finalisation magic is absent, which is the reliable
 * "this file is complete" predicate - a file of the right size can still be
 * missing its trailer.
 *
 * The interval is validated, never trusted blindly: an absent or implausible
 * value leaves period_us at 1 Hz and clears interval_valid, so a damaged
 * trailer degrades to the previous behaviour instead of fabricating a cadence. */
bool oxyii_trailer_parse(const uint8_t *trailer, size_t len, oxyii_trailer_t *out);

/* Non-destructively mask optical SpO2 warm-up ramps on finger-on or post-gap
 * onset (`spo2[0]` valid 1..100, `n <= 105`). Masked samples are overwritten
 * with `0xff`; returns the count of masked leading samples (0 if settled). */
size_t oxyii_mask_spo2_warmup_window(uint8_t *spo2, size_t n);

#ifdef __cplusplus
}
#endif