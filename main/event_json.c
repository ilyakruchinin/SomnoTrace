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

#include "event_json.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int add_int64(cJSON *obj, const char *name, int64_t v)
{
    char num[24];
    snprintf(num, sizeof num, "%" PRId64, v);
    return cJSON_AddRawToObject(obj, name, num) ? 0 : -1;
}

char *event_json_line(int64_t t_us, int64_t dur_us, const char *type,
                      const char *source, cJSON *data, size_t *out_len)
{
    cJSON *out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(data);
        return NULL;
    }
    char *buf = NULL;
    if (add_int64(out, "t_us", t_us) == 0 && add_int64(out, "dur_us", dur_us) == 0
            && cJSON_AddStringToObject(out, "type", type ? type : "")
            && cJSON_AddStringToObject(out, "source", source ? source : "")) {
        if (data) {
            cJSON_AddItemToObject(out, "data", data);
            data = NULL;
        }
        char *line = cJSON_PrintUnformatted(out);
        if (line) {
            size_t ll = strlen(line);
            buf = malloc(ll + 2u);
            if (buf) {
                memcpy(buf, line, ll);
                buf[ll] = '\n';
                buf[ll + 1u] = '\0';
                if (out_len) *out_len = ll + 1u;
            }
            cJSON_free(line);
        }
    }
    cJSON_Delete(data);
    cJSON_Delete(out);
    return buf;
}
