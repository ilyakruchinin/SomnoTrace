/*
 * SomnoTrace - Host tests for the counters of lost and late oximeter data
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

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { failures++; printf("FAILED %s:%d: %s\n", __func__, __LINE__, #cond); } \
} while (0)

#define T0 1796126400000000LL  /* invented */
#define MS 1000LL

static void test_a_clean_stream_shows_the_rate_and_no_loss(void)
{
    ox_link_stats_t s = {0};
    ox_link_open(&s, true, T0);
    for (int i = 1; i <= 120; i++) {
        ox_link_seq(&s, OX_LINK_SEQ_PPG, (uint8_t)(250 + i));  /* runs over 255 */
        ox_link_ppg(&s, T0 + i * 500 * MS, 75, 0);
    }
    CHECK(ox_link_pause(&s, T0 + 60500 * MS));
    CHECK(s.rec.ppg == 120 * 75 && s.rec.timed_ppg == 119 * 75);
    CHECK(s.rec.span_ms == 119 * 500 && s.longest_ms == 500);
    CHECK(s.rec.gap_1000 == 0 && s.rec.gap_2500 == 0 && s.rec.fifo_over == 0);
    CHECK(s.rec.seq_next[OX_LINK_SEQ_PPG] == 119 && s.rec.seq_jump[OX_LINK_SEQ_PPG] == 0);
    CHECK(s.rec.parts == 1 && s.rec.away_s == 0);
    char line[OX_LINK_LINE_MAX];
    ox_link_line(&s, 1, line, sizeof(line));
    CHECK(strstr(line, "ppg=9000 rate=150.00 Hz gaps>1s=0") != NULL);
}

/* 150 Hz for 30 min: the rate has to be right to much better than the 0.2% that
 * a clean recording may be off. */
static void check_rate(uint32_t samples, const char *want)
{
    ox_link_stats_t s = {0};
    ox_link_open(&s, true, T0);
    uint64_t n = 0;
    while (n < 150u * 1800u) {
        n += samples;
        ox_link_ppg(&s, T0 + (int64_t)(n * 1000000u / 150u), samples, 256);
    }
    CHECK(ox_link_pause(&s, T0 + 1900000 * MS));
    int64_t real_us = (int64_t)(s.rec.timed_ppg * 1000000ULL / 150u);
    int64_t off_us = real_us - (int64_t)s.rec.span_ms * MS;
    CHECK(off_us >= -MS && off_us <= 2 * MS);
    char line[OX_LINK_LINE_MAX];
    ox_link_line(&s, 1, line, sizeof(line));
    CHECK(strstr(line, want) != NULL);
}

static void test_the_rate_is_exact_when_packets_do_not_take_whole_milliseconds(void)
{
    const uint32_t sizes[] = {1, 7, 36, 41, 50, 61, 102};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) check_rate(sizes[i], "rate=150.00 Hz");

    /* in several parts, with packets 999 us apart: nothing is lost at a pause */
    ox_link_stats_t s = {0};
    for (int part = 0; part < 100; part++) {
        int64_t t = T0 + part * 60000 * MS;
        ox_link_open(&s, part == 0, t);
        for (int i = 0; i <= 10; i++) ox_link_ppg(&s, t + i * 999, 1, 0);
        ox_link_pause(&s, t + 100 * MS);
    }
    CHECK(s.rec.span_ms == 999);
}

static void test_limits_of_the_gaps(void)
{
    ox_link_stats_t s = {0};
    ox_link_open(&s, true, T0);
    int64_t t = T0;
    ox_link_ppg(&s, t, 75, 0);
    ox_link_ppg(&s, t += 1000 * MS, 75, 0);
    CHECK(s.now.gap_1000 == 0);
    ox_link_ppg(&s, t += 1001 * MS, 75, 0);
    CHECK(s.now.gap_1000 == 1 && s.now.gap_2500 == 0);
    ox_link_ppg(&s, t += 2500 * MS, 75, 0);          /* the file still joins these */
    CHECK(s.now.gap_1000 == 2 && s.now.gap_2500 == 0);
    ox_link_ppg(&s, t += 2501 * MS, 75, 0);
    CHECK(s.now.gap_1000 == 3 && s.now.gap_2500 == 1);
    ox_link_ppg(&s, t, 75, 0);                       /* two packets at once take no time */
    CHECK(s.longest_ms == 2501 && s.now.timed_ppg == 5 * 75 && s.now.ppg == 6 * 75);
}

static void test_a_late_drain_is_told_from_the_memory_of_the_ring(void)
{
    ox_link_stats_t s = {0};
    ox_link_open(&s, true, T0);
    int64_t t = T0;
    ox_link_ppg(&s, t, 150, 600);
    ox_link_ppg(&s, t += 4000 * MS, 600, 600);       /* 600 samples at 150 Hz */
    CHECK(s.now.fifo_over == 0);
    ox_link_ppg(&s, t += 4001 * MS, 600, 600);
    CHECK(s.now.fifo_over == 1);
    ox_link_ppg(&s, t += 1706666, 250, 256);         /* 256 samples take 1706666.7 us */
    CHECK(s.now.fifo_over == 1);
    ox_link_ppg(&s, t += 1706667, 250, 256);
    CHECK(s.now.fifo_over == 2);
}

