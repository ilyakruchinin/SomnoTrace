/*
 * SomnoTrace - Host unit tests for the timezone table lookups (issue #384)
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tz_db.h"

/* Deliberately NOT assert(): a suite built with -DNDEBUG would elide every
 * assertion and still exit 0, which is a green run that checked nothing. */
static int g_failures;
#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));          \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

/* The shape of main/zones.json, with the rules of tzdata 2026f.  The embedded
 * copy ends in the NUL that target_add_binary_data(TEXT) appends. */
static const char TABLE[] =
    "{\n"
    "  \"America/Vancouver\": \"MST7\",\n"
    "  \"America/Vancouver_Old\":\"PST8PDT,M3.2.0,M11.1.0\",\n"
    "  \"Europe/London\" : \"GMT0BST,M3.5.0/1,M10.5.0\",\n"
    "  \"Asia/Kolkata\":\"IST-5:30\",\n"
    "  \"Etc/GMT-14\":\"<+14>-14\"\n"
    "}\n";
#define TABLE_LEN (sizeof(TABLE)) /* with the NUL, as on the device */
/* A literal and its length, for the small malformed tables. */
#define LIT(s) (s), strlen(s)

static void test_lookup_finds_each_entry(void)
{
    char out[64];
    CHECK(tz_db_rule_for_name(TABLE, TABLE_LEN, "America/Vancouver", out, sizeof(out)) &&
              strcmp(out, "MST7") == 0,
          "first entry");
    CHECK(tz_db_rule_for_name(TABLE, TABLE_LEN, "Europe/London", out, sizeof(out)) &&
              strcmp(out, "GMT0BST,M3.5.0/1,M10.5.0") == 0,
          "an entry with spaces around the colon");
    CHECK(tz_db_rule_for_name(TABLE, TABLE_LEN, "Etc/GMT-14", out, sizeof(out)) &&
              strcmp(out, "<+14>-14") == 0,
          "the last entry, with angle brackets");
}

static void test_lookup_matches_the_whole_name(void)
{
    char out[64];
    CHECK(tz_db_rule_for_name(TABLE, TABLE_LEN, "America/Vancouver_Old", out, sizeof(out)) &&
              strcmp(out, "PST8PDT,M3.2.0,M11.1.0") == 0,
          "a name that starts with another name");
    CHECK(!tz_db_rule_for_name(TABLE, TABLE_LEN, "America/Vancouve", out, sizeof(out)),
          "a prefix of a name is not that name");
    CHECK(!tz_db_rule_for_name(TABLE, TABLE_LEN, "MST7", out, sizeof(out)),
          "a rule is never read as a name");
    CHECK(!tz_db_rule_for_name(TABLE, TABLE_LEN, "Mars/Olympus", out, sizeof(out)) &&
              out[0] == '\0',
          "an absent name leaves out empty");
}

static void test_lookup_refuses_bad_input(void)
{
    char out[64];
    char small[4];
    char fit[5];
    CHECK(!tz_db_rule_for_name(TABLE, TABLE_LEN, "Europe/London", small, sizeof(small)),
          "a rule longer than out is refused, not cut");
    CHECK(!tz_db_rule_for_name(TABLE, TABLE_LEN, "America/Vancouver", small, sizeof(small)),
          "a rule of exactly out_len is refused: no room for the NUL");
    CHECK(tz_db_rule_for_name(TABLE, TABLE_LEN, "America/Vancouver", fit, sizeof(fit)) &&
              strcmp(fit, "MST7") == 0,
          "a rule of exactly out_len - 1 fits");
    CHECK(!tz_db_rule_for_name(TABLE, TABLE_LEN, "", out, sizeof(out)), "empty name");
    CHECK(!tz_db_rule_for_name(NULL, 0, "America/Vancouver", out, sizeof(out)), "no table");
    CHECK(!tz_db_rule_for_name(LIT("{}"), "America/Vancouver", out, sizeof(out)), "empty table");
    CHECK(!tz_db_rule_for_name(LIT("[\"America/Vancouver\",\"MST7\"]"), "America/Vancouver",
                               out, sizeof(out)),
          "not an object");
    CHECK(!tz_db_rule_for_name(LIT("{\"A\":\"x\" \"America/Vancouver\":\"MST7\"}"),
                               "America/Vancouver", out, sizeof(out)),
          "a missing comma stops the scan");
    CHECK(!tz_db_rule_for_name(LIT("{\"America/Vancouver\":\"MS"), "America/Vancouver",
                               out, sizeof(out)),
          "a cut table is refused");
    CHECK(!tz_db_rule_for_name(LIT("{\"Amer\\u0069ca/Vancouver\":\"MST7\"}"),
                               "America/Vancouver", out, sizeof(out)),
          "an escape refuses");
    CHECK(!tz_db_rule_for_name(LIT("{\"America/Vancouver\":\"\"}"), "America/Vancouver",
                               out, sizeof(out)),
          "an empty rule is refused");
    /* json_len bounds the scan: the entry after the limit is never read. */
    CHECK(!tz_db_rule_for_name(TABLE, (size_t)(strstr(TABLE, "Europe/London") - TABLE), "Europe/London", out, sizeof(out)),
          "the scan stops at json_len");
}

