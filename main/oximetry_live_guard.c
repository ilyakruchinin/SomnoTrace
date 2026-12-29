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

#include "oximetry_live_guard.h"

bool ox_live_bat_state_on_charger(uint8_t bat_state)
{
    return bat_state == 1u || bat_state == 2u;
}

bool ox_live_vitals_valid(uint8_t spo2, uint16_t hr)
{
    return (spo2 > 0u && spo2 <= 100u) || (hr > 0u && hr <= 250u);
}

bool ox_legacy_rt_param_worn(uint8_t bat_state, uint8_t sensor_state)
{
    return sensor_state == 1u && !ox_live_bat_state_on_charger(bat_state);
}

bool ox_oxyii_rt_param_worn(uint8_t bat_state, uint8_t sensor_state)
{
    return sensor_state == 1u && !ox_live_bat_state_on_charger(bat_state);
}

bool ox_live_can_keep_paused(uint32_t valid_metrics_rows)
{
    return valid_metrics_rows > 0u;
}

bool ox_live_can_finalize(uint32_t total_metrics_rows, uint32_t valid_metrics_rows)
{
    return total_metrics_rows >= 10u && valid_metrics_rows > 0u;
}

ox_live_row_action_t ox_live_eval_row(ox_live_state_t state,
                                      bool vitals_valid,
                                      uint32_t ppg_samples,
                                      uint32_t now_ms,
                                      uint32_t *last_life_ms)
{
    if (vitals_valid || ppg_samples > 0u) {
        *last_life_ms = now_ms;
        return (vitals_valid || state != OX_LIVE_CLOSED) ? OX_LIVE_ROW_RECORD
                                                         : OX_LIVE_ROW_WARMING;
    }
    if (state == OX_LIVE_CLOSED) {
        return (now_ms - *last_life_ms) >= OX_LIVE_NO_SIGNAL_STANDBY_S * 1000u
                   ? OX_LIVE_ROW_STANDBY : OX_LIVE_ROW_WARMING;
    }
    if (ox_live_is_silent(now_ms, *last_life_ms))
        return OX_LIVE_ROW_STANDBY;
    return state == OX_LIVE_OPEN ? OX_LIVE_ROW_RECORD : OX_LIVE_ROW_WARMING;
}

bool ox_live_is_silent(uint32_t now_ms, uint32_t last_life_ms)
{
    return (now_ms - last_life_ms) >= OX_LIVE_DEAD_STREAM_TIMEOUT_S * 1000u;
}
