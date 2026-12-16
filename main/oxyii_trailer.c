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

#include "oxyii_trailer.h"

#include <string.h>

static uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

void oxyii_stats_init(oxyii_stats_acc_t *acc, const uint8_t *hdr, size_t hdr_len)
{
    if (!acc) return;
    memset(acc, 0, sizeof(*acc));
    acc->min_spo2 = 0xffu;
    if (hdr) {
        for (size_t i = 0; i < hdr_len; i++) {
            acc->checksum += hdr[i];
        }
    }
}

void oxyii_stats_feed(oxyii_stats_acc_t *acc, uint8_t spo2, uint8_t hr, uint8_t flags)
{
    if (!acc) return;
    acc->checksum += (uint32_t)spo2 + (uint32_t)hr + (uint32_t)flags;
    acc->n_total++;

    if (hr >= 25u && hr <= 220u) {
        acc->sum_hr += hr;
        acc->n_hr++;
    }

    if (spo2 >= OXYII_STATS_SPO2_MIN && spo2 <= OXYII_STATS_SPO2_MAX) {
        acc->sum_spo2 += spo2;
        acc->n_spo2++;
        if (spo2 < acc->min_spo2) {
            acc->min_spo2 = spo2;
        }
        if (spo2 < 90u) {
            acc->sec_below_90++;
        }
        acc->hist[spo2 - OXYII_STATS_SPO2_MIN]++;

        /* Track entry/recovery hysteresis across all candidate thresholds T in [50..96]
         * in one pass so finish() can read exact counts once baseline B is known:
         * enter on spo2 <= T (idx >= spo2 - 50), recover on spo2 >= T + 2 (idx <= spo2 - 52). */
        const uint64_t all_mask = (1ULL << OXYII_STATS_THRESH_CNT) - 1ULL;
        if (spo2 >= 52u) {
            unsigned hi = (unsigned)(spo2 - 52u);
            if (hi >= OXYII_STATS_THRESH_CNT) {
                hi = OXYII_STATS_THRESH_CNT - 1u;
            }
            uint64_t rec_mask = (hi == OXYII_STATS_THRESH_CNT - 1u)
                              ? all_mask
                              : ((1ULL << (hi + 1u)) - 1ULL);
            uint64_t rec = acc->ev_active & rec_mask;
            acc->ev_active &= ~rec;
            while (rec != 0ULL) {
                unsigned idx = (unsigned)__builtin_ctzll(rec);
                if (acc->ev_count[idx] < 0xffffu) {
                    acc->ev_count[idx]++;
                }
                rec &= rec - 1ULL;
            }
        }
        if (spo2 <= 96u) {
            unsigned lo = (unsigned)(spo2 - OXYII_STATS_SPO2_MIN);
            uint64_t enter_mask = all_mask & ~((1ULL << lo) - 1ULL);
            acc->ev_active |= enter_mask;
        }
    } else {
        /* Unrecovered events aborted on invalid/off-finger samples are not counted. */
        acc->ev_active = 0ULL;
    }
}

