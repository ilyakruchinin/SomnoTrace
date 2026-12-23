/*
 * SomnoTrace - Host tests: machine codes (hw-v1 vectors), settings/2 and families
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

/* Machine and ring identity against spec/test-vectors/hw-v1.json (shared
 * with the server and the reference CLI), settings/2 byte for byte against
 * spec/test-vectors/settings-v2.json (shared with the server), the mapping
 * from STR values in every mode, and catalog families. */

#include "edf_data_dict.h"
#include "projects_core.h"
#include "upload_facts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #c); } } while (0)

static cJSON *load_vectors(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    static char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return cJSON_Parse(buf);
}

static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void test_vectors(void)
{
    cJSON *doc = load_vectors("spec/test-vectors/hw-v1.json");
    CHECK(doc != NULL);
    if (!doc) return;
    CHECK(strcmp(str(doc, "schema"), "hw-v1") == 0);

    /* Every key the server derives decodes to 32 bytes; re-pairing to the
     * same account returns the same key, another account a different one. */
    const cJSON *keys = cJSON_GetObjectItemCaseSensitive(doc, "keys");
    uint8_t k[4][PS_HW_KEY_LEN];
    int nk = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, keys) {
        CHECK(nk < 4 && ps_b64url_decode(str(e, "hw_key"), k[nk], PS_HW_KEY_LEN));
        nk++;
    }
    CHECK(nk == 4);
    CHECK(memcmp(k[0], k[1], PS_HW_KEY_LEN) == 0);   /* account A, re-paired */
    CHECK(memcmp(k[0], k[2], PS_HW_KEY_LEN) != 0);   /* account B */
    CHECK(memcmp(k[0], k[3], PS_HW_KEY_LEN) != 0);   /* key version 2 */

    int n = 0, rejected = 0;
    cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(doc, "ids")) {
        uint8_t key[PS_HW_KEY_LEN];
        CHECK(ps_b64url_decode(str(e, "hw_key"), key, sizeof(key)));
        int v = cJSON_GetObjectItemCaseSensitive(e, "hw_key_v")->valueint;
        const char *serial = str(e, "serial"), *norm = str(e, "normalised"), *hw = str(e, "hw");
        char gotn[PS_SERIAL_MAX + 1], goth[PS_ID_LEN + 1];
        bool okn = ps_serial_normalise(serial, gotn, sizeof(gotn));
        bool okh = ps_hw_id(key, v, str(e, "kind"), serial, goth, sizeof(goth));
        if (norm) {
            CHECK(okn && strcmp(gotn, norm) == 0);
            CHECK(okh && strcmp(goth, hw) == 0);
            if (!okh || strcmp(goth, hw) != 0)
                fprintf(stderr, "  case: %s\n", str(e, "case"));
        } else {
            CHECK(!okn && !okh && goth[0] == '\0');
            rejected++;
        }
        n++;
    }
    CHECK(n >= 13 && rejected >= 5);
    cJSON_Delete(doc);
}

static void test_identity_edges(void)
{
    uint8_t key[PS_HW_KEY_LEN] = {0};
    char hw[PS_ID_LEN + 1], code[PS_CODE_SHOW + 1];
    CHECK(!ps_hw_id(key, 1, "ox", "23161234567", hw, sizeof(hw)));     /* kind is ring */
    CHECK(!ps_hw_id(key, 0, "cpap", "23161234567", hw, sizeof(hw)));   /* no key version */
    CHECK(!ps_hw_id(key, 1, "cpap", NULL, hw, sizeof(hw)));
    CHECK(!ps_hw_id(key, 1, "cpap", "23161234567", hw, 10));           /* buffer */
    char long_sn[80];
    memset(long_sn, '7', sizeof(long_sn) - 1);
    long_sn[sizeof(long_sn) - 1] = '\0';
    CHECK(!ps_hw_id(key, 1, "cpap", long_sn, hw, sizeof(hw)));         /* over 48 */
    CHECK(ps_hw_id(key, 1, "cpap", "23161234567", hw, sizeof(hw)) && ps_is_id(hw));
    ps_display_code("wwbuyaeqhiynqt5a7bncvu5uy6", code, sizeof(code));
    CHECK(strcmp(code, "WWBU") == 0);
    ps_display_code("not an id", code, sizeof(code));
    CHECK(code[0] == '\0');

    uint8_t out[32];
    CHECK(!ps_b64url_decode("cZuR8vdKvLJfE2WcCvQahehZxan4JVCs2_azjGirGi", out, 32));  /* short */
    CHECK(!ps_b64url_decode("cZuR8vdKvLJfE2WcCvQahehZxan4JVCs2+azjGirGiE", out, 32)); /* '+' */
    CHECK(ps_b64url_decode("cZuR8vdKvLJfE2WcCvQahehZxan4JVCs2_azjGirGiE=", out, 32)); /* padded */
}

