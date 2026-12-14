/*
 * SomnoTrace - Host unit tests for StreamData liveness and recovery policy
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
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

#include <stdio.h>
#include <string.h>

#include "session_stream_guard.h"

static int g_failures;
#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));          \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void test_healthy_streaming_no_recovery(void)
{
    sw_stream_guard_t g;
    sw_stream_guard_init(&g);

    int64_t t = 10000;
    int64_t silence_ms = -1;
    bool recovered = true;

    for (int i = 0; i < 25; i++) {
        t += 200;
        sw_stream_guard_on_rx(&g, t, &silence_ms, &recovered);
        CHECK(silence_ms == 0, "healthy rx reports 0 standby silence");
        CHECK(!recovered, "healthy rx reports not recovered");
        CHECK(sw_stream_guard_tick(&g, t, true, false, 0, &silence_ms) == SW_STREAM_ACT_NONE,
              "healthy standby tick takes no action");
    }

    CHECK(sw_stream_guard_on_therapy_trigger(&g, t + 1000, true) == SW_STREAM_ACT_NONE,
          "TherapyStart with recent StreamData does not re-arm");
    CHECK(sw_stream_guard_on_therapy_trigger(&g, t + 2000, true) == SW_STREAM_ACT_NONE,
          "_ZLE=1 with recent StreamData does not re-arm");

    for (int i = 0; i < 25; i++) {
        t += 200;
        sw_stream_guard_on_rx(&g, t, &silence_ms, &recovered);
        CHECK(sw_stream_guard_tick(&g, t, true, true, 0, &silence_ms) == SW_STREAM_ACT_NONE,
              "healthy active tick takes no action");
    }
}

static void test_standby_silence_logs_once_and_reports_on_resume(void)
{
    sw_stream_guard_t g;
    sw_stream_guard_init(&g);

    int64_t silent_ms = 0;
    int64_t rx_silence_ms = 0;
    bool recovered = false;

    sw_stream_guard_on_rx(&g, 10000, &rx_silence_ms, &recovered);
    CHECK(sw_stream_guard_tick(&g, 39999, true, false, 0, &silent_ms) == SW_STREAM_ACT_NONE,
          "no standby silence log before 30s");

    CHECK(sw_stream_guard_tick(&g, 40000, true, false, 0, &silent_ms) == SW_STREAM_ACT_LOG_STANDBY_SILENT,
          "logs standby silence at 30s");
    CHECK(silent_ms == 30000, "reports 30000ms standby silence");

    CHECK(sw_stream_guard_tick(&g, 70000, true, false, 0, &silent_ms) == SW_STREAM_ACT_NONE,
          "standby silence logs only once per silence stretch");

    sw_stream_guard_on_rx(&g, 85000, &rx_silence_ms, &recovered);
    CHECK(rx_silence_ms == 75000, "resume reports total standby silence duration");
    CHECK(!recovered, "resume after passive standby silence sets recovered=false");
}

static void test_therapy_trigger_rearms_once_and_escalates(void)
{
    sw_stream_guard_t g;
    sw_stream_guard_init(&g);

    int64_t silent_ms = 0;
    sw_stream_guard_on_rx(&g, 10000, NULL, NULL);

    /* 5s silence at TherapyStart -> immediate re-arm */
    CHECK(sw_stream_guard_on_therapy_trigger(&g, 15000, true) == SW_STREAM_ACT_REARM,
          "TherapyStart after >=5s silence triggers StartStream re-arm");

    /* _ZLE=1 6s later must NOT double-rearm while pending */
    CHECK(sw_stream_guard_on_therapy_trigger(&g, 21000, true) == SW_STREAM_ACT_NONE,
          "_ZLE=1 does not double-rearm while re-arm pending");

    /* Before 20s wait expires, tick does nothing */
    CHECK(sw_stream_guard_tick(&g, 34999, true, true, 19999, &silent_ms) == SW_STREAM_ACT_NONE,
          "does not escalate to reconnect before 20s wait");

    /* At 20s post-rearm with 0 new packets -> escalate to clean BLE reconnect */
    CHECK(sw_stream_guard_tick(&g, 35000, true, true, 20000, &silent_ms) == SW_STREAM_ACT_RECONNECT,
          "escalates to BLE reconnect 20s after unheeded re-arm");

    /* Subsequent ticks do not re-trigger reconnect for same stall */
    CHECK(sw_stream_guard_tick(&g, 40000, true, true, 25000, &silent_ms) == SW_STREAM_ACT_NONE,
          "does not repeat reconnect for same stall");
}

