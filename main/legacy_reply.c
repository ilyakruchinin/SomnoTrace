/*
 * SomnoTrace - Which answer of a Gen1 ring belongs to which request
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

#include "legacy_reply.h"

#include <string.h>

#define VITALS_LEN      12
#define VITALS_LEN_LONG 13       /* with the byte of the newer firmware */
#define PING_LEN        4

void legacy_match_reset(legacy_match_t *m)
{
    memset(m, 0, sizeof(*m));
    m->unsure = true;
}

int legacy_raw_samples(const uint8_t *p, int len)
{
    if (len < 2) return -1;
    int cnt = p[0] | (p[1] << 8);
    return cnt <= LEGACY_SCHED_FULL && len == 2 + cnt * 9 ? cnt : -1;
}

/* The same answer a second time.  Light that does not change at all can give
 * equal answers that are both real, so that is not one. */
static bool is_repeat(const legacy_match_t *m, const uint8_t *p, int len, int cnt)
{
    return cnt > 1 && len == m->last_len && memcmp(p, m->last, (size_t)len) == 0 &&
           memcmp(p + 2, p + 2 + 9, (size_t)(cnt - 1) * 9u) != 0;
}

legacy_reply_t legacy_match_reply(legacy_match_t *m, legacy_do_t what,
                                  const uint8_t *p, int len)
{
    if (what == LEGACY_DO_VITALS)
        return len == VITALS_LEN || len == VITALS_LEN_LONG ? LEGACY_REPLY_TAKE : LEGACY_REPLY_SKIP;

    int cnt = legacy_raw_samples(p, len);
    if (cnt < 0 || is_repeat(m, p, len, cnt)) return LEGACY_REPLY_SKIP;
    memcpy(m->last, p, (size_t)len);
    m->last_len = len;
    m->raw_known = true;
    return LEGACY_REPLY_TAKE;
}

void legacy_match_done(legacy_match_t *m, legacy_do_t what, bool answered)
{
    if (answered) return;
    m->unsure = true;
    if (what == LEGACY_DO_RAW && !m->raw_known) m->unsure_refusal = true;
}

bool legacy_match_ping(legacy_match_t *m, uint8_t status, int len)
{
    if (status == 0 ? len != PING_LEN : m->unsure_refusal) return false;
    m->unsure = m->unsure_refusal = false;
    m->ping_known = true;
    return true;
}

bool legacy_match_silence(legacy_match_t *m)
{
    if (m->ping_known) return false;
    m->unsure = m->unsure_refusal = false;
    return true;
}
