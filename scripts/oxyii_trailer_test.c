/*
 * SomnoTrace - Host unit tests for the Wellue OxyII Format-A trailer decoder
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

#include <stdio.h>
#include <string.h>

#include "oxyii_trailer.h"

/* Deliberately NOT assert(): a suite built with -DNDEBUG would elide every
 * assertion and still exit 0, which is a green run that checked nothing. */
static int g_failures;
#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));          \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

/* A trailer carrying the finalisation magic, a stated sample count and a
 * stated seconds-per-sample interval. Everything else is left zero. */
static void make_trailer(uint8_t t[OXYII_TRAILER_BYTES], uint32_t count,
                         uint8_t interval)
{
    memset(t, 0, OXYII_TRAILER_BYTES);
    t[OXYII_TRAILER_MAGIC_OFFSET + 0] = 0x48;
    t[OXYII_TRAILER_MAGIC_OFFSET + 1] = 0x12;
    t[OXYII_TRAILER_MAGIC_OFFSET + 2] = 0x5a;
    t[OXYII_TRAILER_MAGIC_OFFSET + 3] = 0xda;
    t[OXYII_TRAILER_COUNT_OFFSET + 0] = (uint8_t)(count & 0xffu);
    t[OXYII_TRAILER_COUNT_OFFSET + 1] = (uint8_t)((count >> 8) & 0xffu);
    t[OXYII_TRAILER_COUNT_OFFSET + 2] = (uint8_t)((count >> 16) & 0xffu);
    t[OXYII_TRAILER_COUNT_OFFSET + 3] = (uint8_t)((count >> 24) & 0xffu);
    t[OXYII_TRAILER_INTERVAL_OFFSET] = interval;
}

/* An unfinalised file is not merely incomplete - its trailer bytes are
 * whatever the flash last held. Refusing on the magic is the only safe test. */
static void test_rejects_without_magic(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    make_trailer(t, 3600, 1);
    for (int i = 0; i < 4; i++) {
        uint8_t saved = t[OXYII_TRAILER_MAGIC_OFFSET + i];
        t[OXYII_TRAILER_MAGIC_OFFSET + i] = (uint8_t)(saved ^ 0xffu);
        CHECK(!oxyii_trailer_parse(t, sizeof(t), &out),
              "a corrupted magic byte must not parse");
        t[OXYII_TRAILER_MAGIC_OFFSET + i] = saved;
    }
    CHECK(oxyii_trailer_parse(t, sizeof(t), &out),
          "restoring the magic must parse again");
}

static void test_rejects_short_buffer(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    make_trailer(t, 3600, 1);
    CHECK(!oxyii_trailer_parse(t, OXYII_TRAILER_BYTES - 1, &out),
          "one byte short of a trailer must not parse");
    CHECK(!oxyii_trailer_parse(NULL, sizeof(t), &out), "NULL trailer must not parse");
    CHECK(!oxyii_trailer_parse(t, sizeof(t), NULL), "NULL out must not parse");
    CHECK(oxyii_trailer_parse(t, OXYII_TRAILER_BYTES, &out),
          "exactly a trailer's worth of bytes must parse");
}

/* THE REGRESSION THAT MOTIVATES THE u32 READ. A session longer than 65 535
 * samples truncates silently under a 16-bit read: 70 000 would come back as
 * 4 464, and nothing downstream could tell. */
static void test_sample_count_is_32_bit(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    const uint32_t big = 70000u;
    make_trailer(t, big, 1);
    CHECK(oxyii_trailer_parse(t, sizeof(t), &out), "wide count must parse");
    CHECK(out.sample_count == big, "count above 65535 must not truncate");
    CHECK(out.sample_count != (big & 0xffffu), "a 16-bit read would have wrapped");

    make_trailer(t, 0x01020304u, 1);
    CHECK(oxyii_trailer_parse(t, sizeof(t), &out), "count must parse");
    CHECK(out.sample_count == 0x01020304u, "count must be little-endian across 4 bytes");
}

/* The cadence is a device setting, not a constant. Every plausible value must
 * scale exactly, because the period lands in both the binary header and the
 * manifest and a wrong one skews every timestamp in the recording. */