/* STR values are set by signal name, so a wrong index in the mapping fails. */
static int16_t V[UPLOAD_FACTS_STR_COUNT];

static void blank(void) { memset(V, 0xFF, sizeof(V)); }

static void set(const char *label, int digital)
{
    for (int i = 0; i < UPLOAD_FACTS_STR_COUNT; i++) {
        if (strcmp(g_str_signals[i].label, label) != 0) continue;
        V[i] = (int16_t)digital;
        return;
    }
    CHECK(!"known STR signal");
}

typedef struct { const char *label; int digital; } str_t;
#define END { NULL, 0 }

/* The comfort and equipment settings most examples share. */
static const str_t COMMON[] = {
    { "S.RampEnable", 2 }, { "S.RampTime", 20 }, { "S.HumEnable", 2 }, { "S.HumLevel", 4 },
    { "S.ClimateControl", 2 }, { "S.TempEnable", 2 }, { "S.Temp", 270 }, { "S.Mask", 4 },
    { "S.SmartStart", 2 }, { "S.ABFilter", 1 }, { "S.PtAccess", 1 }, END
};

static void apply(const str_t *t)
{
    for (; t->label; t++) set(t->label, t->digital);
}

/* Each shared example from the STR values of a machine set that way.  `exact`
 * replaces the values an example puts between two STR steps (0.02 cmH2O or s). */
