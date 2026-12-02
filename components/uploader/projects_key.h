/*
 * SomnoTrace - Project S setup-key decoder (host + bearer token)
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
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decode a `ps1_<base64url(host + "|" + sc_tok_...)>` setup key into
 * `host_out` and `tok_out`. Pure C11 with no ESP-IDF dependencies so host unit
 * tests can exercise it directly. Returns true only when both host and token
 * pass syntax validation and fit in their output buffers. */
bool projects_parse_key(const char *key,
                      char *host_out, size_t host_cap,
                      char *tok_out, size_t tok_cap);

#ifdef __cplusplus
}
#endif