static void test_interval_scales_exactly(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    for (unsigned iv = 1; iv <= OXYII_TRAILER_MAX_INTERVAL_S; iv++) {
        make_trailer(t, 1800, (uint8_t)iv);
        CHECK(oxyii_trailer_parse(t, sizeof(t), &out), "valid interval must parse");
        CHECK(out.interval_valid, "an in-range interval must be accepted");
        CHECK(out.period_us == iv * 1000000u, "period must be interval x 1e6");
        CHECK(out.interval_s == iv, "interval must round-trip");
    }
}

/* Degrade, never fabricate: an absent or absurd interval falls back to the
 * 1 Hz that every observed firmware writes, and SAYS it did so. */
static void test_implausible_interval_degrades_to_1hz(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    const uint8_t bad[] = { 0, OXYII_TRAILER_MAX_INTERVAL_S + 1, 200, 255 };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        make_trailer(t, 1800, bad[i]);
        CHECK(oxyii_trailer_parse(t, sizeof(t), &out),
              "an implausible interval must still parse the rest");
        CHECK(!out.interval_valid, "an implausible interval must be flagged");
        CHECK(out.period_us == 1000000u, "fallback must be exactly 1 Hz");
    }
    make_trailer(t, 1800, OXYII_TRAILER_MAX_INTERVAL_S);
    CHECK(oxyii_trailer_parse(t, sizeof(t), &out), "boundary must parse");
    CHECK(out.interval_valid, "the maximum interval itself must be accepted");
}

/* Today every device writes 1 s. That is exactly why the constant was easy to
 * hardcode, so pin it: the common case must not regress while the rest is
 * generalised. */
static void test_one_hz_is_unchanged(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    make_trailer(t, 28800, 1);
    CHECK(oxyii_trailer_parse(t, sizeof(t), &out), "1 Hz must parse");
    CHECK(out.period_us == 1000000u, "1 Hz must stay 1 Hz");
    CHECK(out.sample_count == 28800u, "an eight-hour night must round-trip");
    CHECK(out.interval_valid, "1 s is a valid interval");
}

static void test_builder_roundtrip_and_wall_timestamp(void)
{
    uint8_t t[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;
    const uint32_t ts = 1795827295u; /* 2026-11-28 00:54:55 */
    const uint32_t cnt = 26738u;
    oxyii_trailer_build_with_stats(t, ts, cnt, 1u, NULL);

    CHECK(oxyii_trailer_parse(t, sizeof(t), &out), "built trailer must parse");
    CHECK(out.start_wall_s == ts, "start_wall_s must round-trip");
    CHECK(out.sample_count == cnt, "sample_count must round-trip");
    CHECK(out.interval_s == 1u && out.interval_valid, "interval_s must round-trip");
    CHECK(t[OXYII_TRAILER_INTERVAL_OFFSET + 1] == 0x01 &&
          t[OXYII_TRAILER_INTERVAL_OFFSET + 2] == 0x03,
          "built trailer sets OxyII type bytes");
}

static void test_stats_builder_and_checksum(void)
{
    static const uint8_t hdr10[10] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    oxyii_stats_acc_t acc;
    oxyii_stats_init(&acc, hdr10, sizeof(hdr10));

    uint32_t expected_sum = 8u; /* sum(hdr10) */
    uint32_t n = 3600u;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t spo2 = 97u;
        uint8_t hr = 64u;
        uint8_t mot = 0u;
        if (i >= 100u && i < 110u) {
            /* 10s of >3% drop to 93% (does not reach >4% at 92%) */
            spo2 = 93u;
        } else if (i >= 300u && i < 314u) {
            /* 14s dip including 6s < 90% down to 88% (both >3% and >4%) */
            spo2 = (i >= 304u && i < 310u) ? 88u : 91u;
        } else if (i >= 500u && i < 510u) {
            /* Exact 3% dip (94%) must not trigger drops_3 (>3%) */
            spo2 = 94u;
        } else if (i >= 600u && i < 605u) {
            /* No-finger samples: excluded from stats, included in byte sum */
            spo2 = 0xffu;
            hr = 0xffu;
        }
        oxyii_stats_feed(&acc, spo2, hr, mot);
        expected_sum += (uint32_t)spo2 + (uint32_t)hr + (uint32_t)mot;
    }

    oxyii_trailer_stats_t stats;
    oxyii_stats_finish(&acc, &stats);

    uint8_t raw[OXYII_TRAILER_BYTES];
    oxyii_trailer_build_with_stats(raw, 1795827295u, n, 1u, &stats);

    oxyii_trailer_t out;
    CHECK(oxyii_trailer_parse(raw, sizeof(raw), &out), "stats trailer must parse");
    CHECK(out.checksum == expected_sum, "checksum must equal sum of hdr10 + all body bytes");
    CHECK(out.avg_spo2 == 97u, "avg_spo2 must be rounded valid mean (97)");
    CHECK(out.min_spo2 == 88u, "min_spo2 must exclude 0xff and match 88");
    CHECK(out.drops_3 == 2u, "drops_3 must detect only >3% drops (93% and 91/88%)");
    CHECK(out.drops_4 == 1u && out.drops_4 <= out.drops_3,
          "drops_4 must detect only >4% drop");
    CHECK(out.pct_below_90 == 0u, "6/3600s < 90% rounds down to 0%");
    CHECK(out.seconds_below_90 == 6u, "seconds_below_90 must equal 6s");
    CHECK(out.episodes_below_90 == 1u, "episodes_below_90 must equal 1");
    CHECK(out.o2_score_x10 == 95u,
          "o2_score_x10 must equal 95 (100 - ceil(240*70/3600))");
    CHECK(out.avg_hr == 64u, "avg_hr must equal valid mean 64");
}

