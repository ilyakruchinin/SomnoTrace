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

/* STR settings with a parent switch; the others are only in FIELDS. */
enum {
    STR_MODE = 5, STR_S_RISE_ENABLE = 29, STR_S_RISE = 30, STR_ST_RISE_ENABLE = 39,
    STR_ST_RISE = 40, STR_T_RISE_ENABLE = 48, STR_T_RISE = 49, STR_RAMP_ENABLE = 60,
    STR_RAMP_TIME = 61, STR_EPR_CLIN_ENABLE = 62, STR_EPR_ENABLE = 63, STR_EPR_LEVEL = 64,
    STR_HUM_ENABLE = 72, STR_HUM_LEVEL = 73, STR_TEMP = 75,
};

/* STR switches: 1 = off, 2 = on, 3 = auto. */
enum { SW_OFF = 1, SW_ON = 2, SW_AUTO = 3 };

/* Options by STR value (spec 0002 §4.3.4), each written out on its own. */
#define NONE PS_SET_UNKNOWN
#define OPTIONS 6
static const int8_t SWITCH[OPTIONS]   = { NONE, PS_OFF, PS_ON, PS_AUTO, NONE, NONE };
static const int8_t LEVEL[OPTIONS]    = { NONE, PS_VERY_LOW, PS_LOW, PS_MEDIUM, PS_HIGH, PS_VERY_HIGH };
static const int8_t EPR_TYPE[OPTIONS] = { NONE, PS_EPR_RAMP_ONLY, PS_EPR_FULL_TIME, NONE, NONE, NONE };
static const int8_t RESPONSE[OPTIONS] = { NONE, PS_RESPONSE_STANDARD, PS_RESPONSE_SOFT, NONE, NONE, NONE };
static const int8_t CLIMATE[OPTIONS]  = { NONE, PS_CLIMATE_AUTO, PS_CLIMATE_MANUAL, NONE, NONE, NONE };
static const int8_t MASK[OPTIONS]     = { NONE, NONE, PS_MASK_PILLOWS, PS_MASK_FULL_FACE, PS_MASK_NASAL, NONE };
static const int8_t FILTER[OPTIONS]   = { NONE, PS_FILTER_NO, PS_FILTER_YES, NONE, NONE, NONE };
static const int8_t VIEW[OPTIONS]     = { NONE, PS_VIEW_ADVANCED, PS_VIEW_SIMPLE, NONE, NONE, NONE };

/* Where each setting is, per mode.  Without options the STR value is twice as
 * coarse as ours: pressure and time x 50, breath rate x 5. */
