/*
 * SomnoTrace - Project S slots: portal API and live-capture query
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 * A PARTICULAR PURPOSE. See the GNU General Public License for more details.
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
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* True when a paired, enabled slot may take raw PPG (live capture). */
bool projects_live_capture_wanted(void);

/* Both slots' status for the portal (malloc'd JSON, no secrets). */
char *projects_status_json(void);

/* Run one portal action: {"slot":"a|b","action":"check|pair|activate|cancel|
 * enable|preview|refresh|unpair", ...}.  *json_out is malloc'd. */
esp_err_t projects_action(const char *json_in, char **json_out);

#ifdef __cplusplus
}
#endif
