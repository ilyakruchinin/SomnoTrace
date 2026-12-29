/*
 * SomnoTrace - Host unit tests for Gen1/Gen2 live-PPG worn & signal guards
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

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "oximetry_live_guard.h"

static int g_failures = 0;

#define CHECK(cond, msg) do {                                               \
    if (!(cond)) {                                                          \
        printf("FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg));            \
        g_failures++;                                                       \
    }                                                                       \
} while (0)

static void test_charger_and_worn_states(void)
{
    /* Battery state: 0=normal, 1=charging, 2=charged, 3=low battery (10%). */
    CHECK(!ox_live_bat_state_on_charger(0), "bat_state 0 is not on charger");
    CHECK(ox_live_bat_state_on_charger(1), "bat_state 1 (charging) is on charger");
    CHECK(ox_live_bat_state_on_charger(2), "bat_state 2 (charged) is on charger");
    CHECK(!ox_live_bat_state_on_charger(3), "bat_state 3 (low battery) must stay off-charger");

    /* Gen1 CMD_RT_PARAM (0x17) (#385): state 3 ("charged" / odd fault code)
     * previously passed `(st_b & 1) != 0` and started 14h charger sessions. */
    CHECK(ox_legacy_rt_param_worn(0, 1), "Gen1 normal worn (bat=0, st=1)");
    CHECK(ox_legacy_rt_param_worn(3, 1), "Gen1 low-battery worn (bat=3, st=1)");
    CHECK(!ox_legacy_rt_param_worn(0, 0), "Gen1 lead-off (st=0)");
    CHECK(!ox_legacy_rt_param_worn(0, 2), "Gen1 probe-out/charging (st=2)");
    CHECK(!ox_legacy_rt_param_worn(0, 3), "Gen1 odd state 3 must NOT count as worn");
    CHECK(!ox_legacy_rt_param_worn(1, 1), "Gen1 charging with st=1 must NOT count as worn");
    CHECK(!ox_legacy_rt_param_worn(2, 1), "Gen1 charged on USB with st=1 must NOT count as worn");
    CHECK(!ox_legacy_rt_param_worn(2, 3), "Gen1 charged on USB with st=3 must NOT count as worn");

    /* Gen2 OxyII RtParam (0x04 / 0x11): only sensorState == 1 is lead-on;
     * state 2 (SENSOR_STA_PROBE_OUT) and state 3 (sensor fault) are NOT worn. */
    CHECK(ox_oxyii_rt_param_worn(0, 1), "Gen2 normal worn (bat=0, st=1)");
    CHECK(ox_oxyii_rt_param_worn(3, 1), "Gen2 low-battery worn (bat=3, st=1)");
    CHECK(!ox_oxyii_rt_param_worn(0, 0), "Gen2 lead-off (st=0)");
    CHECK(!ox_oxyii_rt_param_worn(0, 2), "Gen2 probe-out (st=2) must NOT count as worn");
    CHECK(!ox_oxyii_rt_param_worn(0, 3), "Gen2 sensor fault (st=3) must NOT count as worn");
    CHECK(!ox_oxyii_rt_param_worn(1, 1), "Gen2 charging (bat=1) must NOT count as worn");
    CHECK(!ox_oxyii_rt_param_worn(2, 1), "Gen2 charged on USB (bat=2) must NOT count as worn");
}

static void test_vitals_and_session_eligibility(void)
{
    CHECK(!ox_live_vitals_valid(0, 0), "0/0 invalid");
    CHECK(!ox_live_vitals_valid(0xFF, 0xFFFF), "0xFF/0xFFFF invalid");
    CHECK(!ox_live_vitals_valid(101, 251), "out-of-range 101%/251bpm invalid");
    CHECK(ox_live_vitals_valid(96, 0xFFFF), "valid SpO2 alone is valid");
    CHECK(ox_live_vitals_valid(100, 0), "SpO2 100% alone is valid");
    CHECK(ox_live_vitals_valid(0, 250), "pulse 250 alone is valid");
    CHECK(ox_live_vitals_valid(0xFF, 62), "valid HR alone is valid");
    CHECK(ox_live_vitals_valid(100, 250), "upper boundary 100%/250bpm valid");

    CHECK(!ox_live_can_keep_paused(0), "a shell without valid vitals must not stay resumable");
    CHECK(ox_live_can_keep_paused(1), "one valid row stays resumable");

    CHECK(!ox_live_can_finalize(50951, 0), "14h charger shell with 0 valid rows cannot finalize");
    CHECK(!ox_live_can_finalize(9, 9), "sub-10s session cannot finalize");
    CHECK(ox_live_can_finalize(10, 1), "10s session with >=1 valid row can finalize");
}

