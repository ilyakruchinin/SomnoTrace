/*
 * SomnoTrace - Host tests of the Gen1 request schedule, with an invented ring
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
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) failed(__func__, __LINE__, #x); } while (0)

static void failed(const char *where, int line, const char *what)
{
    printf("FAIL %s:%d: %s\n", where, line, what);
    if (++failures == 20) exit(1);      /* a clock that stands still would fail forever */
}

#define MS  1000LL
#define SEC 1000000LL

static legacy_result_t result(legacy_do_t what, int64_t start_ms, int64_t end_ms, int samples)
{
    return (legacy_result_t){ .what = what, .ok = true, .start_us = start_ms * MS, .end_us = end_ms * MS,
                              .first_us = (start_ms + end_ms) / 2 * MS, .samples = (uint16_t)samples, .parts = 20 };
}

/* ── An invented ring: 150 numbered samples a second, oldest first, the oldest
 * are overwritten when the memory is full.  The times of its replies are invented
 * from the reply size, close to what was seen on a Linux computer. ───────── */
typedef struct {
    int raw_ms, per_sample_us;  /* a raw reply takes raw_ms + samples * per_sample_us */
    int vitals_ms, vitals_more; /* vitals_ms up to vitals_ms + vitals_more */
    int stall_every_s, stall_ms;/* one raw reply that much longer */
} air_t;

static const air_t AIR_15 = { 30, 2400, 30, 40, 0, 0 };
static const air_t AIR_20 = { 45, 3300, 30, 40, 0, 0 };

typedef struct {
    legacy_sched_t s;
    air_t air;
    int64_t t0, now, next_stall;
    int64_t made, next, lost;   /* samples made, oldest unread one, overwritten */
    unsigned seed;
    long vitals, raw, full, waits;
    int64_t late_max, vitals_gap_max, last_vitals, raw_gap_max, last_raw;
} sim_t;

static int rnd(sim_t *m, int n)
{
    m->seed = m->seed * 1103515245u + 12345u;
    return n > 0 ? (int)((m->seed >> 16) % (unsigned)n) : 0;
}

static int ring_read(sim_t *m)
{
    m->made = (m->now + 10 * MS - m->t0) * 150 / SEC;
    if (m->made - m->next > 256) {
        m->lost += m->made - 256 - m->next;
        m->next = m->made - 256;
    }
    int n = (int)(m->made - m->next);
    if (n > LEGACY_SCHED_FULL) n = LEGACY_SCHED_FULL;
    m->next += n;
    return n;
}

static void sim_start(sim_t *m, air_t air, int backlog)
{
    memset(m, 0, sizeof(*m));
    m->air = air;
    m->now = 5000 * SEC;
    m->seed = 7;
    m->next_stall = air.stall_every_s ? m->now + air.stall_every_s * SEC : INT64_MAX;
    m->t0 = m->now - 100 * SEC;         /* the ring has been measuring for a while */
    m->next = 100 * 150 - backlog;
    legacy_sched_reset(&m->s, m->now, true);
}

static void sim_step(sim_t *m)
{
    legacy_action_t a = legacy_sched_next(&m->s, m->now);
    if (a.what == LEGACY_DO_WAIT) {
        CHECK(a.until_us > m->now);
        CHECK(a.until_us <= m->now + SEC);
        m->waits++;
        /* like vTaskDelay(): whole ticks of 10 ms, one more than needed */
        int64_t ticks = (a.until_us - m->now + 999) / 1000 / 10 + 1;
        m->now += ticks * 10 * MS - rnd(m, 10) * MS;
        return;
    }
    legacy_result_t r = { .what = a.what, .ok = true, .start_us = m->now };
    if (a.what == LEGACY_DO_VITALS) {
        if (m->vitals > 0 && m->now - m->last_vitals > m->vitals_gap_max)
            m->vitals_gap_max = m->now - m->last_vitals;
        int64_t late = (m->now - m->s.epoch_us) % SEC;
        if (late > m->late_max) m->late_max = late;
        m->last_vitals = m->now;
        m->vitals++;
        r.end_us = m->now + (m->air.vitals_ms + rnd(m, m->air.vitals_more + 1)) * MS;
    } else {
        if (m->raw > 0 && m->now - m->last_raw > m->raw_gap_max)
            m->raw_gap_max = m->now - m->last_raw;
        m->last_raw = m->now;
        m->raw++;
        r.samples = (uint16_t)ring_read(m);
        m->full += r.samples == LEGACY_SCHED_FULL;
        r.end_us = m->now + m->air.raw_ms * MS + r.samples * (int64_t)m->air.per_sample_us + rnd(m, 10) * MS;
        if (m->now >= m->next_stall) {
            r.end_us += m->air.stall_ms * MS;
            m->next_stall += m->air.stall_every_s * SEC;
        }
    }
    m->now = r.end_us;
    legacy_sched_complete(&m->s, &r);
}

