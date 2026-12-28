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
#include "tz_db.h"

#include <string.h>

typedef struct {
    const char *p;
    const char *end;
} tz_cursor_t;

static void skip_ws(tz_cursor_t *c)
{
    while (c->p < c->end &&
           (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) {
        c->p++;
    }
}

/* Read one JSON string.  On success `*s` points at its first character and
 * `*n` is its length.  A backslash refuses: no zone name or POSIX rule in the
 * table carries an escape, so one means the table is not the expected shape. */
static bool read_string(tz_cursor_t *c, const char **s, size_t *n)
{
    skip_ws(c);
    if (c->p >= c->end || *c->p != '"') return false;
    const char *start = ++c->p;
    while (c->p < c->end && *c->p != '"') {
        if (*c->p == '\\' || *c->p == '\0') return false;
        c->p++;
    }
    if (c->p >= c->end) return false;
    *s = start;
    *n = (size_t)(c->p - start);
    c->p++;
    return true;
}

static bool expect(tz_cursor_t *c, char ch)
{
    skip_ws(c);
    if (c->p >= c->end || *c->p != ch) return false;
    c->p++;
    return true;
}

bool tz_db_rule_for_name(const char *json, size_t json_len, const char *name,
                         char *out, size_t out_len)
{
    if (!json || !name || name[0] == '\0' || !out || out_len == 0) return false;
    out[0] = '\0';
    size_t name_len = strlen(name);
    tz_cursor_t c = { json, json + json_len };
    if (!expect(&c, '{')) return false;
    skip_ws(&c);
    if (c.p < c.end && *c.p == '}') return false;
    for (;;) {
        const char *k, *v;
        size_t kn, vn;
        if (!read_string(&c, &k, &kn) || !expect(&c, ':') ||
            !read_string(&c, &v, &vn)) {
            return false;
        }
        if (kn == name_len && memcmp(k, name, kn) == 0) {
            if (vn == 0 || vn >= out_len) return false;
            memcpy(out, v, vn);
            out[vn] = '\0';
            return true;
        }
        skip_ws(&c);
        if (c.p < c.end && *c.p == ',') {
            c.p++;
            continue;
        }
        return false; /* '}' (name absent) or a malformed table */
    }
}

bool tz_db_saved_rule_is_stale(const char *json, size_t json_len,
                               const char *name, const char *stored,
                               char *fresh, size_t fresh_len)
{
    if (!stored || stored[0] == '\0') return false;
    if (!tz_db_rule_for_name(json, json_len, name, fresh, fresh_len)) return false;
    return strcmp(fresh, stored) != 0;
}