static void test_rows_before_a_recording(void)
{
    uint32_t life = 1000;
    CHECK(ox_live_eval_row(OX_LIVE_CLOSED, false, 0, 15999, &life) == OX_LIVE_ROW_WARMING,
          "dead sensor waits for 15 s");
    CHECK(ox_live_eval_row(OX_LIVE_CLOSED, false, 0, 16000, &life) == OX_LIVE_ROW_STANDBY,
          "dead sensor enters standby after 15 s");
    CHECK(life == 1000, "a dead row is no sign of life");

    /* PPG never opens a recording, but it keeps a cold finger out of standby. */
    CHECK(ox_live_eval_row(OX_LIVE_CLOSED, false, 150, 16000, &life) == OX_LIVE_ROW_WARMING,
          "PPG without valid vitals must not open");
    CHECK(life == 16000, "PPG is a sign of life");
    CHECK(ox_live_eval_row(OX_LIVE_CLOSED, false, 0, 30999, &life) == OX_LIVE_ROW_WARMING,
          "standby counts from the last PPG");

    CHECK(ox_live_eval_row(OX_LIVE_CLOSED, true, 0, 31000, &life) == OX_LIVE_ROW_RECORD,
          "valid vitals open without PPG");
}

static void test_rows_of_a_recording(void)
{
    uint32_t life = 1000;
    CHECK(ox_live_eval_row(OX_LIVE_OPEN, false, 0, 90999, &life) == OX_LIVE_ROW_RECORD,
          "an open recording tolerates less than 90 s");
    CHECK(ox_live_eval_row(OX_LIVE_OPEN, false, 0, 91000, &life) == OX_LIVE_ROW_STANDBY,
          "an open recording ends after 90 s");
    CHECK(ox_live_eval_row(OX_LIVE_OPEN, false, 1, 91000, &life) == OX_LIVE_ROW_RECORD,
          "PPG keeps an open recording alive");
    CHECK(life == 91000, "PPG with a row is a sign of life");

    /* Rows stop, raw data goes on: only the time decides. */
    CHECK(!ox_live_is_silent(180999, life), "89.999 s of silence");
    CHECK(ox_live_is_silent(181000, life), "90 s of silence");
    CHECK(!ox_live_is_silent(500, 0xFFFFFF00u), "the millisecond counter may wrap");

    /* After a lost link the first sign of life continues the recording. */
    life = 1000;
    CHECK(ox_live_eval_row(OX_LIVE_PAUSED, false, 0, 20000, &life) == OX_LIVE_ROW_WARMING,
          "a paused recording waits for a sign of life");
    CHECK(ox_live_eval_row(OX_LIVE_PAUSED, false, 0, 91000, &life) == OX_LIVE_ROW_STANDBY,
          "a paused recording ends after 90 s connected without one");
    CHECK(ox_live_eval_row(OX_LIVE_PAUSED, false, 1, 91000, &life) == OX_LIVE_ROW_RECORD,
          "a cold finger continues a paused recording");
}

/* ── spec/test-vectors/ring-unit-v1.json ─────────────────────────────
 * A ring session as the drivers run it, one step per second, with the file
 * and link work left out.  The decisions come from the real guard. */
typedef struct {
    int start, end, raw_end;
    uint32_t rows, valid_rows;
} unit_t;

typedef struct {
    ox_live_state_t state;
    bool connected;
    uint32_t life_ms, ppg;
    int last_row, off_since;
    unit_t open, units[4];
    int n_units;
} ring_t;

static int s_off_finger_s, s_resume_s, s_slack_s;

static void ring_finish(ring_t *r)
{
    if (r->state == OX_LIVE_CLOSED) return;
    r->state = OX_LIVE_CLOSED;
    if (ox_live_can_finalize(r->open.rows, r->open.valid_rows) && r->n_units < 4)
        r->units[r->n_units++] = r->open;
}

