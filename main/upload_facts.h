/*
 * SomnoTrace - Pure mapping of machine facts for Project S uploads (settings, families)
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

#include <stdint.h>
#include "projects_core.h"

/* Platform families as settings_provenance.h numbers them. */
#define UPLOAD_FACTS_AS10 10
#define UPLOAD_FACTS_AS11 11

/* STR settings indices (edf_data_dict.h g_str_signals) used for settings/1. */
enum {
    UF_STR_MODE = 5, UF_STR_C_PRESS = 7, UF_STR_AS_MAX = 9, UF_STR_AS_MIN = 10,
    UF_STR_AFH_MAX = 12, UF_STR_AFH_MIN = 13, UF_STR_RAMP_ENABLE = 60,
    UF_STR_RAMP_TIME = 61, UF_STR_EPR_ENABLE = 63, UF_STR_EPR_LEVEL = 64,
    UF_STR_MASK = 69, UF_STR_SETTINGS_END = 76,
};

/* settings/1 from one day's resolved STR settings values (EDF digital, -1 =
 * absent).  AS10 enums are 0-based, AS11 enums 1-based (spec 0002 §4.3.4).
 * False when the mode is absent or not one the catalog knows. */
bool upload_facts_settings_from_str(int platform, const int16_t *v, ps_settings_t *out);

/* Catalog family from the machine's own identification: the platform and a
 * product name that names the model.  NULL when either is missing or they
 * disagree; never derived from the therapy mode. */
const char *upload_facts_cpap_family(int platform, const char *product_name);

/* Catalog family of an oximeter from the name it advertised: "o2ring" for the
 * Wellue/Viatom ring models, NULL for anything else (wrist and fingertip
 * units, unknown names). */
const char *upload_facts_ring_family(const char *ble_name);

/* Model name for the portal ("AirSense 11", "O2Ring"), or NULL. */
const char *upload_facts_family_label(const char *family);