static void test_stats_hysteresis_and_abort(void)
{
    static const uint8_t hdr10[10] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    oxyii_stats_acc_t acc;
    oxyii_stats_init(&acc, hdr10, sizeof(hdr10));

    /* Synthetic night with baseline 97%:
     * - Bouncing 92 -> 94 -> 92 -> 96 stays <= 95 (never recovers >3% threshold),
     *   while 94 recovers >4% threshold (T=92 + 2 = 94) twice => 1x drops_3, 2x drops_4.
     * - 89 -> 90 -> 89 -> 91 counts as 1 episode < 90 (recovers at >= 91).
     * - Unrecovered drop terminated by 0xff and another at EOF are aborted, not counted. */
    for (uint32_t i = 0; i < 200u; i++) oxyii_stats_feed(&acc, 97u, 60u, 0u);
    const uint8_t bounce[] = { 92u, 94u, 92u, 96u };
    for (size_t i = 0; i < sizeof(bounce); i++) oxyii_stats_feed(&acc, bounce[i], 60u, 0u);
    for (uint32_t i = 0; i < 50u; i++) oxyii_stats_feed(&acc, 97u, 60u, 0u);
    const uint8_t ep90_seq[] = { 89u, 90u, 89u, 91u, 95u };
    for (size_t i = 0; i < sizeof(ep90_seq); i++) oxyii_stats_feed(&acc, ep90_seq[i], 60u, 0u);
    for (uint32_t i = 0; i < 50u; i++) oxyii_stats_feed(&acc, 97u, 60u, 0u);
    oxyii_stats_feed(&acc, 92u, 60u, 0u);
    oxyii_stats_feed(&acc, 0xffu, 0xffu, 0u);
    for (uint32_t i = 0; i < 50u; i++) oxyii_stats_feed(&acc, 97u, 60u, 0u);
    oxyii_stats_feed(&acc, 91u, 60u, 0u); /* unrecovered at EOF */

    oxyii_trailer_stats_t stats;
    oxyii_stats_finish(&acc, &stats);
    CHECK(stats.drops_3 == 2u, "hysteresis + abort must yield 1 bounce + 1 ep90 drops_3");
    CHECK(stats.drops_4 == 3u, "bouncing 92<->94 must count 2x drops_4 plus 1x from 89");
    CHECK(stats.episodes_below_90 == 1u, "89->90->89->91 must count as 1 episode <90");
    CHECK(stats.seconds_below_90 == 2u, "only 2 samples were < 90%");
}