void oxyii_stats_finish(oxyii_stats_acc_t *acc, oxyii_trailer_stats_t *out)
{
    if (!acc || !out) return;
    memset(out, 0, sizeof(*out));
    out->checksum = acc->checksum;
    if (acc->n_hr > 0u) {
        out->avg_hr = (uint8_t)(acc->sum_hr / acc->n_hr);
    }
    if (acc->n_spo2 > 0u) {
        uint8_t avg_spo2 = (uint8_t)((acc->sum_spo2 + acc->n_spo2 / 2u) / acc->n_spo2);
        out->avg_spo2 = avg_spo2;
        out->min_spo2 = acc->min_spo2;

        /* Session baseline is the mode among valid bins >= avg_spo2 (highest wins ties). */
        uint8_t base = avg_spo2;
        uint32_t best_cnt = 0u;
        for (uint8_t s = avg_spo2; s <= OXYII_STATS_SPO2_MAX; s++) {
            uint32_t c = acc->hist[s - OXYII_STATS_SPO2_MIN];
            if (c > 0u && c >= best_cnt) {
                best_cnt = c;
                base = s;
            }
        }

        uint16_t d3 = (base >= 54u) ? acc->ev_count[(base - 4u) - OXYII_STATS_SPO2_MIN] : 0u;
        uint16_t d4 = (base >= 55u) ? acc->ev_count[(base - 5u) - OXYII_STATS_SPO2_MIN] : 0u;
        uint16_t ep90 = acc->ev_count[89u - OXYII_STATS_SPO2_MIN];

        out->drops_3 = d3 > 255u ? 255u : (uint8_t)d3;
        out->drops_4 = d4 > 255u ? 255u : (uint8_t)d4;
        uint64_t pct90 = ((uint64_t)acc->sec_below_90 * 100ULL) / acc->n_total;
        out->pct_below_90 = pct90 > 100ULL ? 100u : (uint8_t)pct90;
        out->seconds_below_90 = acc->sec_below_90 > 65535u
                              ? 65535u : (uint16_t)acc->sec_below_90;
        out->episodes_below_90 = ep90 > 255u ? 255u : (uint8_t)ep90;

        if (acc->n_total < OXYII_TRAILER_O2_SCORE_MIN_SAMPLES) {
            out->o2_score_x10 = OXYII_TRAILER_O2_SCORE_NA;
        } else {
            uint64_t def_b3 = 0ULL;
            if (base > 53u) {
                uint8_t top = (uint8_t)(base - 4u);
                for (uint8_t s = OXYII_STATS_SPO2_MIN; s <= top; s++) {
                    uint64_t c = acc->hist[s - OXYII_STATS_SPO2_MIN];
                    if (c > 0ULL) {
                        def_b3 += (uint64_t)((base - 3u) - s) * c;
                    }
                }
            }
            uint64_t pen = (240ULL * def_b3 + acc->n_total - 1ULL) / acc->n_total;
            out->o2_score_x10 = (pen >= 100ULL) ? 0u : (uint8_t)(100ULL - pen);
        }
    }
}

void oxyii_trailer_build_with_stats(uint8_t trailer[OXYII_TRAILER_BYTES],
                                    uint32_t start_wall_s,
                                    uint32_t sample_count,
                                    uint8_t interval_s,
                                    const oxyii_trailer_stats_t *stats)
{
    if (!trailer) return;
    memset(trailer, 0, OXYII_TRAILER_BYTES);
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 0] = 0x48;
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 1] = 0x12;
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 2] = 0x5a;
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 3] = 0xda;
    wr_u32_le(trailer + OXYII_TRAILER_TIMESTAMP_OFFSET, start_wall_s);
    wr_u32_le(trailer + OXYII_TRAILER_COUNT_OFFSET, sample_count);
    trailer[OXYII_TRAILER_INTERVAL_OFFSET] = interval_s;
    trailer[OXYII_TRAILER_INTERVAL_OFFSET + 1] = 0x01;
    trailer[OXYII_TRAILER_INTERVAL_OFFSET + 2] = 0x03;
    if (stats) {
        wr_u32_le(trailer + OXYII_TRAILER_CHECKSUM_OFFSET, stats->checksum);
        trailer[OXYII_TRAILER_AVG_SPO2_OFFSET] = stats->avg_spo2;
        trailer[OXYII_TRAILER_MIN_SPO2_OFFSET] = stats->min_spo2;
        trailer[OXYII_TRAILER_DROPS_3_OFFSET] = stats->drops_3;
        trailer[OXYII_TRAILER_DROPS_4_OFFSET] = stats->drops_4;
        trailer[OXYII_TRAILER_PCT_BELOW_90_OFFSET] = stats->pct_below_90;
        wr_u16_le(trailer + OXYII_TRAILER_SEC_BELOW_90_OFFSET, stats->seconds_below_90);
        trailer[OXYII_TRAILER_EP_BELOW_90_OFFSET] = stats->episodes_below_90;
        trailer[OXYII_TRAILER_O2_SCORE_OFFSET] = stats->o2_score_x10;
        trailer[OXYII_TRAILER_AVG_HR_OFFSET] = stats->avg_hr;
    }
}