static void sim_run(sim_t *m, int64_t seconds)
{
    for (int64_t end = m->now + seconds * SEC; m->now < end; ) sim_step(m);
}

static void test_healthy_links_have_four_slots_and_no_loss(void)
{
    for (int k = 0; k < 2; k++) {
        sim_t m;
        sim_start(&m, k ? AIR_20 : AIR_15, 0);
        sim_run(&m, 60);
        int64_t early = m.late_max;
        sim_run(&m, 12 * 3600);
        CHECK(m.lost == 0 && m.full == 0);
        CHECK(m.vitals >= 12 * 3600 + 59 && m.vitals <= 12 * 3600 + 61);
        CHECK(m.raw >= 4 * m.vitals - 4 && m.raw <= 4 * m.vitals);
        CHECK(m.s.vitals_missed == 0 && m.s.slots_missed == 0);
        CHECK(m.late_max <= early + 10 * MS && m.late_max <= 20 * MS);   /* no drift */
        CHECK(m.made - m.next < 60);
    }
}

static void test_a_backlog_is_worked_off(void)
{
    sim_t m;
    sim_start(&m, AIR_15, 200);
    sim_run(&m, 20);
    CHECK(m.lost == 0 && m.made - m.next <= 50);
    long full = m.full;
    CHECK(full >= 3);
    sim_run(&m, 20);
    CHECK(m.full == full);
}

static void test_short_stalls_lose_nothing(void)
{
    const int every[] = { 4, 20, 20 }, ms[] = { 230, 600, 1200 };
    for (int k = 0; k < 3; k++) {
        air_t air = AIR_15;
        air.stall_every_s = every[k];
        air.stall_ms = ms[k];
        sim_t m;
        sim_start(&m, air, 0);
        sim_run(&m, 1800);
        CHECK(m.lost == 0 && m.made - m.next <= 256);
    }
}

static void test_a_long_stall_is_not_followed_by_a_burst(void)
{
    air_t air = AIR_15;
    air.stall_every_s = 30;
    air.stall_ms = 5000;
    sim_t m;
    sim_start(&m, air, 0);
    sim_run(&m, 31);                    /* one stall */
    while (m.lost == 0 && m.now < 5040 * SEC) sim_step(&m);
    CHECK(m.lost > 400 && m.lost < 600);
    CHECK(m.s.vitals_missed >= 4 && m.s.vitals_missed <= 5);
    CHECK(m.s.slots_missed >= 12);
    long v = m.vitals, r = m.raw;
    sim_run(&m, 1);
    CHECK(m.vitals - v <= 2 && m.raw - r <= LEGACY_SCHED_SLOTS + 1);
}

static void test_a_slow_link_starves_neither(void)
{
    const air_t slow[] = { { 300, 4000, 60, 0, 0, 0 }, { 500, 0, 400, 300, 0, 0 },
                           { 100, 0, 1100, 0, 0, 0 }, { 2100, 0, 60, 0, 0, 0 } };
    for (int k = 0; k < 4; k++) {
        sim_t m;
        sim_start(&m, slow[k], 0);
        sim_run(&m, 600);
        CHECK(m.raw > 100 && m.vitals > 100);
        CHECK(m.raw_gap_max <= 4 * SEC && m.vitals_gap_max <= 4 * SEC);
    }
}

