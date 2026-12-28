/*
 * SomnoTrace - SNT to EDF waveform conversion (BRP, PLD, SA2)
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

#define EDF_MAX_ZLE_WINDOWS 20

typedef struct {
    int64_t start_ms; /* NTP epoch ms of _ZLE rising edge (1) */
    int64_t end_ms;   /* NTP epoch ms of _ZLE falling edge (0), or 0 if still open at EOF */
    int64_t last_on_ms; /* start_ms, or the last noon restart joined into this window */
} edf_zle_window_t;

/* The AS11 restarts its own recording at noon: it reports mask off at 12:00:00
 * on its own clock and mask on again 5-9 s later, with therapy still running.
 * SomnoTrace keeps such a session in one piece (docs/cross-noon.md). */
#define EDF_NOON_OFF_WITHIN_MS   2000
#define EDF_NOON_RESTART_MAX_MS  30000

int64_t edf_find_mask_on_time(const char *events_snt_path);
int64_t edf_find_mask_off_time(const char *events_snt_path);
int edf_find_zle_windows(const char *events_snt_path, int64_t clock_drift_ms,
                         edf_zle_window_t *out, int max_windows);

/* Join windows that only the machine's noon restart separates, in place, and
 * return the new count.  tz_offset_s is the AS11's UTC offset saved with the
 * session.  Mirrored by joinNoonRestarts() in portal.html. */
int edf_join_noon_restarts(edf_zle_window_t *w, int n, int64_t clock_drift_ms,
                           int32_t tz_offset_s);

static inline uint32_t edf_ms_to_samples_25hz(int64_t ms)
{
    return (ms <= 0) ? 0 : (uint32_t)((ms * 25 + 500) / 1000);
}

static inline uint32_t edf_ms_to_samples_1hz(int64_t ms)
{
    return (ms <= 0) ? 0 : (uint32_t)((ms + 500) / 1000);
}

static inline uint32_t edf_ms_to_samples_pld(int64_t ms)
{
    return (ms <= 0) ? 0 : (uint32_t)((ms + 1000) / 2000);
}

#ifdef __cplusplus
}
#endif