static void test_stats_baseline_mode_above_avg(void)
{
    static const uint8_t hdr10[10] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    oxyii_stats_acc_t acc;
    oxyii_stats_init(&acc, hdr10, sizeof(hdr10));

    /* Construct bimodal synthetic session:
     * 100 samples at 92% and 120 samples at 96%/97% split (60 at 96%, 60 at 97%).
     * Global mode is 92%, rounded avg_spo2 is 94%. Restricted to s >= 94%, mode tie
     * at 96/97 picks highest (97%), so an isolated drop to 93%->96% counts as >3%. */
    for (uint32_t i = 0; i < 100u; i++) oxyii_stats_feed(&acc, 92u, 65u, 0u);
    for (uint32_t i = 0; i < 60u; i++) oxyii_stats_feed(&acc, 96u, 65u, 0u);
    for (uint32_t i = 0; i < 60u; i++) oxyii_stats_feed(&acc, 97u, 65u, 0u);
    oxyii_stats_feed(&acc, 93u, 65u, 0u);
    oxyii_stats_feed(&acc, 97u, 65u, 0u);

    oxyii_trailer_stats_t stats;
    oxyii_stats_finish(&acc, &stats);
    CHECK(stats.avg_spo2 == 94u, "rounded mean must be 94");
    /* First transition 92->96 counts once for threshold 93 (= 97-4), then 93->97 counts again. */
    CHECK(stats.drops_3 == 2u, "baseline must select 97 (highest mode >= avg_spo2)");
}

static void test_stats_short_recording_o2_score_na_and_pct90(void)
{
    static const uint8_t hdr10[10] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    oxyii_stats_acc_t acc;
    oxyii_stats_init(&acc, hdr10, sizeof(hdr10));

    for (uint32_t i = 0; i < 600u; i++) {
        uint8_t spo2 = (i >= 100u && i < 160u) ? 89u : 96u;
        oxyii_stats_feed(&acc, spo2, 70u, 0u);
    }

    oxyii_trailer_stats_t stats;
    oxyii_stats_finish(&acc, &stats);

    uint8_t raw[OXYII_TRAILER_BYTES];
    oxyii_trailer_build_with_stats(raw, 1795827295u, 600u, 1u, &stats);
    oxyii_trailer_t out;
    CHECK(oxyii_trailer_parse(raw, sizeof(raw), &out), "short recording trailer parses");
    CHECK(out.o2_score_x10 == OXYII_TRAILER_O2_SCORE_NA,
          "recording < 1800 samples must yield O2_SCORE_NA (0xff)");
    CHECK(out.pct_below_90 == 10u, "60/600s < 90% must store pct_below_90 == 10");
}

static void test_stats_clean_night_and_all_invalid(void)
{
    static const uint8_t hdr10[10] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    oxyii_stats_acc_t acc;
    oxyii_trailer_stats_t stats;
    uint8_t raw[OXYII_TRAILER_BYTES];
    oxyii_trailer_t out;

    /* 1-hour clean night */
    oxyii_stats_init(&acc, hdr10, sizeof(hdr10));
    for (uint32_t i = 0; i < 3600u; i++) {
        oxyii_stats_feed(&acc, 98u, 60u, 0u);
    }
    oxyii_stats_finish(&acc, &stats);
    oxyii_trailer_build_with_stats(raw, 1795827295u, 3600u, 1u, &stats);
    CHECK(oxyii_trailer_parse(raw, sizeof(raw), &out), "clean night parses");
    CHECK(out.avg_spo2 == 98u && out.min_spo2 == 98u, "clean night SpO2=98");
    CHECK(out.drops_3 == 0u && out.drops_4 == 0u, "clean night has 0 drops");
    CHECK(out.seconds_below_90 == 0u && out.episodes_below_90 == 0u, "no <90s");
    CHECK(out.o2_score_x10 == 100u, "clean night O2 score is 100 (10.0)");
    CHECK(out.avg_hr == 60u, "clean night HR=60");

    /* All-invalid session (all 0xff) */
    oxyii_stats_init(&acc, hdr10, sizeof(hdr10));
    for (uint32_t i = 0; i < 100u; i++) {
        oxyii_stats_feed(&acc, 0xffu, 0xffu, 0u);
    }
    oxyii_stats_finish(&acc, &stats);
    oxyii_trailer_build_with_stats(raw, 1795827295u, 100u, 1u, &stats);
    CHECK(oxyii_trailer_parse(raw, sizeof(raw), &out), "all-invalid parses");
    CHECK(out.avg_spo2 == 0u && out.min_spo2 == 0u && out.o2_score_x10 == 0u &&
          out.avg_hr == 0u && out.drops_3 == 0u && out.drops_4 == 0u,
          "all-invalid leaves summary stats zero");
    CHECK(out.checksum == 8u + 100u * (255u + 255u),
          "all-invalid checksum includes hdr10 and all body bytes");
}