static const struct {
    const char *name;
    bool        common;
    str_t       str[24];
    struct { ps_setting_t setting; int value; } exact[7];
} EXAMPLES[] = {
    { "cpap", true, { { "Mode", 3 }, { "S.C.Press", 462 }, { "S.C.StartPress", 200 },
        { "S.EPR.ClinEnable", 2 }, { "S.EPR.EPREnable", 2 }, { "S.EPR.Level", 100 },
        { "S.EPR.EPRType", 2 }, { "S.RampEnable", 3 }, { "S.AS.Comfort", 2 } },
      { { PS_SET_PRESSURE, 925 } } },
    /* Everything off, with the old values the machine keeps. */
    { "cpap_everything_off", true, { { "Mode", 3 }, { "S.C.Press", 500 }, { "S.C.StartPress", 200 },
        { "S.EPR.ClinEnable", 2 }, { "S.EPR.EPREnable", 1 }, { "S.EPR.Level", 100 },
        { "S.EPR.EPRType", 2 }, { "S.RampEnable", 1 }, { "S.HumEnable", 1 },
        { "S.ClimateControl", 1 }, { "S.TempEnable", 1 }, { "S.SmartStart", 1 } } },
    { "apap", true, { { "Mode", 1 }, { "S.A.MinPress", 350 }, { "S.A.MaxPress", 600 },
        { "S.A.StartPress", 200 }, { "S.EPR.ClinEnable", 2 }, { "S.EPR.EPREnable", 2 },
        { "S.EPR.Level", 150 }, { "S.EPR.EPRType", 1 }, { "S.AS.Comfort", 2 },
        { "S.ClimateControl", 1 }, { "S.TempEnable", 3 }, { "S.Mask", 2 } } },
    { "apap_her", true, { { "Mode", 2 }, { "S.AFH.MinPress", 250 }, { "S.AFH.MaxPress", 1000 },
        { "S.AFH.StartPress", 200 }, { "S.EPR.ClinEnable", 2 }, { "S.EPR.EPREnable", 2 },
        { "S.EPR.Level", 50 }, { "S.EPR.EPRType", 2 }, { "S.AS.Comfort", 2 },
        { "S.ClimateControl", 1 }, { "S.Temp", 156 }, { "S.Mask", 3 } } },
    { "s_largest", true, { { "Mode", 4 }, { "S.S.IPAP", 662 }, { "S.S.EPAP", 512 },
        { "S.S.TiMin", 12 }, { "S.S.TiMax", 102 }, { "S.S.RiseEnable", 2 }, { "S.S.RiseTime", 300 },
        { "S.S.Trigger", 5 }, { "S.S.Cycle", 5 }, { "S.S.EasyBreathe", 1 }, { "S.S.StartPress", 512 },
        { "S.RampTime", 45 }, { "S.Temp", 267 }, { "S.Mask", 3 }, { "S.SmartStart", 1 },
        { "S.ABFilter", 2 } },
      { { PS_SET_IPAP, 1325 }, { PS_SET_EPAP, 1025 }, { PS_SET_TI_MIN, 25 }, { PS_SET_TI_MAX, 205 },
        { PS_SET_RAMP_PRESSURE, 1025 } } },
    { "st", true, { { "Mode", 10 }, { "S.ST.IPAP", 750 }, { "S.ST.EPAP", 400 },
        { "S.ST.RespRate", 250 }, { "S.ST.TiMin", 15 }, { "S.ST.TiMax", 100 },
        { "S.ST.RiseEnable", 2 }, { "S.ST.RiseTime", 150 }, { "S.ST.Trigger", 3 },
        { "S.ST.Cycle", 2 }, { "S.ST.StartPress", 200 } } },
    { "t", true, { { "Mode", 16 }, { "S.T.IPAP", 800 }, { "S.T.EPAP", 300 }, { "S.T.RespRate", 75 },
        { "S.T.Ti", 60 }, { "S.T.RiseEnable", 1 }, { "S.T.RiseTime", 300 },
        { "S.T.StartPress", 200 } } },
    { "vauto", true, { { "Mode", 8 }, { "S.VA.MaxIPAP", 800 }, { "S.VA.MinEPAP", 300 },
        { "S.VA.PS", 200 }, { "S.VA.TiMin", 15 }, { "S.VA.TiMax", 100 }, { "S.VA.Trigger", 4 },
        { "S.VA.Cycle", 1 }, { "S.VA.StartPress", 200 } } },
    { "asv", true, { { "Mode", 6 }, { "S.AV.EPAP", 250 }, { "S.AV.MinPS", 150 },
        { "S.AV.MaxPS", 750 }, { "S.AV.StartPress", 200 } } },
    { "asvauto", true, { { "Mode", 7 }, { "S.AA.MinEPAP", 200 }, { "S.AA.MaxEPAP", 750 },
        { "S.AA.MinPS", 150 }, { "S.AA.MaxPS", 750 }, { "S.AA.StartPress", 200 },
        { "S.PtAccess", 2 } } },
    { "ivaps_comfort_and_equipment_only", true, { { "Mode", 5 } } },
    { "pac_comfort_and_equipment_only", true, { { "Mode", 9 } } },
    { "only_the_mode_is_known", false, { { "Mode", 1 } } },
};

