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
#include "projects_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What the device knows about one recording's machine (§9.10, §11.7).  The
 * serial never leaves the device: each slot turns it into a coded ID. */
#define PROJECTS_SERIAL_CAP 64
typedef struct {
    const char   *family;                       /* catalog family or NULL    */
    char          serial[PROJECTS_SERIAL_CAP];  /* as recorded; "" = unknown */
    bool          has_settings;
    ps_settings_t settings;
} projects_facts_t;

/* A machine or ring the device knows now, for the portal. */
typedef struct {
    const char *kind;                           /* "cpap" | "ring"           */
    char        model[40];
    char        serial[PROJECTS_SERIAL_CAP];
} projects_machine_t;

/* CPAP session facts from its own identification and the settings resolver.
 * False only on a resource failure (the unit is retried later). */
typedef bool (*projects_cpap_facts_fn_t)(const char *day, const char *session_id,
                                         projects_facts_t *out);
/* Family of the ring with this serial, or NULL when not known. */
typedef const char *(*projects_ring_family_fn_t)(const char *serial);
/* Machines known now; returns how many were written. */
typedef int (*projects_machines_fn_t)(projects_machine_t *out, int max);

void projects_set_facts_fns(projects_cpap_facts_fn_t cpap, projects_ring_family_fn_t ring,
                            projects_machines_fn_t machines);

/* Day settings changed on the card (for example an STR import): every
 * enabled slot looks at its uploaded nights again. */
void projects_settings_changed(void);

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
