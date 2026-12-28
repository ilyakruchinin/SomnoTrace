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

#include <stdio.h>
#include <stdint.h>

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
    CHECK(ox_live_vitals_valid(0xFF, 62), "valid HR alone is valid");
    CHECK(ox_live_vitals_valid(100, 250), "upper boundary 100%/250bpm valid");

    CHECK(!ox_live_should_open(false, 0), "must not open without vitals or PPG");
    CHECK(ox_live_should_open(false, 150), "warmup PPG opens immediately");
    CHECK(ox_live_should_open(true, 0), "metrics-only ring opens on valid vitals");

    CHECK(!ox_live_can_keep_paused(0, 0), "empty 0/0 shell must not stay resumable");
    CHECK(ox_live_can_keep_paused(0, 300), "paused warmup with raw PPG stays resumable");
    CHECK(ox_live_can_keep_paused(5, 0), "paused metrics-only session stays resumable");

    CHECK(!ox_live_can_finalize(50951, 0), "14h charger shell with 0 valid rows cannot finalize");
    CHECK(!ox_live_can_finalize(9, 9), "sub-10s session cannot finalize");
    CHECK(ox_live_can_finalize(10, 1), "10s session with >=1 valid row can finalize");
}

static void test_signal_watchdog(void)
{
    /* Pre-open watchdog: 15 consecutive zero-signal ticks enter standby. */
    uint32_t streak = 0;
    for (uint32_t i = 1; i < OX_LIVE_NO_SIGNAL_STANDBY_S; i++) {
        ox_live_tick_action_t a = ox_live_eval_worn_tick(false, false, 0, &streak);
        CHECK(a == OX_LIVE_TICK_WARMING, "pre-open warming before 15s limit");
        CHECK(streak == i, "pre-open streak increments");
    }
    CHECK(ox_live_eval_worn_tick(false, false, 0, &streak) == OX_LIVE_TICK_STANDBY,
          "15th zero-signal pre-open tick enters standby");

    /* Arrival of warmup PPG resets streak and transitions to RECORD. */
    streak = 7;
    CHECK(ox_live_eval_worn_tick(false, false, 50, &streak) == OX_LIVE_TICK_RECORD,
          "warmup PPG starts recording");
    CHECK(streak == 0, "signal resets streak to 0");

    /* Active session watchdog: survives transient dropouts < 90s, ends at 90s. */
    for (uint32_t i = 1; i < OX_LIVE_DEAD_STREAM_TIMEOUT_S; i++) {
        ox_live_tick_action_t a = ox_live_eval_worn_tick(true, false, 0, &streak);
        CHECK(a == OX_LIVE_TICK_RECORD, "active session tolerates <90s signal gap");
    }
    CHECK(ox_live_eval_worn_tick(true, false, 0, &streak) == OX_LIVE_TICK_STANDBY,
          "90s dead active stream triggers standby/finalization");
}

int main(void)
{
    test_charger_and_worn_states();
    test_vitals_and_session_eligibility();
    test_signal_watchdog();
    if (g_failures != 0) {
        printf("oximetry_live_guard_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("oximetry_live_guard_test: all checks passed\n");
    return 0;
}
