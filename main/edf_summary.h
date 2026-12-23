/*
 * SomnoTrace - STR.edf summary generation from protobuf spool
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

#include "edf_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exported in edf_internal.h:
 *   edf_generate_str_edf(...)
 */

/* The settings of one Series 11 session as EDF digital values (`values` holds
 * STR_DATA_COUNT; -1 where absent): its own verified live capture, or, on a day
 * without any live capture, the day's verified imported record.  The two are
 * never mixed within a day, so a difference between sessions is a real change.
 * `serial` is the session's own verified machine.  *have is false when no
 * trustworthy settings exist; an error is returned only for I/O or memory
 * faults.  Used for uploads only, never for STR.edf. */
esp_err_t edf_summary_session_settings(const char *day, const char *session_id,
                                       const char *serial, int16_t *values, bool *have);

#ifdef __cplusplus
}
#endif