#define EVERY PS_MODE_UNKNOWN
static const struct {
    uint8_t       mode, setting, str;
    const int8_t *options;
} FIELDS[] = {
    { PS_MODE_CPAP,     PS_SET_RAMP_PRESSURE, 6, NULL },
    { PS_MODE_CPAP,     PS_SET_PRESSURE, 7, NULL },
    { PS_MODE_APAP,     PS_SET_RAMP_PRESSURE, 8, NULL },
    { PS_MODE_APAP,     PS_SET_PRESSURE_MAX, 9, NULL },
    { PS_MODE_APAP,     PS_SET_PRESSURE_MIN, 10, NULL },
    { PS_MODE_APAP_HER, PS_SET_RAMP_PRESSURE, 11, NULL },
    { PS_MODE_APAP_HER, PS_SET_PRESSURE_MAX, 12, NULL },
    { PS_MODE_APAP_HER, PS_SET_PRESSURE_MIN, 13, NULL },
    { PS_MODE_VAUTO,    PS_SET_RAMP_PRESSURE, 14, NULL },
    { PS_MODE_VAUTO,    PS_SET_IPAP_MAX, 15, NULL },
    { PS_MODE_VAUTO,    PS_SET_EPAP_MIN, 16, NULL },
    { PS_MODE_VAUTO,    PS_SET_PS, 17, NULL },
    { PS_MODE_VAUTO,    PS_SET_TI_MAX, 18, NULL },
    { PS_MODE_VAUTO,    PS_SET_TI_MIN, 19, NULL },
    { PS_MODE_VAUTO,    PS_SET_TRIGGER, 20, LEVEL },
    { PS_MODE_VAUTO,    PS_SET_CYCLE, 21, LEVEL },
    { PS_MODE_S,        PS_SET_RAMP_PRESSURE, 22, NULL },
    { PS_MODE_S,        PS_SET_IPAP, 23, NULL },
    { PS_MODE_S,        PS_SET_EPAP, 24, NULL },
    { PS_MODE_S,        PS_SET_EASY_BREATHE, 25, SWITCH },
    { PS_MODE_S,        PS_SET_TI_MAX, 27, NULL },
    { PS_MODE_S,        PS_SET_TI_MIN, 28, NULL },
    { PS_MODE_S,        PS_SET_TRIGGER, 31, LEVEL },
    { PS_MODE_S,        PS_SET_CYCLE, 32, LEVEL },
    { PS_MODE_ST,       PS_SET_RAMP_PRESSURE, 33, NULL },
    { PS_MODE_ST,       PS_SET_IPAP, 34, NULL },
    { PS_MODE_ST,       PS_SET_EPAP, 35, NULL },
    { PS_MODE_ST,       PS_SET_RESP_RATE, 36, NULL },
    { PS_MODE_ST,       PS_SET_TI_MAX, 37, NULL },
    { PS_MODE_ST,       PS_SET_TI_MIN, 38, NULL },
    { PS_MODE_ST,       PS_SET_TRIGGER, 41, LEVEL },
    { PS_MODE_ST,       PS_SET_CYCLE, 42, LEVEL },
    { PS_MODE_T,        PS_SET_RAMP_PRESSURE, 43, NULL },
    { PS_MODE_T,        PS_SET_IPAP, 44, NULL },
    { PS_MODE_T,        PS_SET_EPAP, 45, NULL },
    { PS_MODE_T,        PS_SET_RESP_RATE, 46, NULL },
    { PS_MODE_T,        PS_SET_TI, 47, NULL },
    { PS_MODE_ASV,      PS_SET_RAMP_PRESSURE, 50, NULL },
    { PS_MODE_ASV,      PS_SET_EPAP, 51, NULL },
    { PS_MODE_ASV,      PS_SET_PS_MAX, 52, NULL },
    { PS_MODE_ASV,      PS_SET_PS_MIN, 53, NULL },
    { PS_MODE_ASVAUTO,  PS_SET_RAMP_PRESSURE, 54, NULL },
    { PS_MODE_ASVAUTO,  PS_SET_EPAP_MAX, 55, NULL },
    { PS_MODE_ASVAUTO,  PS_SET_EPAP_MIN, 56, NULL },
    { PS_MODE_ASVAUTO,  PS_SET_PS_MAX, 57, NULL },
    { PS_MODE_ASVAUTO,  PS_SET_PS_MIN, 58, NULL },
    { EVERY,            PS_SET_RESPONSE, 59, RESPONSE },
    { EVERY,            PS_SET_EPR_TYPE, 65, EPR_TYPE },
    { EVERY,            PS_SET_SMART_START, 66, SWITCH },
    { EVERY,            PS_SET_PATIENT_VIEW, 67, VIEW },
    { EVERY,            PS_SET_AB_FILTER, 68, FILTER },
    { EVERY,            PS_SET_MASK, 69, MASK },
    { EVERY,            PS_SET_CLIMATE, 71, CLIMATE },
    { EVERY,            PS_SET_TUBE_TEMP_MODE, 74, SWITCH },
};