static void test_settings_examples(void)
{
    cJSON *doc = load_vectors("spec/test-vectors/settings-v2.json");
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(doc, "examples");
    size_t n = sizeof(EXAMPLES) / sizeof(EXAMPLES[0]), largest = 0;
    CHECK(cJSON_GetArraySize(list) == (int)n);
    for (size_t i = 0; i < n && (int)i < cJSON_GetArraySize(list); i++) {
        const cJSON *e = cJSON_GetArrayItem(list, (int)i);
        const char *want = str(e, "file");
        CHECK(strcmp(str(e, "name"), EXAMPLES[i].name) == 0);
        blank();
        /* Every mode's own values are on the machine at once: fill the pressures
         * of the other modes too, so reading the wrong block shows. */
        for (int k = 6; EXAMPLES[i].common && k <= 58; k++) V[k] = 1;
        if (EXAMPLES[i].common) apply(COMMON);
        apply(EXAMPLES[i].str);
        ps_settings_t s;
        CHECK(upload_facts_settings_from_str(V, &s));
        for (size_t k = 0; k < 7 && EXAMPLES[i].exact[k].value; k++) {
            int off = s.v[EXAMPLES[i].exact[k].setting] - EXAMPLES[i].exact[k].value;
            CHECK(off == 0 || off == -1);
            s.v[EXAMPLES[i].exact[k].setting] = EXAMPLES[i].exact[k].value;
        }
        char buf[PS_SETTINGS_JSON_CAP];
        size_t len = ps_settings_json(&s, buf, sizeof(buf));
        bool same = len == strlen(want) && strcmp(buf, want) == 0;
        CHECK(same);
        if (!same) fprintf(stderr, "  %s\n  got  %s\n  want %s\n", EXAMPLES[i].name, buf, want);
        if (len > largest) largest = len;
    }
    CHECK(largest > 0 && largest < PS_SETTINGS_JSON_CAP / 2);
    cJSON_Delete(doc);
}

static const int MODES[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 16 };

/* The largest file of every mode fits, one byte less writes nothing. */
static void test_settings_buffer(void)
{
    for (int m = PS_MODE_CPAP; m < PS_MODE_COUNT; m++) {
        size_t largest = 0;
        char buf[PS_SETTINGS_JSON_CAP];
        ps_settings_t s = { .mode = (ps_mode_t)m };
        /* Per setting, the value with the longest text. */
        for (int k = 0; k < PS_SET_COUNT; k++) {
            size_t best = 0;
            int pick = PS_SET_UNKNOWN;
            for (int v = PS_RAMP_AUTO; v <= 3000; v++) {
                ps_settings_t one;
                ps_settings_clear(&one);
                one.mode = s.mode;
                one.v[k] = v;
                size_t len = ps_settings_json(&one, buf, sizeof(buf));
                if (len > best) { best = len; pick = v; }
            }
            s.v[k] = pick;
        }
        largest = ps_settings_json(&s, buf, sizeof(buf));
        CHECK(largest > 0 && largest < PS_SETTINGS_JSON_CAP);
        CHECK(ps_settings_json(&s, buf, largest + 1) == largest);
        CHECK(ps_settings_json(&s, buf, largest) == 0 && buf[0] == '\0');
    }
    ps_settings_t s;
    char buf[64];
    ps_settings_clear(&s);
    CHECK(ps_settings_json(&s, buf, sizeof(buf)) == 0);   /* mode required */
    CHECK(ps_settings_json(NULL, buf, sizeof(buf)) == 0);
}

/* One setting on its own, out of bounds or in the wrong mode. */
static bool written(ps_mode_t mode, ps_setting_t k, int v, const char *want)
{
    ps_settings_t s;
    char buf[PS_SETTINGS_JSON_CAP];
    ps_settings_clear(&s);
    s.mode = mode;
    s.v[k] = v;
    ps_settings_json(&s, buf, sizeof(buf));
    return want ? strstr(buf, want) != NULL : strchr(strstr(buf, "\"mode\""), ',') == NULL;
}

