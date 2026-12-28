/*
 * SomnoTrace - Host regression tests for canonical oximetry day bucketing (#385)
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

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "oximetry_canonical.h"
#include "oximetry_time.h"

/* ── Host stubs for firmware-only dependencies ───────────────────────── */

bool sd_storage_is_ready(void) { return true; }
bool time_is_usable(void) { return true; }
void oximetry_http_invalidate_days_cache(void) {}
void somno_ml_enqueue_ring(const char *recording_id) { (void)recording_id; }
void time_sync_get_tz_name(char *tz_name, size_t tz_name_len)
{
    snprintf(tz_name, tz_name_len, "UTC");
}
char *ox_store_conversion_diagnostics_json(void) { return NULL; }
int ox_store_index_check(const char *serial, const char *name)
{
    (void)serial;
    (void)name;
    return -1;
}
void ox_store_index_add(const char *serial, const char *name,
                        uint32_t bytes, bool finalised)
{
    (void)serial;
    (void)name;
    (void)bytes;
    (void)finalised;
}
void ox_store_index_mark_converted(const char *serial, const char *name,
                                   bool converted, const char *error)
{
    (void)serial;
    (void)name;
    (void)converted;
    (void)error;
}

static int g_failures = 0;

#define CHECK(cond, msg) do {                                               \
    if (!(cond)) {                                                          \
        printf("FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg));            \
        g_failures++;                                                       \
    }                                                                       \
} while (0)

static void rmtree(const char *path)
{
    DIR *d = opendir(path);
    if (!d) {
        unlink(path);
        return;
    }
    struct dirent *e;
    char sub[1024];
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        struct stat st;
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) rmtree(sub);
        else unlink(sub);
    }
    closedir(d);
    rmdir(path);
}

static void mkdirs(const char *path)
{
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0775);
            *p = '/';
        }
    }
    mkdir(tmp, 0775);
}

static bool path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static bool array_has_str(const cJSON *arr, const char *want)
{
    if (!cJSON_IsArray(arr)) return false;
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n; i++) {
        const cJSON *it = cJSON_GetArrayItem(arr, i);
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, want) == 0)
            return true;
    }
    return false;
}

/* Test 1: An all-0xFF charger CSV (07:12:50 AM Tuesday -> noon-day Monday
 * 20261221) must fail conversion cleanly WITHOUT creating an empty
 * recordings/20261221 directory or leaving staging files behind. */
static void test_all_invalid_charger_csv_creates_no_day_dir(void)
{
    char csv_dir[512], csv_path[640];
    snprintf(csv_dir, sizeof(csv_dir), "%s/PPG/20261221", SD_MOUNT_POINT);
    mkdirs(csv_dir);
    snprintf(csv_path, sizeof(csv_path), "%s/metrics_20261222071250.csv", csv_dir);

    int64_t start_ms = oximetry_civil_epoch_ms(2026, 12, 22, 7, 12, 50);
    CHECK(start_ms > 0, "civil epoch valid");
    int64_t start_s = start_ms / 1000;

    FILE *f = fopen(csv_path, "w");
    CHECK(f != NULL, "open all-invalid CSV");
    if (!f) return;
    fprintf(f, "unix_ts,pkt_cnt,state,rec_flag,spo2_pct,hr_bpm,motion,motion_2,pi_raw,battery_pct,ppg_cnt\n");
    for (int i = 0; i < 60; i++) {
        fprintf(f, "%lld.000000,%d,1,1,255,65535,0,0,0,100,0\n",
                (long long)(start_s + i), i);
    }
    fclose(f);

    esp_err_t rc = oximetry_canonical_convert_live_metrics(
        "2301000001", "20261222071250", csv_path, start_ms);
    CHECK(rc != ESP_OK, "all-invalid charger CSV must fail conversion");

    char day_dir[512], stage_dir[512];
    snprintf(day_dir, sizeof(day_dir),
             "%s/.somnotrace/oximetry/recordings/20261221", SD_MOUNT_POINT);
    snprintf(stage_dir, sizeof(stage_dir),
             "%s/.somnotrace/oximetry/staging/20261222071250", SD_MOUNT_POINT);
    CHECK(!path_exists(day_dir),
          "failed charger conversion must NOT leave recordings/20261221 directory");
    CHECK(!path_exists(stage_dir),
          "failed charger conversion must clean up staging directory");
}

/* Test 2: A session opened before noon (07:49:39 AM Monday -> pre-noon day
 * 20261220) whose first valid sleep vitals arrive at 22:15:01 PM Monday night
 * must be bucketed by eff_start_utc_ms into Monday 20261221, NOT Sunday 20261220. */
