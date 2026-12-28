/*
 * SomnoTrace - Pure worn/charger and live-PPG signal guards (Gen1 & Gen2)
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

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Consecutive 1 Hz ticks with worn=true, invalid vitals, and zero PPG samples
 * before a not-yet-opened session declares charger/idle standby instead of
 * holding a BLE link indefinitely. */
#define OX_LIVE_NO_SIGNAL_STANDBY_S   15u

/* Consecutive 1 Hz ticks with invalid vitals and zero PPG samples inside an
 * active live-PPG session before treating the stream as dead/off-finger. */
#define OX_LIVE_DEAD_STREAM_TIMEOUT_S 90u

/* Wellue batteryState enum shared across Gen1 (0x17[8] / 0x1B[4]) and Gen2
 * OxyII RtParam (0x04[12] / 0x11[12]):
 *   0 = not charging, 1 = charging, 2 = charging complete, 3 = low battery (10%).
 * Only states 1 and 2 indicate external charger power; state 3 must remain
 * eligible for worn recording when the battery runs low overnight. */
bool ox_live_bat_state_on_charger(uint8_t bat_state);

/* True when at least one physiological vital reading is within valid range
 * (SpO2 1..100% or HR 1..250 bpm). */
bool ox_live_vitals_valid(uint8_t spo2, uint16_t hr);

/* Gen1 CMD_RT_PARAM (0x17): payload[8] = batteryState, payload[11] = sensorState
 * (0 = lead off, 1 = lead on, 2/3 = probe-out / charger / sensor fault).
 * Bitwise (sensorState & 1) is NOT safe because state 3 ("charged" / fault)
 * sets bit 0 (#385). */
bool ox_legacy_rt_param_worn(uint8_t bat_state, uint8_t sensor_state);

/* Gen2 OxyII RtParam (0x04 OP_LIVE_B / 0x11 OP_AUTO_PARAM):
 * payload[5] = sensorState (0 = lead off, 1 = lead on, 2 = probe out,
 * 3 = sensor fault / leftover file handle), payload[12] = batteryState. */
bool ox_oxyii_rt_param_worn(uint8_t bat_state, uint8_t sensor_state);

/* True when a live-PPG session may open its SD files on this tick: requires
 * either valid vitals or at least one raw optical PPG sample so phantom
 * worn flags with dead sensors never create empty recordings. */
bool ox_live_should_open(bool vitals_valid, uint32_t ppg_samples);

/* True when a paused session holds real captured signal worth resuming across
 * a toilet break or transient BLE drop (even during initial SpO2 warmup once
 * raw PPG samples have been written).  Zero-vital + zero-PPG shells are
 * discarded so they cannot hijack a later night's start time or noon-day. */
bool ox_live_can_keep_paused(uint32_t valid_metrics_rows, uint32_t raw_ppg_samples);

/* True when a finished live session has enough valid vitals to run canonical
 * SNTv4 conversion. */
bool ox_live_can_finalize(uint32_t total_metrics_rows, uint32_t valid_metrics_rows);

typedef enum {
    OX_LIVE_TICK_WARMING = 0,  /* Worn, waiting for first valid vitals or PPG */
    OX_LIVE_TICK_RECORD  = 1,  /* Open/keep recording this tick */
    OX_LIVE_TICK_STANDBY = 2,  /* No real signal for timeout window -> off-finger */
} ox_live_tick_action_t;

/* Advance the 1 Hz signal watchdog by one tick while the ring reports worn.
 *   is_active:     whether SD files are currently open
 *   vitals_valid:  ox_live_vitals_valid(spo2, hr) for this second
 *   ppg_samples:   raw PPG samples observed during this second
 *   streak_inout:  in/out counter of consecutive zero-signal seconds
 */
ox_live_tick_action_t ox_live_eval_worn_tick(bool is_active,
                                             bool vitals_valid,
                                             uint32_t ppg_samples,
                                             uint32_t *streak_inout);

#ifdef __cplusplus
}
#endif
