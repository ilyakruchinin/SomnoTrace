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

/* Seconds without a sign of life before a worn ring counts as idle (charger,
 * dead sensor) instead of holding a BLE link indefinitely. */
#define OX_LIVE_NO_SIGNAL_STANDBY_S   15u

/* Seconds without a sign of life before an open recording ends. */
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

/* True when a paused session holds real vitals worth resuming across a toilet
 * break or transient BLE drop.  Empty shells are discarded so they cannot
 * hijack a later night's start time or noon-day. */
bool ox_live_can_keep_paused(uint32_t valid_metrics_rows);

/* True when a finished live session has enough valid vitals to run canonical
 * SNTv4 conversion. */
bool ox_live_can_finalize(uint32_t total_metrics_rows, uint32_t valid_metrics_rows);

typedef enum {
    OX_LIVE_CLOSED = 0,  /* No recording */
    OX_LIVE_PAUSED = 1,  /* Link was lost; the recording can still continue */
    OX_LIVE_OPEN   = 2,  /* SD files are open */
} ox_live_state_t;

typedef enum {
    OX_LIVE_ROW_WARMING = 0,  /* Do not record this row */
    OX_LIVE_ROW_RECORD  = 1,  /* Open or continue the recording and write this row */
    OX_LIVE_ROW_STANDBY = 2,  /* No sign of life for too long: end */
} ox_live_row_action_t;

/* Decide about one vitals row of a worn ring (spec/0017 §4.3).
 *
 * Only vitals rows open, continue or end a recording: raw PPG and ACC must
 * stay inside the time of the vitals.  A row with valid vitals opens one.
 * After that a row is a sign of life if its vitals are valid or PPG arrived
 * since the previous row.
 *   ppg_samples:   raw PPG samples since the previous row
 *   last_life_ms:  in/out time of the last sign of life.  The caller sets it to
 *                  now when the ring connects and when a recording opens. */
ox_live_row_action_t ox_live_eval_row(ox_live_state_t state,
                                      bool vitals_valid,
                                      uint32_t ppg_samples,
                                      uint32_t now_ms,
                                      uint32_t *last_life_ms);

/* True when an open recording has to end because no sign of life arrived.  To
 * be asked before raw samples are written, because the rows may have stopped. */
bool ox_live_is_silent(uint32_t now_ms, uint32_t last_life_ms);

#ifdef __cplusplus
}
#endif