static void test_settings_bounds(void)
{
    CHECK(written(PS_MODE_CPAP, PS_SET_PRESSURE, 0, "\"pressure\":0.0}"));
    CHECK(written(PS_MODE_CPAP, PS_SET_PRESSURE, 3000, "\"pressure\":30.0}"));
    CHECK(written(PS_MODE_CPAP, PS_SET_PRESSURE, 1050, "\"pressure\":10.5}"));
    CHECK(written(PS_MODE_CPAP, PS_SET_PRESSURE, 1002, "\"pressure\":10.02}"));
    CHECK(written(PS_MODE_CPAP, PS_SET_PRESSURE, 3002, NULL));
    CHECK(written(PS_MODE_APAP, PS_SET_PRESSURE, 1000, NULL));
    CHECK(written(PS_MODE_ST, PS_SET_RESP_RATE, 500, "\"resp_rate\":50.0}"));
    CHECK(written(PS_MODE_ST, PS_SET_RESP_RATE, 502, NULL));
    CHECK(written(PS_MODE_T, PS_SET_TI, 400, "\"ti\":4.0}") && written(PS_MODE_T, PS_SET_TI, 402, NULL));
    CHECK(written(PS_MODE_S, PS_SET_RISE_MS, 2001, NULL));
    CHECK(written(PS_MODE_CPAP, PS_SET_TUBE_TEMP, 310, "\"tube_temp\":31.0}"));
    CHECK(written(PS_MODE_CPAP, PS_SET_TUBE_TEMP, 149, NULL) &&
          written(PS_MODE_CPAP, PS_SET_TUBE_TEMP, 311, NULL));
    CHECK(written(PS_MODE_CPAP, PS_SET_EPR, 4, NULL) && written(PS_MODE_S, PS_SET_EPR, 2, NULL));
    CHECK(written(PS_MODE_CPAP, PS_SET_RAMP_MIN, 61, NULL));
    CHECK(written(PS_MODE_CPAP, PS_SET_HUMIDITY, 9, NULL));
    CHECK(written(PS_MODE_CPAP, PS_SET_MASK, 3, NULL) && written(PS_MODE_CPAP, PS_SET_MASK, 5, NULL));
    CHECK(written(PS_MODE_APAP_HER, PS_SET_RESPONSE, PS_RESPONSE_SOFT, NULL));
    CHECK(written(PS_MODE_IVAPS, PS_SET_RAMP_PRESSURE, 400, NULL));
}

/* Every option, by the machine's own number. */
static void test_str_options(void)
{
    static const struct { int mode; const char *label; int first; const char *want[5]; } o[] = {
        { 8,  "S.VA.Trigger",     1, { "very_low", "low", "medium", "high", "very_high" } },
        { 8,  "S.VA.Cycle",       1, { "very_low", "low", "medium", "high", "very_high" } },
        { 4,  "S.S.Trigger",      1, { "very_low", "low", "medium", "high", "very_high" } },
        { 4,  "S.S.Cycle",        1, { "very_low", "low", "medium", "high", "very_high" } },
        { 10, "S.ST.Trigger",     1, { "very_low", "low", "medium", "high", "very_high" } },
        { 10, "S.ST.Cycle",       1, { "very_low", "low", "medium", "high", "very_high" } },
        { 4,  "S.S.EasyBreathe",  1, { "off", "on" } },
        { 1,  "S.AS.Comfort",     1, { "standard", "soft" } },
        { 3,  "S.SmartStart",     1, { "off", "on" } },
        { 3,  "S.PtAccess",       1, { "advanced", "simple" } },
        { 3,  "S.ABFilter",       1, { "no", "yes" } },
        { 3,  "S.Mask",           2, { "pillows", "full_face", "nasal" } },   /* 5 = pediatric */
        { 3,  "S.ClimateControl", 1, { "auto", "manual" } },
        { 3,  "S.TempEnable",     1, { "off", "on", "auto" } },
    };
    for (size_t i = 0; i < sizeof(o) / sizeof(o[0]); i++) {
        for (int d = -1; d <= 17; d++) {
            ps_settings_t s;
            char buf[PS_SETTINGS_JSON_CAP], want[40] = "";
            blank();
            set("Mode", o[i].mode);
            set(o[i].label, d);
            CHECK(upload_facts_settings_from_str(V, &s));
            ps_settings_json(&s, buf, sizeof(buf));
            int k = d - o[i].first;
            if (k >= 0 && k < 5 && o[i].want[k])
                snprintf(want, sizeof(want), "\":\"%s\"}", o[i].want[k]);
            bool ok = want[0] ? strstr(buf, want) != NULL
                              : strchr(strstr(buf, "\"mode\""), ',') == NULL;
            CHECK(ok);
            if (!ok) fprintf(stderr, "  %s=%d: %s\n", o[i].label, d, buf);
        }
    }
}

