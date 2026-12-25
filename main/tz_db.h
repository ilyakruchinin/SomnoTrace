/*
 * SomnoTrace - lookups in the embedded IANA-to-POSIX timezone table
 * Copyright (C) 2026 Plantucha <https://github.com/Plantucha>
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
#include <stddef.h>

/* The table is main/zones.json: one flat JSON object {"Area/City":"POSIX",…}.
 * These helpers scan it in place, with no heap and no JSON library, so they
 * run on the host as they do on the device. */

/* Copy the POSIX rule of zone `name` to `out`.  Returns false when the name is
 * absent, the table is malformed, or the rule does not fit in `out_len`. */
bool tz_db_rule_for_name(const char *json, size_t json_len, const char *name,
                         char *out, size_t out_len);

/* The stored rule of a zone is stale when the table holds a different rule for
 * the stored name (issue #384: a firmware with a new table still applied the
 * rule saved under the old one).  On true, `fresh` holds the table's rule.
 * An empty or unknown name, or an empty stored rule, is never stale. */
bool tz_db_saved_rule_is_stale(const char *json, size_t json_len,
                               const char *name, const char *stored,
                               char *fresh, size_t fresh_len);