static void test_a_clock_set_back_adds_no_time(void)
{
    ox_link_stats_t s = {0};
    ox_link_open(&s, true, T0);
    ox_link_ppg(&s, T0 + 5000 * MS, 75, 0);
    ox_link_ppg(&s, T0 + 1000 * MS, 75, 0);
    CHECK(s.now.ppg == 150 && s.now.timed_ppg == 0 && s.now.span_ms == 0);
    ox_link_ppg(&s, T0 + 1500 * MS, 75, 0);
    CHECK(s.now.timed_ppg == 75 && s.now.span_ms == 500);
}

static void test_frame_numbers(void)
{
    ox_link_stats_t s = {0};
    const uint8_t seq[] = {9, 10, 10, 13, 12};
    for (size_t i = 0; i < sizeof(seq); i++) ox_link_seq(&s, OX_LINK_SEQ_ALL, seq[i]);
    CHECK(s.now.seq_next[1] == 1 && s.now.seq_same[1] == 1);
    CHECK(s.now.seq_jump[1] == 2 && s.now.seq_missed[1] == 2 + 254);
    CHECK(s.now.seq_next[0] == 0 && !s.seq_known[0]);
    ox_link_seq_restart(&s);
    ox_link_seq(&s, OX_LINK_SEQ_ALL, 77);
    CHECK(s.now.seq_jump[1] == 2);
}

static void test_parts_of_one_recording_are_added_up(void)
{
    ox_link_stats_t s = {0};
    s.now.q_full = 7;                                 /* before the recording */
    ox_link_open(&s, true, T0);
    ox_link_ppg(&s, T0 + 1000 * MS, 75, 0);
    s.now.q_full += 2;
    CHECK(ox_link_pause(&s, T0 + 2000 * MS));
    CHECK(!ox_link_pause(&s, T0 + 3000 * MS));       /* not added twice */
    s.now.bad_frames += 5;                            /* between two parts */
    ox_link_open(&s, false, T0 + 32000 * MS);
    ox_link_ppg(&s, T0 + 33000 * MS, 75, 0);         /* the pause is no gap */
    s.now.bad_frames += 1;
    CHECK(ox_link_pause(&s, T0 + 34000 * MS));
    CHECK(s.rec.q_full == 2 && s.rec.bad_frames == 1);
    CHECK(s.rec.parts == 2 && s.rec.away_s == 30 && s.rec.ppg == 150);
    CHECK(s.rec.gap_1000 == 0);

    ox_link_open(&s, true, T0 + 90000 * MS);          /* the next recording */
    CHECK(ox_link_pause(&s, T0 + 91000 * MS));
    CHECK(s.rec.parts == 1 && s.rec.q_full == 0 && s.rec.away_s == 0 && s.longest_ms == 0);
    CHECK(s.now.parts == 3 && s.now.q_full == 9);
}

static void test_every_line_fits_into_the_log(void)
{
    ox_link_stats_t s;
    memset(&s, 0xff, sizeof(s));
    char line[1024];
    for (int i = 0; i < OX_LINK_LINES; i++) {
        ox_link_line(&s, i, line, sizeof(line));
        CHECK(strlen(line) > 20 && strlen(line) < OX_LINK_LINE_MAX);
    }
    ox_link_total(&s, line, sizeof(line));
    CHECK(strlen(line) > 20 && strlen(line) < OX_LINK_LINE_MAX);
}

static void test_the_text(void)
{
    ox_link_stats_t s = {0};
    s.rec = (ox_link_counts_t){
        .no_mem = 1, .overflow = 2, .bad_frames = 3, .bad_decrypt = 4, .q_full = 5, .q_full_ppg = 6,
        .q_left = 7, .cut_ppg = 8, .ppg = 9, .timed_ppg = 29997, .span_ms = 200000, .gap_1000 = 10,
        .gap_2500 = 11, .fifo_over = 12, .seq_next = {13, 17}, .seq_same = {14, 18},
        .seq_jump = {15, 19}, .seq_missed = {16, 20}, .req = 21, .req_timeout = 22, .req_fail = 23,
        .req_stray = 24, .rearm = 25, .fallback = 26, .parts = 27, .away_s = 28,
    };
    s.longest_ms = 29;
    s.now = s.rec;
    const char *want[] = {
        "link lost: no_mem=1 overflow=2 bad_frames=3 decrypt=4 queue_full=5 (ppg=6) left=7 cut_ppg=8",
        "link signs: ppg=9 rate=149.98 Hz gaps>1s=10 gaps>2.5s=11 longest=29 ms late_drain=12",
        "link frame numbers next/same/jump(missed): ppg 13/14/15(16) all 17/18/19(20)",
        "link use: parts=27 away=28 s requests=21 timeout=22 failed=23 stray=24 asked_again=25 to_polling=26",
    };
    char line[OX_LINK_LINE_MAX];
    for (int i = 0; i < OX_LINK_LINES; i++) {
        ox_link_line(&s, i, line, sizeof(line));
        CHECK(strcmp(line, want[i]) == 0);
    }
    ox_link_total(&s, line, sizeof(line));
    CHECK(strcmp(line, "link since start: parts=27 ppg=9 lost_events=15 gaps>1s=10 gaps>2.5s=11"
                       " timeout=22 asked_again=25 to_polling=26") == 0);
}

int main(void)
{
    test_a_clean_stream_shows_the_rate_and_no_loss();
    test_the_rate_is_exact_when_packets_do_not_take_whole_milliseconds();
    test_limits_of_the_gaps();
    test_a_late_drain_is_told_from_the_memory_of_the_ring();
    test_a_clock_set_back_adds_no_time();
    test_frame_numbers();
    test_parts_of_one_recording_are_added_up();
    test_every_line_fits_into_the_log();
    test_the_text();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all ox_link_stats tests passed\n");
    return 0;
}
