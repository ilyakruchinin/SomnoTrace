/*
 * SomnoTrace - Test: which answer of a Gen1 ring belongs to which request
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

#include "legacy_reply.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { failures++; printf("FAILED %s:%d: %s\n", __func__, __LINE__, #cond); } \
} while (0)

#define TAKE LEGACY_REPLY_TAKE
#define SKIP LEGACY_REPLY_SKIP

static uint8_t buf[2048];

/* An invented raw answer.  first: number of its first sample. */
static int raw(int cnt, unsigned first)
{
    memset(buf, 0, sizeof(buf));
    buf[0] = (uint8_t)cnt;
    for (int i = 0; i < cnt; i++) {
        unsigned v = first + (unsigned)i;
        memcpy(buf + 2 + i * 9, &v, 4);
    }
    return 2 + cnt * 9;
}

static void test_every_length(void)
{
    for (int len = 0; len <= (int)sizeof(buf); len++) {
        legacy_match_t m;
        legacy_match_reset(&m);
        /* the count that would fit this length, if there is one */
        raw(len >= 2 && (len - 2) % 9 == 0 && (len - 2) / 9 <= 255 ? (len - 2) / 9 : 1, 1);
        bool is_raw = len >= 2 && (len - 2) % 9 == 0 && (len - 2) / 9 <= 50;
        bool is_vitals = len == 12 || len == 13;
        CHECK(!(is_raw && is_vitals));                       /* never both */
        CHECK((legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE) == is_raw);
        CHECK((legacy_match_reply(&m, LEGACY_DO_VITALS, buf, len) == TAKE) == is_vitals);
    }
}

static void test_a_damaged_raw_answer_is_never_vitals(void)
{
    legacy_match_t m;
    legacy_match_reset(&m);
    for (int cnt = 2; cnt <= 50; cnt++) {
        int len = raw(cnt, 1);
        buf[0] = (uint8_t)(cnt - 1);
        CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == SKIP);
        CHECK(legacy_match_reply(&m, LEGACY_DO_VITALS, buf, len) == SKIP);
        buf[0] = (uint8_t)cnt;
        buf[1] = 1;                                          /* 256 more */
        CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == SKIP);
        buf[1] = 0;
        CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len - 1) == SKIP);
    }
    CHECK(!m.raw_known);
    CHECK(legacy_raw_samples(buf, 0) == -1 && legacy_raw_samples(buf, 1) == -1);
}

static void test_the_same_answer_twice_is_taken_once(void)
{
    legacy_match_t m;
    legacy_match_reset(&m);
    int len = raw(40, 1);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == SKIP);
    len = raw(40, 41);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
    buf[len - 1] ^= 1;                                       /* one byte is enough */
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
    len = raw(0, 0);                                         /* nothing new, twice */
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);

    len = raw(40, 1);                                        /* light without any change */
    for (int i = 0; i < 40; i++) memset(buf + 2 + i * 9, 7, 9);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);

    legacy_match_reset(&m);
    len = raw(40, 81);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
    legacy_match_reset(&m);                                  /* a new connection */
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, len) == TAKE);
}

static void test_after_a_timeout_only_a_ping_helps(void)
{
    legacy_match_t m;
    legacy_match_reset(&m);
    CHECK(m.unsure);                                         /* a new connection */
    CHECK(legacy_match_ping(&m, 0, 4) && !m.unsure);
    legacy_match_done(&m, LEGACY_DO_RAW, true);
    CHECK(!m.unsure);
    CHECK(legacy_match_reply(&m, LEGACY_DO_RAW, buf, raw(40, 1)) == TAKE);
    legacy_match_done(&m, LEGACY_DO_VITALS, false);
    CHECK(m.unsure);
    CHECK(!legacy_match_ping(&m, 0, 13) && m.unsure);        /* the late vitals */
    CHECK(!legacy_match_ping(&m, 0, 2 + 9 * 40) && m.unsure);
    CHECK(legacy_match_ping(&m, 0, 4) && !m.unsure);
    legacy_match_done(&m, LEGACY_DO_RAW, false);
    CHECK(m.unsure && !m.unsure_refusal);
    CHECK(legacy_match_ping(&m, 1, 4) && !m.unsure);         /* a ring without this command */
}

static void test_a_ring_that_answers_no_ping(void)
{
    legacy_match_t m;
    legacy_match_reset(&m);
    CHECK(legacy_match_silence(&m) && !m.unsure);            /* never answered one: go on */
    legacy_match_done(&m, LEGACY_DO_RAW, false);
    CHECK(legacy_match_silence(&m) && !m.unsure && !m.unsure_refusal);
    legacy_match_done(&m, LEGACY_DO_VITALS, false);
    CHECK(legacy_match_ping(&m, 0, 4));
    legacy_match_done(&m, LEGACY_DO_VITALS, false);
    CHECK(!legacy_match_silence(&m) && m.unsure);            /* it does answer them: stay unsure */
}

static void test_a_late_refusal_of_raw_is_not_the_answer_to_the_ping(void)
{
    legacy_match_t m;
    legacy_match_reset(&m);
    legacy_match_done(&m, LEGACY_DO_RAW, false);             /* the first raw request ever */
    CHECK(!legacy_match_ping(&m, 1, 4) && m.unsure);
    CHECK(legacy_match_ping(&m, 0, 4) && !m.unsure && !m.unsure_refusal);
    legacy_match_done(&m, LEGACY_DO_VITALS, false);
    CHECK(legacy_match_ping(&m, 1, 4) && !m.unsure);
}

int main(void)
{
    test_every_length();
    test_a_damaged_raw_answer_is_never_vitals();
    test_the_same_answer_twice_is_taken_once();
    test_after_a_timeout_only_a_ping_helps();
    test_a_ring_that_answers_no_ping();
    test_a_late_refusal_of_raw_is_not_the_answer_to_the_ping();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all legacy_reply tests passed\n");
    return 0;
}
