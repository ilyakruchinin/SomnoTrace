/*
 * SomnoTrace - event_json host test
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

/*
 * The other side is the SomnoClub validator: t_us and dur_us must parse as
 * JSON integers (no '.', no exponent) equal to the values the firmware had.
 * Inputs are 16-digit epoch microseconds with non-zero low digits, where a
 * double print loses or reformats them.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "event_json.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* The literal text of a top-level numeric field, as a JSON reader sees it. */
static int field_text(const char *line, const char *name, char *out, size_t cap)
{
    char key[32];
    snprintf(key, sizeof key, "\"%s\":", name);
    const char *p = strstr(line, key);
    if (!p) return -1;
    p += strlen(key);
    size_t n = strspn(p, "-+0123456789.eE");
    if (n == 0 || n >= cap) return -1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 0;
}

static void check_exact(int64_t t_us, int64_t dur_us)
{
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "dataId", "Event");
    size_t len = 0;
    char *line = event_json_line(t_us, dur_us, "ObstructiveApnea", "resmed_as11", data, &len);
    CHECK(line != NULL);
    if (!line) return;
    CHECK(len == strlen(line) && len > 0 && line[len - 1] == '\n');
    CHECK(strchr(line, '\n') == line + len - 1);

    char txt[32];
    CHECK(field_text(line, "t_us", txt, sizeof txt) == 0);
    CHECK(strpbrk(txt, ".eE") == NULL);
    CHECK(strtoll(txt, NULL, 10) == t_us);
    CHECK(field_text(line, "dur_us", txt, sizeof txt) == 0);
    CHECK(strpbrk(txt, ".eE") == NULL);
    CHECK(strtoll(txt, NULL, 10) == dur_us);

    cJSON *back = cJSON_Parse(line);
    CHECK(back != NULL);
    if (back) {
        CHECK(cJSON_IsString(cJSON_GetObjectItem(back, "type")));
        CHECK(strcmp(cJSON_GetObjectItem(back, "source")->valuestring, "resmed_as11") == 0);
        cJSON *d = cJSON_GetObjectItem(back, "data");
        CHECK(cJSON_IsObject(d) && cJSON_IsString(cJSON_GetObjectItem(d, "dataId")));
        cJSON_Delete(back);
    }
    free(line);
}

int main(void)
{
    check_exact(1796577901443000LL, 14000000LL);  /* the value the device sent */
    check_exact(1796577901443123LL, 0);           /* sub-ms digits a %.15g print drops */
    check_exact(9007199254740993LL, 1LL);         /* 2^53 + 1: not a double at all */
    check_exact(0, 0);

    size_t len = 0;
    char *line = event_json_line(1, 2, NULL, NULL, NULL, &len);
    CHECK(line && strstr(line, "\"data\"") == NULL);
    free(line);

    printf(failures ? "event_json_test: %d failure(s)\n" : "event_json_test: OK\n", failures);
    return failures ? 1 : 0;
}