static void ring_second(ring_t *r, int t, const char *row, bool ppg)
{
    const uint32_t now = (uint32_t)t * 1000u;
    const bool connected = strcmp(row, "lost") != 0;
    if (connected && !r->connected) {
        r->life_ms = now;
        r->ppg = 0;
    }
    r->connected = connected;
    if (!connected) {
        if (r->state == OX_LIVE_OPEN) r->state = OX_LIVE_PAUSED;
        if (t - r->last_row >= s_resume_s) ring_finish(r);
        return;
    }

    if (ppg) {
        r->ppg += 150;
        if (r->state == OX_LIVE_OPEN && !ox_live_is_silent(now, r->life_ms))
            r->open.raw_end = t + 1;
    }

    const bool worn = strcmp(row, "valid") == 0 || strcmp(row, "invalid") == 0;
    if (worn) {
        const bool valid = row[0] == 'v';
        r->off_since = -1;
        if (r->state == OX_LIVE_PAUSED && t - r->last_row >= s_resume_s) ring_finish(r);
        ox_live_row_action_t act = ox_live_eval_row(r->state, valid, r->ppg, now, &r->life_ms);
        r->ppg = 0;
        if (act == OX_LIVE_ROW_STANDBY) ring_finish(r);
        if (act != OX_LIVE_ROW_RECORD) return;
        if (r->state == OX_LIVE_CLOSED) r->open = (unit_t){ .start = t };
        r->state = OX_LIVE_OPEN;
        r->open.rows++;
        r->open.valid_rows += valid;
        r->open.end = t + 1;
        r->last_row = t;
    } else if (strcmp(row, "none") != 0) {
        if (r->off_since < 0) r->off_since = t;
        if (t - r->off_since >= s_off_finger_s) ring_finish(r);
    } else if (ox_live_is_silent(now, r->life_ms)) {
        ring_finish(r);
    }
}

static int num(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valueint : -1;
}

static void test_shared_examples(void)
{
    static char buf[16384];
    FILE *f = fopen("spec/test-vectors/ring-unit-v1.json", "rb");
    CHECK(f != NULL, "ring-unit-v1.json is readable");
    if (!f) return;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *doc = cJSON_Parse(buf);
    CHECK(doc != NULL, "ring-unit-v1.json parses");
    if (!doc) return;

    const cJSON *limits = cJSON_GetObjectItemCaseSensitive(doc, "limits");
    s_off_finger_s = num(limits, "off_finger_s");
    s_resume_s = num(limits, "resume_s");
    s_slack_s = num(limits, "stream_slack_s");
    CHECK(num(limits, "standby_s") == (int)OX_LIVE_NO_SIGNAL_STANDBY_S, "standby limit");
    CHECK(num(limits, "no_sign_of_life_s") == (int)OX_LIVE_DEAD_STREAM_TIMEOUT_S, "sign of life limit");
    CHECK(!ox_live_can_finalize((uint32_t)num(limits, "min_rows") - 1u, 1), "too few rows");
    CHECK(ox_live_can_finalize((uint32_t)num(limits, "min_rows"), 1), "enough rows");

    int cases = 0;
    const cJSON *c, *e;
    cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(doc, "cases")) {
        const char *name = cJSON_GetObjectItemCaseSensitive(c, "case")->valuestring;
        ring_t r = { .off_since = -1 };
        int t = 0, i = 0;
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(c, "input")) {
            const char *row = cJSON_GetObjectItemCaseSensitive(e, "row")->valuestring;
            bool ppg = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "ppg"));
            for (int s = num(e, "s"); s > 0; s--)
                ring_second(&r, t++, row, ppg);
        }
        ring_finish(&r);

        const cJSON *want = cJSON_GetObjectItemCaseSensitive(c, "units");
        CHECK(r.n_units == cJSON_GetArraySize(want), name);
        cJSON_ArrayForEach(e, want) {
            if (i >= r.n_units) break;
            const unit_t *u = &r.units[i++];
            const cJSON *end = cJSON_GetObjectItemCaseSensitive(e, "end");
            CHECK(u->start == num(e, "start"), name);
            CHECK(u->end >= cJSON_GetArrayItem(end, 0)->valueint &&
                  u->end <= cJSON_GetArrayItem(end, 1)->valueint, name);
            CHECK(u->raw_end <= u->end + s_slack_s, name);
        }
        cases++;
    }
    CHECK(cases >= 21, "all shared examples ran");
    cJSON_Delete(doc);
}

int main(void)
{
    test_charger_and_worn_states();
    test_vitals_and_session_eligibility();
    test_rows_before_a_recording();
    test_rows_of_a_recording();
    test_shared_examples();
    if (g_failures != 0) {
        printf("oximetry_live_guard_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("oximetry_live_guard_test: all checks passed\n");
    return 0;
}
