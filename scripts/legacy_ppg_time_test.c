/*
 * SomnoTrace - Test: when the raw PPG samples of a Gen1 ring were measured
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

#include <stdio.h>
#include <stdlib.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { failures++; printf("FAILED %s:%d: %s\n", __func__, __LINE__, #cond); } \
} while (0)

#define WALL 1000000000000LL             /* wall clock = monotonic + this */
#define SLOT 240000

/* An invented ring: 150 numbered samples a second, the last 256 kept, 50 at most in
 * an answer.  Time 0 = before the first sample. */
static legacy_time_t t;
static int64_t now, next_no, wall;       /* number of the next sample to send */
static int64_t run[LEGACY_TIME_CAP];     /* numbers of the samples that the recorder holds */
static int run_n;
static int64_t end_no, end_us;           /* last written sample and its end */
static int64_t worst;                    /* largest error of a sample's time */
static int holes, overlaps, written;

static int64_t made(int64_t at) { return at * 150 / 1000000; }

static void wrote(const legacy_span_t *s)
{
    int n = run_n;
    CHECK(s->duration_us > 0);
    if (end_us && s->start_us < end_us) overlaps++;
    if (end_us && !s->hole) CHECK(s->start_us == end_us);
    if (s->hole) holes++;
    for (int i = 0; i < n; i++) {
        int64_t at = s->start_us + (int64_t)s->duration_us * (i + 1) / n;
        int64_t off = llabs(at - wall - run[i] * 1000000 / 150);
        if (off > worst) worst = off;
    }
    written += n;
    end_no = run[n - 1];
    end_us = s->start_us + s->duration_us;
    run_n = 0;
}

static void begin(void)
{
    legacy_time_reset(&t);
    now = 1000000; wall = WALL; next_no = made(now) - 10; run_n = 0;
    end_no = end_us = worst = 0;
    holes = overlaps = written = 0;
}

/* A raw request now.  took: until the answer is complete.  arrives: false if it never does. */
static void ask(int64_t took, bool arrives)
{
    legacy_span_t s;
    if (made(now) - next_no + 1 > 256) next_no = made(now) - 255;
    int cnt = (int)(made(now) - next_no + 1);
    if (cnt > 50) cnt = 50;
    int64_t start = now;
    now += took;
    if (!arrives || legacy_time_lost(&t, start, now + wall)) {
        if (legacy_time_rest(&t, &s)) wrote(&s);
        CHECK(run_n == 0);
        CHECK(t.held == 0);
        legacy_time_doubt(&t);
    }
    if (!arrives) { next_no += cnt; return; }
    for (int i = 0; i < cnt; i++) run[run_n++] = next_no++;
    if (legacy_time_add(&t, (uint32_t)cnt, start, took, now + wall, &s)) wrote(&s);
    CHECK((int)t.held == run_n);
    CHECK(t.held < LEGACY_TIME_HOLD);
}

static void slots(int n)
{
    for (int i = 0; i < n; i++) { ask(20000, true); now += SLOT - 20000; }
}

static void test_a_healthy_link_writes_every_answer_at_once(void)
{
    begin();
    for (int i = 0; i < 200; i++) { slots(1); CHECK(t.held == 0); }
    CHECK(holes == 1);                                       /* the start */
    CHECK(worst < 30000);
    CHECK(written == made(now - SLOT) - made(1000000) + 11);
}

static void test_a_missing_answer_leaves_a_hole_of_its_size(void)
{
    begin();
    slots(20);
    int64_t before = end_no, before_us = end_us;
    ask(2000000, false);                                     /* and the memory ran over */
    ask(20000, true);
    CHECK(end_no == before && t.held == 50);                 /* full: its time isn't known yet */
    now += SLOT - 20000;
    while (t.held) slots(1);
    CHECK(holes == 2 && overlaps == 0);
    CHECK(worst < 30000);                                    /* without this up to 1.5 s */
    CHECK(end_us > before_us);
    slots(200);
    CHECK(holes == 2 && worst < 30000);
}

static void test_an_answer_lost_while_others_are_held(void)
{
    begin();
    slots(20);
    now += 1000000;                                          /* a stall, nothing is lost */
    slots(2);
    CHECK(t.held == 100 && holes == 1);
    ask(300000, false);                                      /* 50 samples */
    CHECK(t.held == 0 && holes == 1);                        /* written behind the others */
    CHECK(worst < 40000);
    now += 20000;
    slots(40);
    CHECK(holes == 2 && overlaps == 0 && worst < 40000);
}

