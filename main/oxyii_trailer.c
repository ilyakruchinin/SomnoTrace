/*
 * SomnoTrace - Wellue OxyII "Format A" trailer decoding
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

#include "oxyii_trailer.h"

#include <string.h>

static uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

void oxyii_trailer_build(uint8_t trailer[OXYII_TRAILER_BYTES],
                         uint32_t start_wall_s,
                         uint32_t sample_count,
                         uint8_t interval_s)
{
    if (!trailer) return;
    memset(trailer, 0, OXYII_TRAILER_BYTES);
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 0] = 0x48;
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 1] = 0x12;
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 2] = 0x5a;
    trailer[OXYII_TRAILER_MAGIC_OFFSET + 3] = 0xda;
    wr_u32_le(trailer + OXYII_TRAILER_TIMESTAMP_OFFSET, start_wall_s);
    wr_u32_le(trailer + OXYII_TRAILER_COUNT_OFFSET, sample_count);
    trailer[OXYII_TRAILER_INTERVAL_OFFSET] = interval_s;
    trailer[OXYII_TRAILER_INTERVAL_OFFSET + 1] = 0x01;
    trailer[OXYII_TRAILER_INTERVAL_OFFSET + 2] = 0x03;
}

bool oxyii_trailer_parse(const uint8_t *trailer, size_t len, oxyii_trailer_t *out)
{
    if (!trailer || !out || len < OXYII_TRAILER_BYTES) return false;

    const uint8_t *m = trailer + OXYII_TRAILER_MAGIC_OFFSET;
    if (m[0] != 0x48 || m[1] != 0x12 || m[2] != 0x5a || m[3] != 0xda)
        return false;

    oxyii_trailer_t t;
    t.start_wall_s = rd_u32_le(trailer + OXYII_TRAILER_TIMESTAMP_OFFSET);
    t.sample_count = rd_u32_le(trailer + OXYII_TRAILER_COUNT_OFFSET);
    t.interval_s = trailer[OXYII_TRAILER_INTERVAL_OFFSET];

    t.interval_valid = t.interval_s > 0 && t.interval_s <= OXYII_TRAILER_MAX_INTERVAL_S;
    t.period_us = t.interval_valid ? (uint32_t)t.interval_s * 1000000u : 1000000u;

    *out = t;
    return true;
}