static void test_morning_open_buckets_into_effective_sleep_day(void)
{
    char csv_dir[512], csv_path[640];
    snprintf(csv_dir, sizeof(csv_dir), "%s/PPG/20261220", SD_MOUNT_POINT);
    mkdirs(csv_dir);
    snprintf(csv_path, sizeof(csv_path), "%s/metrics_20261221074939.csv", csv_dir);

    int64_t open_ms  = oximetry_civil_epoch_ms(2026, 12, 21, 7, 49, 39);
    int64_t sleep_ms = oximetry_civil_epoch_ms(2026, 12, 21, 22, 15, 1);
    int64_t open_s   = open_ms / 1000;
    int64_t sleep_s  = sleep_ms / 1000;

    FILE *f = fopen(csv_path, "w");
    CHECK(f != NULL, "open shifted CSV");
    if (!f) return;
    fprintf(f, "unix_ts,pkt_cnt,state,rec_flag,spo2_pct,hr_bpm,motion,motion_2,pi_raw,battery_pct,ppg_cnt\n");
    for (int i = 0; i < 30; i++) {
        fprintf(f, "%lld.000000,%d,1,1,255,65535,0,0,0,100,0\n",
                (long long)(open_s + i), i);
    }
    for (int i = 0; i < 40; i++) {
        fprintf(f, "%lld.000000,%d,1,1,96,62,2,0,35,95,150\n",
                (long long)(sleep_s + i), 30 + i);
    }
    fclose(f);

    esp_err_t rc = oximetry_canonical_convert_live_metrics(
        "2301000001", "20261221074939", csv_path, open_ms);
    CHECK(rc == ESP_OK, "shifted live sleep CSV conversion succeeded");

    char sun_dir[512], mon_ptr[512];
    snprintf(sun_dir, sizeof(sun_dir),
             "%s/.somnotrace/oximetry/recordings/20261220", SD_MOUNT_POINT);
    snprintf(mon_ptr, sizeof(mon_ptr),
             "%s/.somnotrace/oximetry/recordings/20261221/20261221074939/recording.json",
             SD_MOUNT_POINT);
    CHECK(!path_exists(sun_dir),
          "Monday night sleep must NOT create or land in Sunday 20261220");
    CHECK(path_exists(mon_ptr),
          "Monday night sleep must land in Monday recordings/20261221/");

    cJSON *arr = NULL;
    CHECK(oximetry_canonical_list_ready_for_day("20261221", &arr) == ESP_OK && arr,
          "list_ready_for_day(20261221) succeeded");
    if (arr) {
        CHECK(cJSON_GetArraySize(arr) == 1, "Monday 20261221 has 1 ready recording");
        const cJSON *item = cJSON_GetArrayItem(arr, 0);
        const cJSON *nd = item ? cJSON_GetObjectItemCaseSensitive(item, "noon_day") : NULL;
        CHECK(cJSON_IsString(nd) && strcmp(nd->valuestring, "20261221") == 0,
              "recording.json noon_day is 20261221");
        cJSON_Delete(arr);
    }
}

/* Test 3 & 4: oximetry_canonical_list_days() filters out empty/unready day
 * folders, and oximetry_canonical_reconcile() relocates an already-misfiled
 * legacy live_ppg recording into its true sleep day and prunes empty folders. */