static void test_a_stall_without_loss_leaves_no_hole(void)
{
    for (int64_t stall = 300000; stall <= 1400000; stall += 100000) {
        begin();
        slots(20);
        now += stall;
        slots(60);
        CHECK(holes == 1 && overlaps == 0);
        CHECK(worst < 30000);
    }
}

static void test_the_memory_runs_over_while_answers_are_held(void)
{
    begin();
    slots(20);
    now += 1300000;                                          /* 240 samples wait */
    slots(1);
    now += 1000000;                                          /* 150 more, 84 are lost */
    slots(1);
    CHECK(holes == 1 && t.held == 50);                       /* the first 50 were written */
    slots(60);
    CHECK(holes == 2 && overlaps == 0 && worst < 40000);
}

static void test_a_pause_of_the_requests(void)
{
    begin();
    slots(20);
    now += 5000000;                                          /* finger off: nothing is asked */
    slots(60);
    CHECK(holes == 2 && overlaps == 0 && worst < 30000);
}

static void test_a_slow_answer_does_not_tell_the_time(void)
{
    begin();
    slots(20);
    ask(1200000, true);                                      /* not full, but late */
    CHECK(t.held > 0);
    slots(60);
    CHECK(holes == 1 && worst < 30000);
}

static void test_empty_answers(void)
{
    begin();
    slots(5);
    int w = written;
    now = now - SLOT + 20000;
    ask(1000, true);
    ask(1000, true);                                          /* nothing new since */
    CHECK(written <= w + 6 && t.held == 0);
    now += SLOT;
    slots(20);
    CHECK(holes == 1 && worst < 30000);

    legacy_span_t s;                                         /* after full ones it tells the time */
    legacy_time_reset(&t);
    CHECK(!legacy_time_add(&t, 50, 5000000, 20000, WALL, &s));
    CHECK(legacy_time_add(&t, 0, 5090000, 20000, WALL + 90000, &s));
    CHECK(s.start_us == WALL + 90000 - 333333 && s.duration_us == 333333 && s.hole);
}

static void test_a_link_that_is_always_too_slow(void)
{
    begin();
    for (int i = 0; i < 400; i++) { ask(300000, true); now += 200000; }   /* 100 a second */
    CHECK(written >= 400 * 50 - 50 - LEGACY_TIME_HOLD);
    CHECK(holes == 1 && overlaps == 0);
    CHECK(worst < 2100000);
    CHECK(made(now) - end_no < 15 * 150 + 256 + 75);                  /* not held for longer */
}

static void test_the_wall_clock_is_set(void)
{
    static const int64_t steps[] = { -3600000000LL, -5000000, 5000000, 3600000000LL };
    for (int i = 0; i < 4; i++) {
        begin();
        slots(20);
        wall += steps[i];
        worst = 0;
        slots(20);
        CHECK(holes == 2 && worst < 30000);

        begin();                                             /* while answers are held */
        slots(20);
        now += 1000000;
        slots(1);
        CHECK(t.held == 50);
        legacy_span_t s;
        wall += steps[i];
        CHECK(legacy_time_lost(&t, now, now + 20000 + wall));
        CHECK(legacy_time_rest(&t, &s) && !s.hole);
        CHECK(s.start_us + s.duration_us - WALL < now);
    }
}