static void test_edges_of_the_deadlines(void)
{
    legacy_sched_t s;
    legacy_sched_reset(&s, 7 * SEC, true);
    CHECK(legacy_sched_next(&s, 7 * SEC).what == LEGACY_DO_VITALS);
    legacy_result_t v = result(LEGACY_DO_VITALS, 7000, 7040, 0);
    legacy_sched_complete(&s, &v);
    legacy_action_t a = legacy_sched_next(&s, 7040 * MS);
    CHECK(a.what == LEGACY_DO_WAIT && a.until_us == 7060 * MS);
    CHECK(legacy_sched_next(&s, 7060 * MS - 1).what == LEGACY_DO_WAIT);
    CHECK(legacy_sched_next(&s, 7060 * MS).what == LEGACY_DO_RAW);
    /* a late first slot leaves the second where it was */
    legacy_result_t r = result(LEGACY_DO_RAW, 7075, 7190, 36);
    legacy_sched_complete(&s, &r);
    CHECK(legacy_sched_next(&s, 7190 * MS).until_us == 7300 * MS);
    /* B, C, then D with exactly and with just less than the time it needs */
    r = result(LEGACY_DO_RAW, 7300, 7400, 36);
    legacy_sched_complete(&s, &r);
    r = result(LEGACY_DO_RAW, 7540, 7640, 36);
    legacy_sched_complete(&s, &r);
    CHECK(s.slot_no == 3);
    legacy_sched_t copy = s;
    CHECK(legacy_sched_next(&s, 7900 * MS).what == LEGACY_DO_RAW);
    a = legacy_sched_next(&copy, 7900 * MS + 1);
    CHECK(a.what == LEGACY_DO_WAIT && a.until_us == 8 * SEC && copy.slots_missed == 1);
    CHECK(legacy_sched_next(&copy, 8 * SEC - 1).what == LEGACY_DO_WAIT);
    CHECK(legacy_sched_next(&copy, 8 * SEC).what == LEGACY_DO_VITALS);
    CHECK(copy.vitals_missed == 0);
    /* exactly one second late is one missed row, and the grid stays */
    CHECK(legacy_sched_next(&copy, 9 * SEC - 1).what == LEGACY_DO_VITALS && copy.vitals_missed == 0);
    CHECK(legacy_sched_next(&copy, 9 * SEC).what == LEGACY_DO_VITALS && copy.vitals_missed == 1);
}

static void test_what_falls_exactly_on_a_slot(void)
{
    legacy_sched_t s;
    legacy_sched_reset(&s, 0, true);
    legacy_result_t v = result(LEGACY_DO_VITALS, 0, 300, 0);
    legacy_sched_complete(&s, &v);
    CHECK(legacy_sched_next(&s, 300 * MS).what == LEGACY_DO_RAW);       /* two slots, one request */
    CHECK(s.slot_no == 1 && s.slots_missed == 1);

    /* vitals that took until the first slot of the next second: raw first */
    legacy_sched_reset(&s, 0, true);
    v.end_us = 1060 * MS;
    legacy_sched_complete(&s, &v);
    CHECK(legacy_sched_next(&s, 1060 * MS).what == LEGACY_DO_RAW && s.slot_no == 4);

    /* after any pause the last slot that has begun is asked for, once */
    static const int at[LEGACY_SCHED_SLOTS] = { 60, 300, 540, 780 };
    for (int from = 1; from < 5; from++) {
        for (int64_t ms = 61; ms < 9000; ms += 7) {
            int64_t want = 0;
            while ((want + 1) / 4 * 1000 + at[(want + 1) % 4] <= ms) want++;
            legacy_sched_reset(&s, 0, true);
            s.slot_no = from;
            legacy_sched_next(&s, ms * MS);
            CHECK(s.slot_no == (want > from ? want : from));
        }
    }

    /* hours later */
    legacy_sched_reset(&s, 0, true);
    CHECK(legacy_sched_next(&s, 7200 * SEC + 310 * MS).what == LEGACY_DO_VITALS);
    CHECK(s.slot_no == 7200 * 4 + 1 && s.slots_missed == 7200 * 4 + 1 && s.vitals_no == 7200);
}

static void test_raw_can_be_switched_off_and_on(void)
{
    sim_t m;
    sim_start(&m, AIR_15, 0);
    sim_run(&m, 3);
    long raw = m.raw, v = m.vitals, w = m.waits;
    uint32_t missed = m.s.slots_missed;
    m.s.raw_on = false;
    sim_run(&m, 100);
    CHECK(m.raw == raw && m.vitals - v >= 99 && m.vitals - v <= 101);
    CHECK(m.waits - w <= 201);
    CHECK(m.s.slots_missed == missed);
    m.s.raw_on = true;
    sim_run(&m, 10);
    CHECK(m.raw - raw >= 39 && m.raw - raw <= 42);
}

