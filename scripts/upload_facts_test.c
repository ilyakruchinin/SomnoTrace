/*
 * SomnoTrace - Host tests: machine codes (hw-v1 vectors), settings/1 and families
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
 * with the server and the reference CLI), settings/1 byte-exact output, the
 * STR-to-settings mapping for both platforms, and catalog families. */

#include "projects_core.h"
#include "upload_facts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #c); } } while (0)

static cJSON *load_vectors(void)
{
    FILE *f = fopen("spec/test-vectors/hw-v1.json", "rb");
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
    cJSON *doc = load_vectors();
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

static void expect_json(const ps_settings_t *s, const char *want)
{
    char buf[512];
    size_t n = ps_settings_json(s, buf, sizeof(buf));
    CHECK(n == strlen(want) && strcmp(buf, want) == 0);
    if (strcmp(buf, want) != 0) fprintf(stderr, "  got  %s\n  want %s\n", buf, want);
}

static void test_settings_json(void)
{
    ps_settings_t s;
    ps_settings_clear(&s);
    char buf[512];
    CHECK(ps_settings_json(&s, buf, sizeof(buf)) == 0);   /* mode required */

    /* Fixed input, byte for byte (keys in spec order, compact). */
    s.mode = PS_MODE_APAP;
    s.pressure_min = 700;
    s.pressure_max = 1200;
    s.epr = 2;
    s.ramp_min = 15;
    s.mask = PS_MASK_NASAL;
    expect_json(&s, "{\"schema\":\"settings/1\",\"mode\":\"apap\",\"pressure_set\":null,"
                    "\"pressure_min\":7.0,\"pressure_max\":12.0,\"epr\":2,\"ramp_min\":15,\"mask\":\"nasal\"}");
    CHECK(ps_settings_json(&s, buf, 40) == 0);            /* too small: nothing */

    /* CPAP: only the set pressure; two decimals at most. */
    s.mode = PS_MODE_CPAP;
    s.pressure_set = 925;
    s.epr = 0;
    s.ramp_min = PS_RAMP_AUTO;
    s.mask = PS_MASK_FULL_FACE;
    expect_json(&s, "{\"schema\":\"settings/1\",\"mode\":\"cpap\",\"pressure_set\":9.25,"
                    "\"pressure_min\":null,\"pressure_max\":null,\"epr\":0,\"ramp_min\":\"auto\",\"mask\":\"full_face\"}");
    s.pressure_set = 1050;
    s.ramp_min = 0;
    s.mask = PS_MASK_PILLOWS;
    expect_json(&s, "{\"schema\":\"settings/1\",\"mode\":\"cpap\",\"pressure_set\":10.5,"
                    "\"pressure_min\":null,\"pressure_max\":null,\"epr\":0,\"ramp_min\":0,\"mask\":\"pillows\"}");

    /* Bilevel and ASV: mode only for pressures. */
    s.mode = PS_MODE_BILEVEL;
    expect_json(&s, "{\"schema\":\"settings/1\",\"mode\":\"bilevel\",\"pressure_set\":null,"
                    "\"pressure_min\":null,\"pressure_max\":null,\"epr\":0,\"ramp_min\":0,\"mask\":\"pillows\"}");
    s.mode = PS_MODE_ASV;
    s.epr = PS_SET_UNKNOWN;
    s.ramp_min = PS_SET_UNKNOWN;
    s.mask = PS_MASK_UNKNOWN;
    expect_json(&s, "{\"schema\":\"settings/1\",\"mode\":\"asv\",\"pressure_set\":null,"
                    "\"pressure_min\":null,\"pressure_max\":null,\"epr\":null,\"ramp_min\":null,\"mask\":null}");

    /* Out of bounds is unknown, never clamped. */
    s.mode = PS_MODE_APAP;
    s.pressure_min = 3100;
    s.pressure_max = -5;
    s.epr = 4;
    s.ramp_min = 61;
    expect_json(&s, "{\"schema\":\"settings/1\",\"mode\":\"apap\",\"pressure_set\":null,"
                    "\"pressure_min\":null,\"pressure_max\":null,\"epr\":null,\"ramp_min\":null,\"mask\":null}");
}

static void blank(int16_t *v) { for (int i = 0; i < UF_STR_SETTINGS_END; i++) v[i] = -1; }

static void test_str_mapping(void)
{
    int16_t v[UF_STR_SETTINGS_END];
    ps_settings_t s;
    char buf[512];

    /* Missing resolver result: no mode, no file. */
    blank(v);
    CHECK(!upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s));
    CHECK(!upload_facts_settings_from_str(UPLOAD_FACTS_AS11, NULL, &s));
    CHECK(!upload_facts_settings_from_str(0, v, &s));

    /* AS11 AutoSet, EPR 2 on, ramp auto, nasal (enums 1-based, mask +2). */
    blank(v);
    v[UF_STR_MODE] = 1;
    v[UF_STR_AS_MIN] = 350;  v[UF_STR_AS_MAX] = 600;  v[UF_STR_C_PRESS] = 500;
    v[UF_STR_EPR_ENABLE] = 2; v[UF_STR_EPR_LEVEL] = 100;
    v[UF_STR_RAMP_ENABLE] = 3; v[UF_STR_RAMP_TIME] = 20;
    v[UF_STR_MASK] = 4;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s));
    ps_settings_json(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"schema\":\"settings/1\",\"mode\":\"apap\",\"pressure_set\":null,"
                      "\"pressure_min\":7.0,\"pressure_max\":12.0,\"epr\":2,\"ramp_min\":\"auto\",\"mask\":\"nasal\"}") == 0);

    /* Unknown versus off. */
    v[UF_STR_EPR_ENABLE] = 1;  v[UF_STR_RAMP_ENABLE] = 1;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) && s.epr == 0 && s.ramp_min == 0);
    v[UF_STR_EPR_ENABLE] = -1; v[UF_STR_RAMP_ENABLE] = -1; v[UF_STR_MASK] = -1;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) &&
          s.epr == PS_SET_UNKNOWN && s.ramp_min == PS_SET_UNKNOWN && s.mask == PS_MASK_UNKNOWN);
    v[UF_STR_EPR_ENABLE] = 2;  v[UF_STR_EPR_LEVEL] = -1;   /* on, level unknown */
    v[UF_STR_RAMP_ENABLE] = 2; v[UF_STR_RAMP_TIME] = 25;   /* on, 25 min */
    v[UF_STR_MASK] = 5;                                     /* pediatric: no catalog value */
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) &&
          s.epr == PS_SET_UNKNOWN && s.ramp_min == 25 && s.mask == PS_MASK_UNKNOWN);

    /* AS11 AutoSet for Her reads its own pressure block. */
    v[UF_STR_MODE] = 2; v[UF_STR_AFH_MIN] = 300; v[UF_STR_AFH_MAX] = 550;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) && s.mode == PS_MODE_APAP &&
          s.pressure_min == 600 && s.pressure_max == 1100);

    /* AS11 CPAP, ASV and bilevel modes. */
    v[UF_STR_MODE] = 3;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) && s.mode == PS_MODE_CPAP &&
          s.pressure_set == 1000 && s.pressure_min == PS_SET_UNKNOWN);
    v[UF_STR_MODE] = 6;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) && s.mode == PS_MODE_ASV &&
          s.pressure_set == PS_SET_UNKNOWN);
    v[UF_STR_MODE] = 8;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s) && s.mode == PS_MODE_BILEVEL);
    v[UF_STR_MODE] = 0;
    CHECK(!upload_facts_settings_from_str(UPLOAD_FACTS_AS11, v, &s));

    /* AS10: enums 0-based, mask direct. */
    blank(v);
    v[UF_STR_MODE] = 0; v[UF_STR_C_PRESS] = 450;
    v[UF_STR_EPR_ENABLE] = 1; v[UF_STR_EPR_LEVEL] = 150;
    v[UF_STR_RAMP_ENABLE] = 0; v[UF_STR_MASK] = 0;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS10, v, &s));
    ps_settings_json(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "{\"schema\":\"settings/1\",\"mode\":\"cpap\",\"pressure_set\":9.0,"
                      "\"pressure_min\":null,\"pressure_max\":null,\"epr\":3,\"ramp_min\":0,\"mask\":\"pillows\"}") == 0);
    v[UF_STR_MODE] = 11; v[UF_STR_AS_MIN] = 250; v[UF_STR_AS_MAX] = 500;
    v[UF_STR_EPR_ENABLE] = 0; v[UF_STR_RAMP_ENABLE] = 2; v[UF_STR_MASK] = 2;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS10, v, &s) && s.mode == PS_MODE_APAP &&
          s.pressure_min == 500 && s.pressure_max == 1000 && s.epr == 0 &&
          s.ramp_min == PS_RAMP_AUTO && s.mask == PS_MASK_NASAL);
    v[UF_STR_MODE] = 7;
    CHECK(upload_facts_settings_from_str(UPLOAD_FACTS_AS10, v, &s) && s.mode == PS_MODE_ASV);
    v[UF_STR_MODE] = 2;
    CHECK(!upload_facts_settings_from_str(UPLOAD_FACTS_AS10, v, &s));
}

static void test_families(void)
{
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirSense 11 AutoSet"), "airsense11") == 0);
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS10, "AirSense_10_AutoSet"), "airsense10") == 0);
    CHECK(strcmp(upload_facts_cpap_family(UPLOAD_FACTS_AS10, "AirCurve 10 VAuto"), "aircurve10") == 0);
    CHECK(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirSense 10 AutoSet") == NULL);  /* disagree */
    CHECK(upload_facts_cpap_family(UPLOAD_FACTS_AS11, "AirCurve 11 VAuto") == NULL);   /* not in catalog */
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
    CHECK(upload_facts_family_label("ppg_ring") == NULL);
}

int main(void)
{
    test_vectors();
    test_identity_edges();
    test_settings_json();
    test_str_mapping();
    test_families();
    printf("upload_facts_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