/* Cut the table at every length, in a buffer of exactly that length, so that
 * AddressSanitizer sees any read past json_len. */
static void test_lookup_never_reads_past_a_cut_table(void)
{
    static const char entry[] = "\"Etc/GMT-14\":\"<+14>-14\"";
    const char *last = strstr(TABLE, entry);
    CHECK(last != NULL, "the last entry is in the table");
    if (!last) return;
    size_t complete = (size_t)(last - TABLE) + strlen(entry);
    for (size_t n = 1; n <= TABLE_LEN; n++) {
        char out[64];
        char *cut = malloc(n);
        CHECK(cut != NULL, "malloc");
        if (!cut) return;
        memcpy(cut, TABLE, n);
        CHECK(!tz_db_rule_for_name(cut, n, "Mars/Olympus", out, sizeof(out)),
              "an absent name, at every cut");
        CHECK(tz_db_rule_for_name(cut, n, "Etc/GMT-14", out, sizeof(out)) == (n >= complete),
              "the last entry is found only when it is whole");
        free(cut);
    }
}

static void test_stale_rule_is_replaced(void)
{
    char fresh[64];
    CHECK(tz_db_saved_rule_is_stale(TABLE, TABLE_LEN, "America/Vancouver",
                                    "PST8PDT,M3.2.0,M11.1.0", fresh, sizeof(fresh)) &&
              strcmp(fresh, "MST7") == 0,
          "issue #384: the rule saved under the old table is stale");
    CHECK(!tz_db_saved_rule_is_stale(TABLE, TABLE_LEN, "America/Vancouver", "MST7",
                                     fresh, sizeof(fresh)),
          "the current rule is not stale");
    CHECK(!tz_db_saved_rule_is_stale(TABLE, TABLE_LEN, "Mars/Olympus", "UTC0", fresh,
                                     sizeof(fresh)),
          "a name the table lacks keeps its stored rule");
    CHECK(!tz_db_saved_rule_is_stale(TABLE, TABLE_LEN, "", "PST8PDT,M3.2.0,M11.1.0", fresh,
                                     sizeof(fresh)),
          "a tz_str-only setting keeps its stored rule");
    CHECK(!tz_db_saved_rule_is_stale(TABLE, TABLE_LEN, "America/Vancouver", "", fresh,
                                     sizeof(fresh)),
          "no stored rule: nothing to replace (UTC stays UTC)");
    CHECK(!tz_db_saved_rule_is_stale(TABLE, TABLE_LEN, "America/Vancouver", NULL, fresh,
                                     sizeof(fresh)),
          "a NULL stored rule");
}

int main(void)
{
    test_lookup_finds_each_entry();
    test_lookup_matches_the_whole_name();
    test_lookup_refuses_bad_input();
    test_lookup_never_reads_past_a_cut_table();
    test_stale_rule_is_replaced();

    if (g_failures) {
        printf("tz_db tests FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("tz_db tests passed\n");
    return 0;
}