static int mapped(ps_setting_t k)
{
    ps_settings_t s;
    CHECK(upload_facts_settings_from_str(V, &s));
    return s.v[k];
}

static void test_str_switches(void)
{
    ps_settings_t s;
    blank();
    CHECK(!upload_facts_settings_from_str(V, &s));          /* no mode, no file */
    CHECK(!upload_facts_settings_from_str(NULL, &s));
    for (int m = 0; m <= 17; m++) {
        bool known = false;
        for (size_t i = 0; i < sizeof(MODES) / sizeof(MODES[0]); i++) known |= MODES[i] == m;
        set("Mode", m);
        CHECK(upload_facts_settings_from_str(V, &s) == known);
    }

    /* EPR: both switches; unknown differs from off. */
    set("Mode", 3);
    CHECK(mapped(PS_SET_EPR) == PS_SET_UNKNOWN);
    set("S.EPR.Level", 100);
    set("S.EPR.EPRType", 2);
    CHECK(mapped(PS_SET_EPR) == PS_SET_UNKNOWN && mapped(PS_SET_EPR_TYPE) == PS_SET_UNKNOWN);
    set("S.EPR.EPREnable", 2);
    CHECK(mapped(PS_SET_EPR) == 2 && mapped(PS_SET_EPR_TYPE) == PS_EPR_FULL_TIME);
    set("S.EPR.ClinEnable", 1);
    CHECK(mapped(PS_SET_EPR) == 0 && mapped(PS_SET_EPR_TYPE) == PS_SET_UNKNOWN);
    set("S.EPR.ClinEnable", 2);
    CHECK(mapped(PS_SET_EPR) == 2);
    set("S.EPR.EPRType", 1);
    CHECK(mapped(PS_SET_EPR_TYPE) == PS_EPR_RAMP_ONLY);
    set("S.EPR.EPREnable", 1);
    CHECK(mapped(PS_SET_EPR) == 0 && mapped(PS_SET_EPR_TYPE) == PS_SET_UNKNOWN);
    set("S.EPR.EPREnable", 2);
    set("S.EPR.Level", -1);                                 /* on, level unknown */
    CHECK(mapped(PS_SET_EPR) == PS_SET_UNKNOWN);

    /* Ramp: time, auto, off with its pressure left behind. */
    set("S.C.StartPress", 200);
    CHECK(mapped(PS_SET_RAMP_MIN) == PS_SET_UNKNOWN && mapped(PS_SET_RAMP_PRESSURE) == PS_SET_UNKNOWN);
    set("S.RampEnable", 2);
    set("S.RampTime", 25);
    CHECK(mapped(PS_SET_RAMP_MIN) == 25 && mapped(PS_SET_RAMP_PRESSURE) == 400);
    set("S.RampTime", 0);                                   /* on is never written as off */
    CHECK(mapped(PS_SET_RAMP_MIN) == PS_SET_UNKNOWN);
    set("S.RampEnable", 3);
    CHECK(mapped(PS_SET_RAMP_MIN) == PS_RAMP_AUTO && mapped(PS_SET_RAMP_PRESSURE) == 400);
    set("S.RampEnable", 1);
    CHECK(mapped(PS_SET_RAMP_MIN) == 0 && mapped(PS_SET_RAMP_PRESSURE) == PS_SET_UNKNOWN);

    /* Humidifier. */
    set("S.HumLevel", 4);
    CHECK(mapped(PS_SET_HUMIDITY) == PS_SET_UNKNOWN);
    set("S.HumEnable", 1);
    CHECK(mapped(PS_SET_HUMIDITY) == 0);
    set("S.HumEnable", 2);
    CHECK(mapped(PS_SET_HUMIDITY) == 4);

    /* Tube temperature only when the tube is on, whatever the climate setting. */
    set("S.ClimateControl", 1);
    set("S.Temp", 156);
    static const int want[] = { PS_SET_UNKNOWN, PS_SET_UNKNOWN, 156, PS_SET_UNKNOWN };
    for (int d = 1; d <= 3; d++) {
        set("S.TempEnable", d);
        CHECK(mapped(PS_SET_TUBE_TEMP) == want[d]);
    }

    /* Rise time in each mode that has it: off, on, on with an unusable value. */
    static const struct { int mode; const char *enable, *time; } rise[] = {
        { 4, "S.S.RiseEnable", "S.S.RiseTime" }, { 10, "S.ST.RiseEnable", "S.ST.RiseTime" },
        { 16, "S.T.RiseEnable", "S.T.RiseTime" },
    };
    for (int i = 0; i < 3; i++) {
        blank();
        set("Mode", rise[i].mode);
        set(rise[i].time, 300);
        CHECK(mapped(PS_SET_RISE_MS) == PS_SET_UNKNOWN);
        set(rise[i].enable, 1);
        CHECK(mapped(PS_SET_RISE_MS) == 0);
        set(rise[i].enable, 2);
        CHECK(mapped(PS_SET_RISE_MS) == 300);
        set(rise[i].time, 0);
        CHECK(mapped(PS_SET_RISE_MS) == PS_SET_UNKNOWN);
        set(rise[i].time, 99);
        CHECK(mapped(PS_SET_RISE_MS) == PS_SET_UNKNOWN);
    }
}

