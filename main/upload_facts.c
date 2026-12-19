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

#include "upload_facts.h"

#include <ctype.h>
#include <stddef.h>
#include <string.h>

static ps_mode_t mode_of(int platform, int m)
{
    if (platform == UPLOAD_FACTS_AS11) {
        switch (m) {               /* MODE_MAP in edf_summary.c */
        case 3:  return PS_MODE_CPAP;
        case 1: case 2: return PS_MODE_APAP;
        case 6: case 7: return PS_MODE_ASV;
        case 4: case 5: case 8: case 9: case 10: case 16: return PS_MODE_BILEVEL;
        default: return PS_MODE_UNKNOWN;
        }
    }
    if (platform == UPLOAD_FACTS_AS10) {
        switch (m) {
        case 0:  return PS_MODE_CPAP;
        case 1: case 11: return PS_MODE_APAP;   /* AutoSet, AutoSet for Her */
        case 3: case 4: case 5: case 6: return PS_MODE_BILEVEL;
        case 7: case 8: return PS_MODE_ASV;
        default: return PS_MODE_UNKNOWN;
        }
    }
    return PS_MODE_UNKNOWN;
}

/* Pressure digital value is cmH2O x 50. */
static int pressure(int16_t d) { return d >= 0 ? d * 2 : PS_SET_UNKNOWN; }

bool upload_facts_settings_from_str(int platform, const int16_t *v, ps_settings_t *out)
{
    ps_settings_clear(out);
    if (!v) return false;
    out->mode = mode_of(platform, v[UF_STR_MODE]);
    if (out->mode == PS_MODE_UNKNOWN) return false;
    int base = platform == UPLOAD_FACTS_AS11 ? 1 : 0;   /* enum offset */

    if (out->mode == PS_MODE_CPAP) {
        out->pressure_set = pressure(v[UF_STR_C_PRESS]);
    } else if (out->mode == PS_MODE_APAP) {
        bool her = platform == UPLOAD_FACTS_AS11 && v[UF_STR_MODE] == 2;
        out->pressure_min = pressure(v[her ? UF_STR_AFH_MIN : UF_STR_AS_MIN]);
        out->pressure_max = pressure(v[her ? UF_STR_AFH_MAX : UF_STR_AS_MAX]);
    }

    int epr_on = v[UF_STR_EPR_ENABLE];
    int level = v[UF_STR_EPR_LEVEL];
    if (epr_on == base) out->epr = 0;
    else if (epr_on == base + 1 && level >= 50 && level <= 150) out->epr = (level + 25) / 50;

    int ramp = v[UF_STR_RAMP_ENABLE];
    if (ramp == base) out->ramp_min = 0;
    else if (ramp == base + 2) out->ramp_min = PS_RAMP_AUTO;
    else if (ramp == base + 1 && v[UF_STR_RAMP_TIME] >= 0) out->ramp_min = v[UF_STR_RAMP_TIME];

    int mask = v[UF_STR_MASK] - (platform == UPLOAD_FACTS_AS11 ? 2 : 0);
    if (v[UF_STR_MASK] >= 0) {
        if (mask == 0) out->mask = PS_MASK_PILLOWS;
        else if (mask == 1) out->mask = PS_MASK_FULL_FACE;
        else if (mask == 2) out->mask = PS_MASK_NASAL;
    }
    return true;
}

/* Uppercase with spaces, '-' and '_' removed, so "AirSense 11 AutoSet"
 * becomes "AIRSENSE11AUTOSET". */
static void squash(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; in && *in && o + 1 < cap; in++) {
        if (*in == ' ' || *in == '-' || *in == '_') continue;
        out[o++] = (char)toupper((unsigned char)*in);
    }
    out[o] = '\0';
}

const char *upload_facts_cpap_family(int platform, const char *product_name)
{
    char p[48];
    squash(product_name, p, sizeof(p));
    if (platform == UPLOAD_FACTS_AS11 && strncmp(p, "AIRSENSE11", 10) == 0) return "airsense11";
    if (platform == UPLOAD_FACTS_AS10 && strncmp(p, "AIRSENSE10", 10) == 0) return "airsense10";
    if (platform == UPLOAD_FACTS_AS10 && strncmp(p, "AIRCURVE10", 10) == 0) return "aircurve10";
    return NULL;
}

const char *upload_facts_ring_family(const char *ble_name)
{
    static const char *const rings[] = { "O2RING", "S8AW", "SHQO2PRO", "OXYFIT", "CMRING" };
    char n[40];
    squash(ble_name, n, sizeof(n));
    for (size_t i = 0; i < sizeof(rings) / sizeof(rings[0]); i++)
        if (strncmp(n, rings[i], strlen(rings[i])) == 0) return "o2ring";
    return NULL;
}

const char *upload_facts_family_label(const char *family)
{
    static const char *const map[][2] = {
        { "airsense10", "AirSense 10" }, { "airsense11", "AirSense 11" },
        { "aircurve10", "AirCurve 10" }, { "o2ring", "O2Ring" },
    };
    for (size_t i = 0; family && i < sizeof(map) / sizeof(map[0]); i++)
        if (strcmp(family, map[i][0]) == 0) return map[i][1];
    return NULL;
}