/* Range edges of oxyii_stats_feed()/finish(). Each case pins one boundary that the
 * nights above never reach. The accumulator fields are public, so the cases read them. */
static void test_stats_range_edges(void)
{
    oxyii_stats_acc_t acc;
    oxyii_trailer_stats_t stats;

    /* HR 220 is the top valid value; 221 is not. */
    oxyii_stats_init(&acc, NULL, 0u);
    oxyii_stats_feed(&acc, 97u, 220u, 0u);
    oxyii_stats_feed(&acc, 97u, 221u, 0u);
    CHECK(acc.n_hr == 1u && acc.sum_hr == 220u, "HR 220 counts, HR 221 does not");

    /* SpO2 100 is valid; 101 is not. */
    oxyii_stats_init(&acc, NULL, 0u);
    oxyii_stats_feed(&acc, 100u, 60u, 0u);
    oxyii_stats_feed(&acc, 101u, 60u, 0u);
    CHECK(acc.n_spo2 == 1u && acc.hist[100u - OXYII_STATS_SPO2_MIN] == 1u,
          "SpO2 100 counts, SpO2 101 does not");

    /* 52 is the lowest value that recovers the lowest threshold (T = 50, recover at T + 2). */
    oxyii_stats_init(&acc, NULL, 0u);
    oxyii_stats_feed(&acc, 50u, 60u, 0u);
    oxyii_stats_feed(&acc, 52u, 60u, 0u);
    CHECK(acc.ev_count[0] == 1u, "a dip to 50 recovers at 52");

    /* 96 is the highest value that enters an event (T = 96, recover at 98). */
    oxyii_stats_init(&acc, NULL, 0u);
    oxyii_stats_feed(&acc, 96u, 60u, 0u);
    oxyii_stats_feed(&acc, 98u, 60u, 0u);
    CHECK(acc.ev_count[OXYII_STATS_THRESH_CNT - 1u] == 1u, "a dip to 96 enters and recovers at 98");

    /* 99 and 100 clamp the recovery index and recover every open threshold. */
    oxyii_stats_init(&acc, NULL, 0u);
    oxyii_stats_feed(&acc, 50u, 60u, 0u);
    oxyii_stats_feed(&acc, 99u, 60u, 0u);
    oxyii_stats_feed(&acc, 50u, 60u, 0u);
    oxyii_stats_feed(&acc, 100u, 60u, 0u);
    CHECK(acc.ev_active == 0ULL, "99 and 100 close every open event");
    CHECK(acc.ev_count[0] == 2u && acc.ev_count[OXYII_STATS_THRESH_CNT - 1u] == 2u,
          "99 and 100 count once per threshold");

    /* A per-threshold count saturates at 0xffff and does not wrap. */
    oxyii_stats_init(&acc, NULL, 0u);
    for (uint32_t i = 0; i < 0x10001u; i++) {
        oxyii_stats_feed(&acc, 50u, 60u, 0u);
        oxyii_stats_feed(&acc, 52u, 60u, 0u);
    }
    CHECK(acc.ev_count[0] == 0xffffu, "event count saturates at 0xffff");

    /* Baseline at the top bin: 60 s at 100 and 40 dips to 96 give a mean of 98.
     * The mode at or above the mean is 100, so the >3% threshold is 96 and each dip counts. */
    oxyii_stats_init(&acc, NULL, 0u);
    for (uint32_t i = 0; i < 40u; i++) {
        oxyii_stats_feed(&acc, 96u, 60u, 0u);
        oxyii_stats_feed(&acc, 100u, 60u, 0u);
    }
    for (uint32_t i = 0; i < 20u; i++) oxyii_stats_feed(&acc, 100u, 60u, 0u);
    oxyii_stats_finish(&acc, &stats);
    CHECK(stats.avg_spo2 == 98u, "mean of 40x96 and 60x100 rounds to 98");
    CHECK(stats.drops_3 == 40u, "baseline 100 counts each dip to 96 as a >3% drop");
    CHECK(stats.drops_4 == 0u, "a dip to 96 is not a >4% drop from 100");

    /* finish() with a NULL argument writes nothing. */
    memset(&stats, 0xa5, sizeof(stats));
    oxyii_stats_finish(NULL, &stats);
    CHECK(stats.avg_spo2 == 0xa5u && stats.checksum == 0xa5a5a5a5u,
          "finish(NULL, out) leaves out untouched");
    oxyii_stats_finish(&acc, NULL);
    CHECK(acc.n_spo2 == 100u, "finish(acc, NULL) returns without a write");
}