static ps_mode_t mode_of(int m)
{
    switch (m) {                   /* MODE_MAP in edf_summary.c */
    case 1:  return PS_MODE_APAP;
    case 2:  return PS_MODE_APAP_HER;
    case 3:  return PS_MODE_CPAP;
    case 4:  return PS_MODE_S;
    case 5:  return PS_MODE_IVAPS;
    case 6:  return PS_MODE_ASV;
    case 7:  return PS_MODE_ASVAUTO;
    case 8:  return PS_MODE_VAUTO;
    case 9:  return PS_MODE_PAC;
    case 10: return PS_MODE_ST;
    case 16: return PS_MODE_T;
    default: return PS_MODE_UNKNOWN;
    }
}

/* Off is 0.  On is the level when it is at least `min`: anything lower would
 * read as off or is not a real level, so it stays unknown. */
static int switched(int enable, int level, int min)
{
    if (enable == SW_OFF) return 0;
    return enable == SW_ON && level >= min ? level : PS_SET_UNKNOWN;
}

bool upload_facts_settings_from_str(const int16_t *v, ps_settings_t *out)
{
    ps_settings_clear(out);
    if (!v) return false;
    out->mode = mode_of(v[STR_MODE]);
    if (out->mode == PS_MODE_UNKNOWN) return false;

    for (size_t i = 0; i < sizeof(FIELDS) / sizeof(FIELDS[0]); i++) {
        if (FIELDS[i].mode != EVERY && FIELDS[i].mode != out->mode) continue;
        int d = v[FIELDS[i].str];
        if (d < 0) continue;
        if (!FIELDS[i].options) out->v[FIELDS[i].setting] = d * 2;
        else if (d < OPTIONS) out->v[FIELDS[i].setting] = FIELDS[i].options[d];
    }

    /* Rise time under 100 ms is not a real one (the machine's range is 150-900). */
    if (out->mode == PS_MODE_S)
        out->v[PS_SET_RISE_MS] = switched(v[STR_S_RISE_ENABLE], v[STR_S_RISE], 100);
    else if (out->mode == PS_MODE_ST)
        out->v[PS_SET_RISE_MS] = switched(v[STR_ST_RISE_ENABLE], v[STR_ST_RISE], 100);
    else if (out->mode == PS_MODE_T)
        out->v[PS_SET_RISE_MS] = switched(v[STR_T_RISE_ENABLE], v[STR_T_RISE], 100);
    out->v[PS_SET_HUMIDITY] = switched(v[STR_HUM_ENABLE], v[STR_HUM_LEVEL], 1);

    /* EPR needs both of the machine's switches. */
    int level = v[STR_EPR_LEVEL];
    level = level >= 50 && level <= 150 ? (level + 25) / 50 : PS_SET_UNKNOWN;
    out->v[PS_SET_EPR] = v[STR_EPR_CLIN_ENABLE] == SW_OFF ? 0 : switched(v[STR_EPR_ENABLE], level, 1);
    out->v[PS_SET_RAMP_MIN] = v[STR_RAMP_ENABLE] == SW_AUTO ? PS_RAMP_AUTO
                              : switched(v[STR_RAMP_ENABLE], v[STR_RAMP_TIME], 1);

    /* The machine keeps old values behind a switched-off parent. */
    if (out->v[PS_SET_EPR] <= 0) out->v[PS_SET_EPR_TYPE] = PS_SET_UNKNOWN;
    if (out->v[PS_SET_RAMP_MIN] == 0 || out->v[PS_SET_RAMP_MIN] == PS_SET_UNKNOWN)
        out->v[PS_SET_RAMP_PRESSURE] = PS_SET_UNKNOWN;
    if (out->v[PS_SET_TUBE_TEMP_MODE] == PS_ON) out->v[PS_SET_TUBE_TEMP] = v[STR_TEMP];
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
    if (platform == UPLOAD_FACTS_AS11 && strncmp(p, "AIRCURVE11", 10) == 0) return "aircurve11";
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
        { "aircurve10", "AirCurve 10" }, { "aircurve11", "AirCurve 11" },
        { "o2ring", "O2Ring" },
    };
    for (size_t i = 0; family && i < sizeof(map) / sizeof(map[0]); i++)
        if (strcmp(family, map[i][0]) == 0) return map[i][1];
    return NULL;
}