static void test_limits(void)
{
    legacy_span_t s;
    legacy_time_reset(&t);
    CHECK(!legacy_time_rest(&t, &s));
    CHECK(!legacy_time_lost(&t, 99000000, WALL));            /* no answer yet, nothing to lose */

    CHECK(legacy_time_add(&t, 30, 1000000, 250000, WALL + 1250000, &s));       /* just quick enough */
    CHECK(s.hole && s.duration_us == 200000 && s.start_us == WALL + 1050000);
    CHECK(!legacy_time_add(&t, 30, 1200000, 250001, WALL + 1450001, &s));
    CHECK(legacy_time_add(&t, 20, 1700000, 0, WALL + 1700000, &s));
    CHECK(!s.hole && s.start_us == WALL + 1250000 && s.duration_us == 450000);

    /* 256 samples last 1.706 s, and then the oldest are overwritten */
    CHECK(!legacy_time_lost(&t, 1700000 + 1706666, WALL + 1700000 + 1706666));
    CHECK(legacy_time_lost(&t, 1700000 + 1706667, WALL + 1700000 + 1706667));
    CHECK(!legacy_time_lost(&t, 1701000, WALL + 1701000 + 2500000));
    CHECK(legacy_time_lost(&t, 1701000, WALL + 1701000 + 2500001));
    CHECK(!legacy_time_lost(&t, 1701000, WALL + 1701000 - 2500000));
    CHECK(legacy_time_lost(&t, 1701000, WALL + 1701000 - 2500001));

    CHECK(legacy_time_add(&t, 3, 1700001, 0, WALL + 1700000, &s));             /* the clock stood still */
    CHECK(s.duration_us == 20000);
    CHECK(legacy_time_add(&t, 0, 1700000, 0, WALL + 1700000, &s) == false);

    /* 50 came in between, so they last 1/3 s longer */
    CHECK(!legacy_time_add(&t, 50, 2700000, 20000, WALL + 2720000, &s));
    CHECK(!legacy_time_lost(&t, 1700000 + 2040000, WALL + 1700000 + 2040000));
    CHECK(legacy_time_lost(&t, 1700000 + 2046667, WALL + 1700000 + 2046667));
    CHECK(legacy_time_rest(&t, &s) && !s.hole && s.start_us == WALL + 1700000);
    CHECK(s.duration_us == 333333);                          /* as many as follow, not until now */

    /* a hole of 0.1 s is a slow answer, a longer one is a hole */
    legacy_time_reset(&t);
    CHECK(legacy_time_add(&t, 30, 1700000, 0, WALL + 1700000, &s));
    legacy_time_doubt(&t);
    CHECK(legacy_time_add(&t, 30, 2000000, 0, WALL + 2000000, &s));
    CHECK(!s.hole && s.start_us == WALL + 1700000);
    legacy_time_doubt(&t);
    CHECK(legacy_time_add(&t, 30, 2300001, 0, WALL + 2300001, &s));
    CHECK(s.hole && s.start_us == WALL + 2100001);

    legacy_time_reset(&t);                                   /* 0.1 s later is still no loss */
    CHECK(!legacy_time_add(&t, 50, 1000000, 20000, WALL, &s));
    CHECK(legacy_time_add(&t, 0, 1100000, 20000, WALL + 100000, &s));
    CHECK(s.start_us == WALL + 100000 - 333333);

    /* 100 samples since an answer 0.9 s ago: some were lost between them */
    legacy_time_reset(&t);
    CHECK(!legacy_time_add(&t, 50, 1000000, 300000, WALL, &s));
    CHECK(!legacy_time_add(&t, 49, 1450000, 300000, WALL + 450000, &s));
    CHECK(legacy_time_add(&t, 1, 1900000, 20000, WALL + 900000, &s));
    CHECK(s.hole && s.start_us == WALL - 333333 - 1373333 && s.duration_us == 2606666);
    /* but never before the end of what was written */
    legacy_time_doubt(&t);
    CHECK(!legacy_time_add(&t, 50, 2400000, 300000, WALL + 1400000, &s));
    CHECK(legacy_time_add(&t, 1, 3300000, 20000, WALL + 2300000, &s));
    CHECK(!s.hole && s.start_us == WALL + 900000 && s.duration_us == 1400000);

    legacy_time_reset(&t);                                   /* never held for ever */
    int n = 0;
    while (!legacy_time_add(&t, 50, 1000000 + n * 333333LL, 300000, WALL + n * 333333LL, &s)) n++;
    CHECK(n == 29 && t.held == 0);
    CHECK(LEGACY_TIME_CAP >= LEGACY_TIME_HOLD - 1 + LEGACY_SCHED_FULL);
}

int main(void)
{
    test_a_healthy_link_writes_every_answer_at_once();
    test_a_missing_answer_leaves_a_hole_of_its_size();
    test_an_answer_lost_while_others_are_held();
    test_a_stall_without_loss_leaves_no_hole();
    test_the_memory_runs_over_while_answers_are_held();
    test_a_pause_of_the_requests();
    test_a_slow_answer_does_not_tell_the_time();
    test_empty_answers();
    test_a_link_that_is_always_too_slow();
    test_the_wall_clock_is_set();
    test_limits();
    if (failures) { printf("%d checks failed\n", failures); return 1; }
    printf("legacy_ppg_time: all checks passed\n");
    return 0;
}