static void test_spo2_warmup_window_filter(void)
{
    uint8_t buf[105];

    /* 1. Classic finger-on ramp: 83 -> 95 over 14s then settled at 97 */
    memset(buf, 97u, sizeof(buf));
    uint8_t ramp[] = {83u, 85u, 85u, 86u, 87u, 87u, 88u, 89u, 90u, 92u, 93u, 94u, 95u};
    memcpy(buf, ramp, sizeof(ramp));
    size_t masked = oxyii_mask_spo2_warmup_window(buf, sizeof(buf));
    CHECK(masked == 12u, "ramp should mask samples up to recovery at idx 12 (95%)");
    for (size_t i = 0; i < 12u; i++) {
        CHECK(buf[i] == 0xffu, "masked warm-up sample must become 0xff");
    }
    CHECK(buf[12] == 95u, "recovery sample at 95% must remain intact");

    /* 2. Settled start at 98 -> 0 masked */
    memset(buf, 97u, sizeof(buf));
    buf[0] = 98u;
    buf[1] = 98u;
    CHECK(oxyii_mask_spo2_warmup_window(buf, sizeof(buf)) == 0u,
          "already settled start must never be masked");
    CHECK(buf[0] == 98u, "settled start byte stays untouched");

    /* 3. Chronic low baseline at 88% -> 0 masked */
    memset(buf, 88u, sizeof(buf));
    CHECK(oxyii_mask_spo2_warmup_window(buf, sizeof(buf)) == 0u,
          "chronic low baseline must never be masked");

    /* 4. Normal start (97%) dropping quickly to 90% -> not a warm-up ramp -> 0 masked */
    memset(buf, 97u, sizeof(buf));
    buf[0] = 94u; /* still >= 97-3 edge: 94 <= 97-3; drops lower to 88 -> start > min+3 */
    buf[1] = 89u;
    buf[2] = 88u;
    buf[3] = 92u;
    buf[4] = 96u;
    CHECK(oxyii_mask_spo2_warmup_window(buf, sizeof(buf)) == 0u,
          "normal start dropping deeper before rebounding must not be masked");

    /* 5. Too short (<20 samples) -> 0 masked */
    memset(buf, 97u, 15u);
    buf[0] = 83u;
    CHECK(oxyii_mask_spo2_warmup_window(buf, 15u) == 0u,
          "short window (<20 samples) must safely return 0");
}

int main(void)
{
    test_rejects_without_magic();
    test_rejects_short_buffer();
    test_sample_count_is_32_bit();
    test_interval_scales_exactly();
    test_implausible_interval_degrades_to_1hz();
    test_one_hz_is_unchanged();
    test_builder_roundtrip_and_wall_timestamp();
    test_stats_builder_and_checksum();
    test_stats_clean_night_and_all_invalid();
    test_stats_hysteresis_and_abort();
    test_stats_baseline_mode_above_avg();
    test_stats_short_recording_o2_score_na_and_pct90();
    test_stats_range_edges();
    test_spo2_warmup_window_filter();

    if (g_failures) {
        printf("oxyii_trailer tests FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("oxyii_trailer tests passed\n");
    return 0;
}