static void test_families(void)
{
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirSense 11 AutoSet"), "airsense11") == 0);
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS10, "AirSense_10_AutoSet"), "airsense10") == 0);
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS10, "AirCurve 10 VAuto"), "aircurve10") == 0);
    CHECK(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirSense 10 AutoSet") == NULL);  /* disagree */
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirCurve 11 VAuto"), "aircurve11") == 0);
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirCurve_11_ASV"), "aircurve11") == 0);
    CHECK(upload_facts_cpap_family(UPLOAD_FACTS_AS10, "AirCurve 11 VAuto") == NULL);   /* disagree */
    CHECK(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "Lumis 150 VPAP") == NULL);      /* not in catalog */
    CHECK(upload_facts_cpap_family(UPLOAD_FACTS_AS11, NULL) == NULL);                  /* no product */
    CHECK(upload_facts_cpap_family(0, "AirSense 11") == NULL);

    CHECK(strcmp(upload_facts_ring_family("O2Ring 1234"), "o2ring") == 0);
    CHECK(strcmp(upload_facts_ring_family("S8-AW 0042"), "o2ring") == 0);
    CHECK(strcmp(upload_facts_ring_family("SHQO2Pro 0897"), "o2ring") == 0);
    CHECK(upload_facts_ring_family("Checkme O2 Max 5678") == NULL);
    CHECK(upload_facts_ring_family("KidsO2 1111") == NULL);
    CHECK(upload_facts_ring_family("") == NULL);
    CHECK(upload_facts_ring_family(NULL) == NULL);

    CHECK(strcmp(upload_facts_family_label("airsense11"), "AirSense 11") == 0);
    CHECK(strcmp(upload_facts_family_label("aircurve11"), "AirCurve 11") == 0);
    CHECK(upload_facts_family_label("ppg_ring") == NULL);
}

int main(void)
{
    test_vectors();
    test_identity_edges();
    test_settings_examples();
    test_settings_buffer();
    test_settings_bounds();
    test_str_options();
    test_str_switches();
    test_families();
    printf("upload_facts_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