bool oxyii_trailer_parse(const uint8_t *trailer, size_t len, oxyii_trailer_t *out)
{
    if (!trailer || !out || len < OXYII_TRAILER_BYTES) return false;

    const uint8_t *m = trailer + OXYII_TRAILER_MAGIC_OFFSET;
    if (m[0] != 0x48 || m[1] != 0x12 || m[2] != 0x5a || m[3] != 0xda)
        return false;

    oxyii_trailer_t t;
    t.start_wall_s = rd_u32_le(trailer + OXYII_TRAILER_TIMESTAMP_OFFSET);
    t.sample_count = rd_u32_le(trailer + OXYII_TRAILER_COUNT_OFFSET);
    t.interval_s = trailer[OXYII_TRAILER_INTERVAL_OFFSET];
    t.checksum = rd_u32_le(trailer + OXYII_TRAILER_CHECKSUM_OFFSET);
    t.avg_spo2 = trailer[OXYII_TRAILER_AVG_SPO2_OFFSET];
    t.min_spo2 = trailer[OXYII_TRAILER_MIN_SPO2_OFFSET];
    t.drops_3 = trailer[OXYII_TRAILER_DROPS_3_OFFSET];
    t.drops_4 = trailer[OXYII_TRAILER_DROPS_4_OFFSET];
    t.pct_below_90 = trailer[OXYII_TRAILER_PCT_BELOW_90_OFFSET];
    t.seconds_below_90 = rd_u16_le(trailer + OXYII_TRAILER_SEC_BELOW_90_OFFSET);
    t.episodes_below_90 = trailer[OXYII_TRAILER_EP_BELOW_90_OFFSET];
    t.o2_score_x10 = trailer[OXYII_TRAILER_O2_SCORE_OFFSET];
    t.avg_hr = trailer[OXYII_TRAILER_AVG_HR_OFFSET];

    t.interval_valid = t.interval_s > 0 && t.interval_s <= OXYII_TRAILER_MAX_INTERVAL_S;
    t.period_us = t.interval_valid ? (uint32_t)t.interval_s * 1000000u : 1000000u;

    *out = t;
    return true;
}

size_t oxyii_mask_spo2_warmup_window(uint8_t *spo2, size_t n)
{
    if (!spo2 || n < 20u) return 0u;
    uint8_t start_val = spo2[0];
    if (start_val == 0u || start_val > 100u) return 0u;

    size_t max_ramp = n < 45u ? n : 45u;
    size_t b_lo = (n >= 51u) ? 45u : (n / 2u);
    size_t b_hi = (n >= 51u) ? (n < 105u ? n : 105u) : n;

    uint8_t hist[101];
    memset(hist, 0, sizeof(hist));
    uint8_t base_cnt = 0u;
    for (size_t k = b_lo; k < b_hi; k++) {
        uint8_t v = spo2[k];
        if (v >= 1u && v <= 100u) {
            hist[v]++;
            base_cnt++;
        }
    }
    if (base_cnt < 6u) return 0u;

    /* Exact median x 2 avoids integer rounding error when base_cnt is even. */
    uint8_t t1 = (uint8_t)((base_cnt - 1u) / 2u);
    uint8_t t2 = (uint8_t)(base_cnt / 2u);
    uint8_t seen = 0u;
    uint8_t m1 = 0u, m2 = 0u;
    for (uint8_t v = 1u; v <= 100u; v++) {
        seen = (uint8_t)(seen + hist[v]);
        if (m1 == 0u && seen > t1) m1 = v;
        if (m2 == 0u && seen > t2) { m2 = v; break; }
    }
    uint16_t base_x2 = (uint16_t)m1 + (uint16_t)m2;

    if ((uint16_t)start_val * 2u + 6u > base_x2) return 0u;

    size_t recover_idx = 0u;
    uint8_t min_ramp = start_val;
    for (size_t k = 1u; k < max_ramp; k++) {
        uint8_t vk = spo2[k];
        if (vk == 0u || vk > 100u) continue;
        if ((uint16_t)vk * 2u + 4u >= base_x2) {
            recover_idx = k;
            break;
        }
        if (vk < min_ramp) min_ramp = vk;
    }
    if (recover_idx == 0u) return 0u;
    if ((uint16_t)start_val > (uint16_t)min_ramp + 3u) return 0u;

    for (size_t k = 0u; k < recover_idx; k++) {
        spo2[k] = 0xffu;
    }
    return recover_idx;
}