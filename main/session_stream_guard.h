/*
 * SomnoTrace - AS11 StreamData liveness tracking and recovery policy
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

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pure state machine guarding AS11 live-stream liveness.
 *
 * The AirSense 11 can silently drop StreamData notifications (for example
 * after prolonged standby or a tube-drying cooldown cycle) while keeping the
 * BLE link and EventNotification subscriptions alive.  If therapy starts
 * afterwards, StartStream must be re-armed — and if the link ignores the
 * re-arm, the BLE connection must be cycled cleanly rather than timing out an
 * empty 10-minute session and missing the night. */

#ifndef SW_STREAM_START_SILENCE_MS
#define SW_STREAM_START_SILENCE_MS    5000   /* 5 s silence on TherapyStart/_ZLE=1 -> re-arm */
#endif
#ifndef SW_STREAM_REARM_IDLE_MS
#define SW_STREAM_REARM_IDLE_MS      15000   /* 15 s active stall -> re-arm StartStream */
#endif
#ifndef SW_STREAM_RECONN_WAIT_MS
#define SW_STREAM_RECONN_WAIT_MS     20000   /* 20 s after re-arm with 0 packets -> reconnect */
#endif
#ifndef SW_STREAM_REARM_COOLDOWN_MS
#define SW_STREAM_REARM_COOLDOWN_MS  60000   /* min 60 s between StartStream re-arms */
#endif
#ifndef SW_STREAM_RECONN_COOLDOWN_MS
#define SW_STREAM_RECONN_COOLDOWN_MS 120000  /* min 120 s between forced BLE reconnects */
#endif
#ifndef SW_STANDBY_SILENCE_LOG_MS
#define SW_STANDBY_SILENCE_LOG_MS    30000   /* 30 s standby silence -> log once */
#endif

typedef enum {
    SW_STREAM_ACT_NONE = 0,
    SW_STREAM_ACT_LOG_STANDBY_SILENT,
    SW_STREAM_ACT_REARM,
    SW_STREAM_ACT_RECONNECT,
} sw_stream_action_t;

typedef struct {
    int64_t  last_rx_ms;
    uint32_t rx_count;
    bool     standby_silence_logged;
    int64_t  standby_silence_since_ms;
    bool     rearm_pending;
    int64_t  rearm_sent_ms;
    uint32_t rearm_rx_count;
    bool     reconn_sent_for_stall;
    int64_t  last_rearm_ms;
    int64_t  last_reconn_ms;
} sw_stream_guard_t;

static inline void sw_stream_guard_init(sw_stream_guard_t *g)
{
    if (!g) return;
    memset(g, 0, sizeof(*g));
}

/* Reset per-connection liveness fields while preserving rate-limit cooldowns
 * so repeated stalls cannot cause reconnect storms across BLE cycles. */
static inline void sw_stream_guard_on_disconnect(sw_stream_guard_t *g)
{
    if (!g) return;
    g->last_rx_ms = 0;
    g->rx_count = 0;
    g->standby_silence_logged = false;
    g->standby_silence_since_ms = 0;
    g->rearm_pending = false;
    g->rearm_sent_ms = 0;
    g->rearm_rx_count = 0;
    g->reconn_sent_for_stall = false;
}

static inline void sw_stream_guard_on_rx(sw_stream_guard_t *g,
                                         int64_t now_ms,
                                         int64_t *out_silence_ms,
                                         bool *out_recovered)
{
    if (out_silence_ms) *out_silence_ms = 0;
    if (out_recovered) *out_recovered = false;
    if (!g) return;

    if (g->standby_silence_logged) {
        if (out_silence_ms) *out_silence_ms = now_ms - g->standby_silence_since_ms;
        g->standby_silence_logged = false;
        g->standby_silence_since_ms = 0;
    }
    if (g->rearm_pending || g->reconn_sent_for_stall) {
        if (out_recovered) *out_recovered = true;
        g->rearm_pending = false;
        g->reconn_sent_for_stall = false;
    }
    g->last_rx_ms = now_ms;
    g->rx_count++;
}

static inline sw_stream_action_t sw_stream_guard_on_therapy_trigger(
    sw_stream_guard_t *g, int64_t now_ms, bool ble_connected)
{
    if (!g || !ble_connected) return SW_STREAM_ACT_NONE;

    bool silent = (g->last_rx_ms == 0) ||
                  ((now_ms - g->last_rx_ms) >= SW_STREAM_START_SILENCE_MS);
    if (silent && !g->rearm_pending &&
        (g->last_rearm_ms == 0 ||
         (now_ms - g->last_rearm_ms) >= SW_STREAM_REARM_COOLDOWN_MS)) {
        g->rearm_pending = true;
        g->rearm_sent_ms = now_ms;
        g->rearm_rx_count = g->rx_count;
        g->reconn_sent_for_stall = false;
        g->last_rearm_ms = now_ms;
        return SW_STREAM_ACT_REARM;
    }
    return SW_STREAM_ACT_NONE;
}

static inline sw_stream_action_t sw_stream_guard_tick(
    sw_stream_guard_t *g, int64_t now_ms, bool ble_connected,
    bool session_active, int64_t session_idle_ms, int64_t *out_silent_ms)
{
    if (out_silent_ms) *out_silent_ms = 0;
    if (!g) return SW_STREAM_ACT_NONE;

    if (!ble_connected) {
        sw_stream_guard_on_disconnect(g);
        return SW_STREAM_ACT_NONE;
    }

    if (!session_active) {
        if (g->last_rx_ms > 0 && !g->standby_silence_logged &&
            (now_ms - g->last_rx_ms) >= SW_STANDBY_SILENCE_LOG_MS) {
            g->standby_silence_logged = true;
            g->standby_silence_since_ms = g->last_rx_ms;
            if (out_silent_ms) *out_silent_ms = now_ms - g->last_rx_ms;
            return SW_STREAM_ACT_LOG_STANDBY_SILENT;
        }
        return SW_STREAM_ACT_NONE;
    }

    if (g->rearm_pending && g->rx_count == g->rearm_rx_count) {
        if ((now_ms - g->rearm_sent_ms) >= SW_STREAM_RECONN_WAIT_MS &&
            !g->reconn_sent_for_stall &&
            (g->last_reconn_ms == 0 ||
             (now_ms - g->last_reconn_ms) >= SW_STREAM_RECONN_COOLDOWN_MS)) {
            g->reconn_sent_for_stall = true;
            g->last_reconn_ms = now_ms;
            return SW_STREAM_ACT_RECONNECT;
        }
        return SW_STREAM_ACT_NONE;
    }

    if (!g->rearm_pending &&
        session_idle_ms >= SW_STREAM_REARM_IDLE_MS &&
        (g->last_rearm_ms == 0 ||
         (now_ms - g->last_rearm_ms) >= SW_STREAM_REARM_COOLDOWN_MS)) {
        g->rearm_pending = true;
        g->rearm_sent_ms = now_ms;
        g->rearm_rx_count = g->rx_count;
        g->reconn_sent_for_stall = false;
        g->last_rearm_ms = now_ms;
        return SW_STREAM_ACT_REARM;
    }

    return SW_STREAM_ACT_NONE;
}

#ifdef __cplusplus
}
#endif