static void test_list_days_and_reconcile_relocation(void)
{
    /* Seed an empty day directory (left by older firmware) and an unready one. */
    char empty_day[512], unready_rec[512], unready_ptr[640];
    snprintf(empty_day, sizeof(empty_day),
             "%s/.somnotrace/oximetry/recordings/20261219", SD_MOUNT_POINT);
    mkdirs(empty_day);

    snprintf(unready_rec, sizeof(unready_rec),
             "%s/.somnotrace/oximetry/recordings/20261218/20261218230000", SD_MOUNT_POINT);
    mkdirs(unready_rec);
    snprintf(unready_ptr, sizeof(unready_ptr), "%s/recording.json", unready_rec);
    FILE *uf = fopen(unready_ptr, "w");
    if (uf) {
        fputs("{\"recording_id\":\"20261218230000\",\"active_generation\":1,\"state\":\"converting\"}\n", uf);
        fclose(uf);
    }

    cJSON *days = NULL;
    CHECK(oximetry_canonical_list_days(&days) == ESP_OK && days, "list_days succeeded");
    if (days) {
        CHECK(cJSON_GetArraySize(days) == 1 && array_has_str(days, "20261221"),
              "list_days excludes empty 20261219 and unready 20261218");
        cJSON_Delete(days);
    }

    /* Simulate a recording already misfiled by pre-fix firmware: converted for
     * Thursday night 2026-12-24 22:30:00, then moved back to 20261223 with
     * noon_day="20261223" as pre-fix firmware wrote for id 20261224083000. */
    char csv_dir[512], csv_path[640];
    snprintf(csv_dir, sizeof(csv_dir), "%s/PPG/20261223", SD_MOUNT_POINT);
    mkdirs(csv_dir);
    snprintf(csv_path, sizeof(csv_path), "%s/metrics_20261224083000.csv", csv_dir);
    int64_t open_ms  = oximetry_civil_epoch_ms(2026, 12, 24, 8, 30, 0);
    int64_t sleep_ms = oximetry_civil_epoch_ms(2026, 12, 24, 22, 30, 0);
    FILE *cf = fopen(csv_path, "w");
    CHECK(cf != NULL, "open pre-fix simulation CSV");
    if (cf) {
        fprintf(cf, "unix_ts,pkt_cnt,state,rec_flag,spo2_pct,hr_bpm,motion,motion_2,pi_raw,battery_pct,ppg_cnt\n");
        fprintf(cf, "%lld.000000,0,1,1,255,65535,0,0,0,100,0\n", (long long)(open_ms / 1000));
        for (int i = 0; i < 30; i++) {
            fprintf(cf, "%lld.000000,%d,1,1,97,60,1,0,40,92,150\n",
                    (long long)(sleep_ms / 1000 + i), i + 1);
        }
        fclose(cf);
    }
    CHECK(oximetry_canonical_convert_live_metrics("2301000001", "20261224083000",
                                                  csv_path, open_ms) == ESP_OK,
          "seed 20261224083000");

    char right_day_dir[512], right_dir[640], wrong_day_dir[512], wrong_dir[640], wrong_ptr[768];
    snprintf(right_day_dir, sizeof(right_day_dir),
             "%s/.somnotrace/oximetry/recordings/20261224", SD_MOUNT_POINT);
    snprintf(right_dir, sizeof(right_dir), "%s/20261224083000", right_day_dir);
    snprintf(wrong_day_dir, sizeof(wrong_day_dir),
             "%s/.somnotrace/oximetry/recordings/20261223", SD_MOUNT_POINT);
    snprintf(wrong_dir, sizeof(wrong_dir), "%s/20261224083000", wrong_day_dir);
    mkdirs(wrong_day_dir);
    CHECK(rename(right_dir, wrong_dir) == 0, "move recording into pre-fix wrong day");
    rmdir(right_day_dir);

    /* Overwrite noon_day in recording.json to "20261223" to match pre-fix state. */
    snprintf(wrong_ptr, sizeof(wrong_ptr), "%s/recording.json", wrong_dir);
    FILE *rf = fopen(wrong_ptr, "rb");
    if (rf) {
        char jbuf[2048] = {0};
        size_t rd = fread(jbuf, 1, sizeof(jbuf) - 1, rf);
        (void)rd;
        fclose(rf);
        cJSON *pj = cJSON_Parse(jbuf);
        if (pj) {
            cJSON_ReplaceItemInObjectCaseSensitive(pj, "noon_day", cJSON_CreateString("20261223"));
            char *out = cJSON_PrintUnformatted(pj);
            cJSON_Delete(pj);
            if (out) {
                FILE *wf = fopen(wrong_ptr, "wb");
                if (wf) { fputs(out, wf); fclose(wf); }
                cJSON_free(out);
            }
        }
    }

    CHECK(oximetry_canonical_reconcile() == ESP_OK, "reconcile succeeded");
    CHECK(path_exists(right_dir), "reconcile relocated 20261224083000 back to 20261224");
    CHECK(!path_exists(wrong_day_dir), "reconcile pruned empty 20261223 directory");
    CHECK(!path_exists(empty_day), "reconcile pruned empty 20261219 directory");
}

int main(void)
{
    setenv("TZ", "UTC0", 1);
    tzset();

    rmtree(SD_MOUNT_POINT);
    mkdirs(SD_MOUNT_POINT "/.somnotrace");
    CHECK(oximetry_canonical_ensure_dirs() == ESP_OK, "ensure_dirs");

    test_all_invalid_charger_csv_creates_no_day_dir();
    test_morning_open_buckets_into_effective_sleep_day();
    test_list_days_and_reconcile_relocation();

    rmtree(SD_MOUNT_POINT);
    if (g_failures != 0) {
        printf("oximetry_canonical_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("oximetry_canonical_test: all checks passed\n");
    return 0;
}