static void test_rx_recovery_clears_pending(void)
{
    sw_stream_guard_t g;
    sw_stream_guard_init(&g);

    sw_stream_guard_on_rx(&g, 10000, NULL, NULL);
    CHECK(sw_stream_guard_on_therapy_trigger(&g, 20000, true) == SW_STREAM_ACT_REARM,
          "re-arm triggered on silent TherapyStart");

    int64_t silence_ms = 0;
    bool recovered = false;
    sw_stream_guard_on_rx(&g, 21500, &silence_ms, &recovered);
    CHECK(recovered, "first StreamData after re-arm sets recovered=true");
    CHECK(!g.rearm_pending && !g.reconn_sent_for_stall,
          "recovery clears pending re-arm and stall reconnect flags");
}

static void test_active_stall_rearms_at_15s_and_reconnects_at_35s(void)
{
    sw_stream_guard_t g;
    sw_stream_guard_init(&g);

    int64_t silent_ms = 0;
    sw_stream_guard_on_rx(&g, 100000, NULL, NULL);

    CHECK(sw_stream_guard_tick(&g, 114999, true, true, 14999, &silent_ms) == SW_STREAM_ACT_NONE,
          "active stall before 15s takes no action");
    CHECK(sw_stream_guard_tick(&g, 115000, true, true, 15000, &silent_ms) == SW_STREAM_ACT_REARM,
          "active stall at 15s triggers StartStream re-arm");
    CHECK(sw_stream_guard_tick(&g, 134999, true, true, 34999, &silent_ms) == SW_STREAM_ACT_NONE,
          "active stall before +20s post-rearm does not reconnect");
    CHECK(sw_stream_guard_tick(&g, 135000, true, true, 35000, &silent_ms) == SW_STREAM_ACT_RECONNECT,
          "active stall at +20s post-rearm escalates to BLE reconnect");
}

static void test_disconnect_resets_state_but_preserves_cooldowns(void)
{
    sw_stream_guard_t g;
    sw_stream_guard_init(&g);

    int64_t silent_ms = 0;
    sw_stream_guard_on_rx(&g, 10000, NULL, NULL);
    CHECK(sw_stream_guard_on_therapy_trigger(&g, 20000, true) == SW_STREAM_ACT_REARM,
          "initial re-arm at 20s");
    CHECK(sw_stream_guard_tick(&g, 40000, true, true, 20000, &silent_ms) == SW_STREAM_ACT_RECONNECT,
          "initial reconnect at 40s");

    /* BLE disconnect reported via tick(!ble_connected) */
    CHECK(sw_stream_guard_tick(&g, 40500, false, true, 20500, &silent_ms) == SW_STREAM_ACT_NONE,
          "tick when disconnected resets state without action");
    CHECK(g.last_rx_ms == 0 && g.rx_count == 0 && !g.rearm_pending && !g.reconn_sent_for_stall,
          "disconnect clears per-connection state");
    CHECK(g.last_rearm_ms == 20000 && g.last_reconn_ms == 40000,
          "disconnect preserves cooldown timestamps");

    /* Immediately after reconnect at 45s (25s after last rearm < 60s cooldown) */
    CHECK(sw_stream_guard_on_therapy_trigger(&g, 45000, true) == SW_STREAM_ACT_NONE,
          "re-arm cooldown blocks rapid re-arm across disconnect");

    /* After 60s re-arm cooldown expires (>= 80000ms), re-arm works again,
     * while 120s reconnect cooldown still protects until 160000ms. */
    CHECK(sw_stream_guard_on_therapy_trigger(&g, 85000, true) == SW_STREAM_ACT_REARM,
          "re-arm allowed after 60s cooldown");
    CHECK(sw_stream_guard_tick(&g, 106000, true, true, 21000, &silent_ms) == SW_STREAM_ACT_NONE,
          "reconnect cooldown blocks reconnect < 120s after last reconnect");
    CHECK(sw_stream_guard_tick(&g, 160000, true, true, 75000, &silent_ms) == SW_STREAM_ACT_RECONNECT,
          "reconnect allowed after 120s cooldown");
}

int main(void)
{
    test_healthy_streaming_no_recovery();
    test_standby_silence_logs_once_and_reports_on_resume();
    test_therapy_trigger_rearms_once_and_escalates();
    test_rx_recovery_clears_pending();
    test_active_stall_rearms_at_15s_and_reconnects_at_35s();
    test_disconnect_resets_state_but_preserves_cooldowns();

    printf("session_stream_guard_test: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