static void test_failed_vitals_come_first_again(void)
{
    legacy_sched_t s;
    legacy_sched_reset(&s, 0, true);
    legacy_result_t v = result(LEGACY_DO_VITALS, 0, 1100, 0);
    v.ok = false;
    legacy_sched_complete(&s, &v);
    CHECK(legacy_sched_next(&s, 1100 * MS).what == LEGACY_DO_VITALS);
}

static void test_the_numbers_for_the_log(void)
{
    legacy_use_t u, sum;
    char line[LEGACY_USE_LINE];
    memset(&u, 0, sizeof(u));
    memset(&sum, 0, sizeof(sum));
    legacy_use_start(&u, 10 * SEC);
    for (int i = 0; i < 100; i++) {
        legacy_result_t r = result(LEGACY_DO_RAW, 10000 + i * 250,
                                   10000 + i * 250 + (i < 50 ? 110 : i < 95 ? 260 : 600),   /* exactly half, exactly 95% */
                                   i < 3 ? 50 : i == 50 ? 0 : 36);
        legacy_use_add(&u, &r);
        if (i % 4 == 0) {
            legacy_result_t v = result(LEGACY_DO_VITALS, 10000 + i * 250, 10045 + i * 250, 0);
            v.ok = i != 40;
            legacy_use_add(&u, &v);
        }
    }
    u.elapsed_us = 25 * SEC;
    legacy_use_line(&u, line, sizeof(line));
    CHECK(strcmp(line, "25 s rate=144.24 full/part/empty=3/96/1 streak=3 raw ms=125/275/575 first ms=101/300 "
                       "parts=20 gap=250 vitals=24 ms=50/50/50 gap=1000 failed=0/1") == 0);

    legacy_use_move(&sum, &u, 35 * SEC);
    CHECK(u.samples == 0 && u.from_us == 35 * SEC);
    CHECK(u.last_raw_us == 34750 * MS && u.last_vitals_us == 34 * SEC);     /* gaps go over the minute */
    legacy_use_line(&u, line, sizeof(line));                                /* nothing yet */
    CHECK(strncmp(line, "0 s rate=0.00 full/part/empty=0/0/0 streak=0 raw ms=0/0/0 first ms=0/0", 70) == 0);
    for (int i = 0; i < 2; i++) {
        legacy_result_t r = result(LEGACY_DO_RAW, 35150 + i * 200, 35250 + i * 200, 50);
        r.ok = i == 0;
        legacy_use_add(&u, &r);
    }
    CHECK(u.raw_gap_ms == 400 && u.raw_failed == 1 && u.full_now == 0 && u.longest_full == 1);
    legacy_use_move(&sum, &u, 36 * SEC);
    legacy_use_line(&sum, line, sizeof(line));
    CHECK(strcmp(line, "26 s rate=140.61 full/part/empty=4/96/1 streak=3 raw ms=125/275/575 first ms=100/300 "
                       "parts=20 gap=400 vitals=24 ms=50/50/50 gap=1000 failed=1/1") == 0);

    u = (legacy_use_t){ .elapsed_us = 86400 * SEC, .full = 345600, .part = 345600, .empty = 345600,
        .raw_failed = 99999, .vitals = 86400, .vitals_failed = 99999, .samples = 12960000, .parts = 7948800,
        .longest_full = 345600, .raw_gap_ms = 9999999, .vitals_gap_ms = 9999999, .first_max_ms = 99999 };
    u.raw_bins[LEGACY_USE_BINS - 1] = u.vitals_bins[LEGACY_USE_BINS - 1] = 1;
    legacy_use_line(&u, line, sizeof(line));                                /* a whole day fits */
    CHECK(strlen(line) < sizeof(line) - 1 && strstr(line, "rate=150.00") && strstr(line, "ms=575/575/575"));
}

int main(void)
{
    test_healthy_links_have_four_slots_and_no_loss();
    test_a_backlog_is_worked_off();
    test_short_stalls_lose_nothing();
    test_a_long_stall_is_not_followed_by_a_burst();
    test_a_slow_link_starves_neither();
    test_edges_of_the_deadlines();
    test_what_falls_exactly_on_a_slot();
    test_raw_can_be_switched_off_and_on();
    test_failed_vitals_come_first_again();
    test_the_numbers_for_the_log();
    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("legacy_ppg_schedule: all tests passed\n");
    return 0;
}
