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

/* settings/2 from one Series 11 session's STR settings values (EDF digital,
 * -1 = absent, indices of edf_data_dict.h g_str_signals up to S.Temp).  False
 * when the mode is absent or not one the catalog knows. */
#define UPLOAD_FACTS_STR_COUNT 76
bool upload_facts_settings_from_str(const int16_t *v, ps_settings_t *out);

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
