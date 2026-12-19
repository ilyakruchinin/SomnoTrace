/*
 * SomnoTrace - cpap.events JSONL lines with exact integer times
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
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin".
 */
#pragma once

/*
 * One cpap.events JSONL line, with t_us and dur_us written as integers.
 *
 * cJSON_AddNumberToObject stores a double and prints it with %.15g/%.17g, so
 * a 16-digit epoch-microsecond time came out as 1.796577901443e+15: a float
 * in exponent form. The SomnoClub upload validator requires integers and
 * rejected every CPAP unit that carried events. Writing the two fields as raw
 * decimal text keeps them exact and integral whatever their size.
 *
 * Pure C over cJSON so scripts/event_json_test.c can link it.
 */

#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

/*
 * Return a malloc'd line ending in '\n' (length in *out_len), or NULL on
 * allocation failure. Takes ownership of `data`, which may be NULL.
 */
char *event_json_line(int64_t t_us, int64_t dur_us, const char *type,
                      const char *source, cJSON *data, size_t *out_len);
