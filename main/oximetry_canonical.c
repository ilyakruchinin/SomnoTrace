/*
 * SomnoTrace - Canonical oximetry recording-package storage and conversion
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
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

#include "oximetry_canonical.h"
#include "oximetry_http.h"
#include "oxyii_trailer.h"
#include "oximetry_vld3.h"
#include "oximetry_time.h"
#include "sd_storage.h"
#include "snt4_writer.h"
#include "somno_ml.h"
#include "time_sync.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_rom_crc.h"

int ox_store_index_check(const char *serial, const char *name);
void ox_store_index_add(const char *serial, const char *name,
                        uint32_t bytes, bool finalised);
void ox_store_index_mark_converted(const char *serial, const char *name,
                                   bool converted, const char *error);
char *ox_store_conversion_diagnostics_json(void);

static esp_err_t resolve_recording_internal(const char *recording_id,
                                            const char *day_hint,
                                            char *out,
                                            size_t out_size);

static const char *TAG = "ox_canon";

#define OX_ROOT       SD_OXIMETRY_DIR
#define OX_DEVICES    OX_ROOT "/devices"
#define OX_INBOX      OX_ROOT "/inbox"
#define OX_STAGING    OX_ROOT "/staging"
#define OX_RECORDINGS OX_ROOT "/recordings"
#define OX_QUARANTINE OX_ROOT "/quarantine"
#define OX_STATE      OX_ROOT "/state"
#define OX_GEN        "generations"

#define OX_SOURCE_HEADER 10
#define OX_SOURCE_TRAILER 48
#define OX_TRAILER_MAGIC_OFFSET 4
#define OX_SNT_HEADER_BYTES 64
#define OX_MAX_CHANNELS 16

#define OX_STATUS_SPO2_MISSING  (1u << 0)
#define OX_STATUS_PULSE_MISSING (1u << 1)

/* SNT v3 uses a fixed 64-byte header.  All multibyte fields are little-endian
 * because the target and browser format are both explicitly little-endian. */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t version;
    uint8_t tier;
    uint8_t timing;
    uint8_t n_channels;
    uint8_t sample_bytes;
    uint8_t flags8;
    uint16_t header_bytes;
    uint32_t period_num_us;
    uint32_t period_den;
    int64_t start_epoch_ms;
    uint32_t sample_count;
    uint32_t data_bytes;
    uint32_t data_crc32;
    uint32_t reserved0;
    uint32_t reserved1;
    uint8_t reserved[16];
} ox_snt3_header_t;

_Static_assert(sizeof(ox_snt3_header_t) == OX_SNT_HEADER_BYTES,
               "oximetry SNT v3 header must be 64 bytes");

static bool valid_recording_id(const char *id);
static bool has_covering_live_ppg(const char *device_id, const char *day,
                                  int64_t start_ms, int64_t end_ms);
static void cleanup_superseded_staging(const char *recording_id);

static bool safe_component(const char *s, size_t max_len)
{
    if (!s || !s[0] || strlen(s) >= max_len) return false;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '/' || *p == '\\' || *p < 0x20) return false;
    }
    return true;
}

static esp_err_t mkdir_one(const char *path)
{
    if (mkdir(path, 0775) == 0 || errno == EEXIST) return ESP_OK;
    ESP_LOGW(TAG, "mkdir %s failed: %s", path, strerror(errno));
    return ESP_FAIL;
}

static esp_err_t ensure_path_tree(void)
{
    const char *paths[] = {
        OX_ROOT, OX_DEVICES, OX_INBOX, OX_STAGING, OX_RECORDINGS,
        OX_QUARANTINE, OX_STATE,
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (mkdir_one(paths[i]) != ESP_OK) return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t oximetry_canonical_ensure_dirs(void)
{
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    return ensure_path_tree();
}

static esp_err_t write_json_atomic(const char *path, cJSON *json)
{
    if (!path || !json) return ESP_ERR_INVALID_ARG;
    char tmp[OXIMETRY_CANONICAL_MAX_PATH + 16];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return ESP_ERR_INVALID_SIZE;

    char *text = cJSON_PrintUnformatted(json);
    if (!text || strlen(text) > OXIMETRY_CANONICAL_MAX_JSON_BYTES) {
        if (text) cJSON_free(text);
        return ESP_ERR_NO_MEM;
    }

    FILE *f = fopen(tmp, "w");
    if (!f) {
        ESP_LOGW(TAG, "write_json_atomic: fopen(%s) failed: %s", tmp, strerror(errno));
        cJSON_free(text);
        return ESP_FAIL;
    }
    size_t len = strlen(text);
    bool ok = fwrite(text, 1, len, f) == len && fflush(f) == 0 &&
              fsync(fileno(f)) == 0;
    int close_rc = fclose(f);
    cJSON_free(text);
    if (!ok || close_rc != 0) {
        ESP_LOGW(TAG, "write_json_atomic: write failed (ok=%d close=%d) %s", ok, close_rc, tmp);
        unlink(tmp);
        return ESP_FAIL;
    }
    /* FATFS does not support rename-over-existing (returns EEXIST), so
     * unlink the destination first.  This is not strictly atomic on FAT
     * but is the standard workaround for this filesystem. */
    unlink(path);
    if (rename(tmp, path) != 0) {
        ESP_LOGW(TAG, "write_json_atomic: rename failed %s: %s", tmp, strerror(errno));
        unlink(tmp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static cJSON *read_json_file(const char *path)
{
    struct stat st;
    if (!path || stat(path, &st) != 0 || st.st_size <= 0 ||
        st.st_size > OXIMETRY_CANONICAL_MAX_JSON_BYTES)
        return NULL;

    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = heap_caps_malloc((size_t)st.st_size + 1, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *json = (n == (size_t)st.st_size) ? cJSON_Parse(buf) : NULL;
    free(buf);
    return json;
}

static const char *basename_safe(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool path_join2(char *out, size_t out_size, const char *a, const char *b)
{
    if (!out || !a || !b) return false;
    size_t alen = strlen(a), blen = strlen(b);
    if (alen + 1 + blen + 1 > out_size) return false;
    memcpy(out, a, alen);
    out[alen] = '/';
    memcpy(out + alen + 1, b, blen + 1);
    return true;
}

static void rm_tree(const char *path, int max_depth)
{
    if (!path || !path[0] || max_depth < 0) return;
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (!d) return;
    char *child = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    if (child) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (path_join2(child, OXIMETRY_CANONICAL_MAX_PATH, path, e->d_name))
                rm_tree(child, max_depth - 1);
        }
        free(child);
    }
    closedir(d);
    rmdir(path);
}

static bool path_join_parts(char *out, size_t out_size,
                            const char *const *parts, size_t n)
{
    if (!out || out_size == 0 || !parts || n == 0) return false;
    size_t pos = 0;
    for (size_t i = 0; i < n; i++) {
        if (!parts[i]) return false;
        size_t len = strlen(parts[i]);
        size_t sep = (i + 1 < n) ? 1u : 0u;
        if (len >= out_size - pos || pos + len + sep >= out_size)
            return false;
        memcpy(out + pos, parts[i], len);
        pos += len;
        if (sep) out[pos++] = '/';
    }
    out[pos] = '\0';
    return true;
}

static bool path_join3(char *out, size_t out_size, const char *a,
                       const char *b, const char *c)
{
    const char *parts[3] = { a, b, c };
    return path_join_parts(out, out_size, parts, 3);
}

static bool path_join4(char *out, size_t out_size, const char *a,
                       const char *b, const char *c, const char *d)
{
    const char *parts[4] = { a, b, c, d };
    return path_join_parts(out, out_size, parts, 4);
}

static bool valid_day_name(const char *s);

static bool day_for_epoch(int64_t epoch_ms, char out[9])
{
    if (!out) return false;
    /* Noon-day in the device's own timezone - the same domain that
     * oximetry_civil_epoch_ms()/oximetry_filename_epoch_ms() used to turn
     * the recording's civil timestamp into this epoch.  Labelling under the
     * AS11 offset instead let the two domains diverge (DST boundary, a CPAP
     * that does not track DST), so a later conversion pass filed the same
     * immutable recording under a different day.  Evaluating (epoch - 12h)
     * in local time makes the label a pure function of the civil digits. */
    time_t t = (time_t)(epoch_ms / 1000 - 43200);
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return false;
    return strftime(out, 9, "%Y%m%d", &tmv) == 8;
}

/* A recording's day dir is fixed once created: an existing dir wins over a
 * freshly computed day, so migration/resume/re-conversion passes can never
 * file the same recording_id under a second day.  When several dirs already
 * contain the id, the newest day name wins, matching scan order. */
static bool find_recording_day(const char *recording_id, char out[9])
{
    if (!recording_id || !out) return false;
    DIR *days = opendir(OX_RECORDINGS);
    if (!days) return false;
    char *pointer = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    if (!pointer) {
        closedir(days);
        return false;
    }
    bool found = false;
    struct dirent *de;
    while ((de = readdir(days)) != NULL) {
        if (!valid_day_name(de->d_name)) continue;
        if (!path_join4(pointer, OXIMETRY_CANONICAL_MAX_PATH, OX_RECORDINGS, de->d_name,
                        recording_id, "recording.json") ||
            access(pointer, F_OK) != 0)
            continue;
        if (!found || strcmp(de->d_name, out) > 0)
            memcpy(out, de->d_name, 9);
        found = true;
    }
    free(pointer);
    closedir(days);
    return found;
}

/* The civil-time parsers live in oximetry_time.c, shared with the OxyII
 * driver and host-tested by scripts/oximetry_time_test.c. */


static bool copy_file_crc(const char *src, const char *dst, uint32_t *out_crc,
                          uint64_t *out_size)
{
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }

    /* Heap-allocate the I/O buffer to avoid 4 KB of stack usage on the
     * PSRAM-backed migration task. */
    uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(4096);
    if (!buf) { fclose(in); fclose(out); return false; }

    uint32_t crc = 0;
    uint64_t total = 0;
    bool ok = true;
    while (true) {
        size_t n = fread(buf, 1, 4096, in);
        if (n > 0) {
            if (fwrite(buf, 1, n, out) != n) {
                ok = false;
                break;
            }
            crc = esp_rom_crc32_le(crc, buf, n);
            total += n;
        }
        if (n < 4096) {
            if (ferror(in)) ok = false;
            break;
        }
    }
    if (ok && (fflush(out) != 0 || fsync(fileno(out)) != 0)) ok = false;
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (!ok) unlink(dst);
    free(buf);
    if (out_crc) *out_crc = crc;
    if (out_size) *out_size = total;
    return ok;
}

static bool file_crc_size(const char *path, uint32_t *out_crc, uint64_t *out_size)
{
    FILE *f = fopen(path, "rb"); if (!f) return false;
    uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc(4096);
    if (!buf) { fclose(f); return false; }
    uint32_t crc = 0; uint64_t total = 0; size_t n;
    while ((n = fread(buf, 1, 4096, f)) > 0) {
        crc = esp_rom_crc32_le(crc, buf, n); total += n;
    }
    bool ok = !ferror(f); fclose(f);
    free(buf);
    if (out_crc) *out_crc = crc;
    if (out_size) *out_size = total;
    return ok;
}

/* Read the trailer that closes a Format-A file. The file states its own
 * cadence and length there; the size alone cannot. */
static bool read_format_a_trailer(const char *path, oxyii_trailer_t *out)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < OX_SOURCE_HEADER + OX_SOURCE_TRAILER)
        return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t raw[OXYII_TRAILER_BYTES];
    bool read_ok = fseek(f, st.st_size - OX_SOURCE_TRAILER, SEEK_SET) == 0 &&
                   fread(raw, 1, sizeof(raw), f) == sizeof(raw);
    fclose(f);
    return read_ok && oxyii_trailer_parse(raw, sizeof(raw), out);
}

/* ── Shared SNTv4 ox.vitals streaming writer ──────────────────────── */
#define OX_SNT4_BATCH_CAP 2048u

typedef struct {
    snt4_writer_t *w;
    bool           has_pi;
    uint32_t       period_us;
    int64_t        start_ms;
    int64_t        block_start_us;
    uint32_t       total_count;
    uint32_t       crc;
    uint32_t       n;
    int16_t        spo2[OX_SNT4_BATCH_CAP];
    int16_t        pulse[OX_SNT4_BATCH_CAP];
    int16_t        motion[OX_SNT4_BATCH_CAP];
    int16_t        status[OX_SNT4_BATCH_CAP];
    int16_t        source_status[OX_SNT4_BATCH_CAP];
    int16_t        pi_pct[OX_SNT4_BATCH_CAP];
} ox_snt4_stream_t;

static ox_snt4_stream_t *ox_snt4_begin(const char *dst, const char *source_tag,
                                       int64_t start_ms, uint32_t period_us, bool has_pi)
{
    ox_snt4_stream_t *st = heap_caps_calloc(1, sizeof(*st), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!st) st = calloc(1, sizeof(*st));
    if (!st) return NULL;

    st->w = snt4_writer_open(dst, false);
    if (!st->w) { free(st); return NULL; }
    st->has_pi = has_pi;
    st->period_us = period_us ? period_us : 1000000u;
    st->start_ms = start_ms;
    st->block_start_us = start_ms * 1000LL;

    char *schema = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!schema) schema = malloc(1024);
    if (!schema) { snt4_writer_close(st->w); free(st); return NULL; }

    int n = snprintf(schema, 1024,
                     "{\"stream_type\":\"ox.vitals\",\"source\":\"%s\",\"kind\":\"periodic\","
                     "\"period_us\":[%u,1],\"default_encoding\":%u,\"channels\":["
                     "{\"name\":\"spo2\",\"unit\":\"%%\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
                     "{\"name\":\"pulse\",\"unit\":\"bpm\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
                     "{\"name\":\"motion\",\"unit\":\"raw\",\"dtype\":\"i16\",\"scale\":1,\"missing\":-32768},"
                     "{\"name\":\"status\",\"unit\":\"mask\",\"dtype\":\"i16\",\"scale\":1,\"encoding\":0},"
                     "{\"name\":\"source_status\",\"unit\":\"raw\",\"dtype\":\"i16\",\"scale\":1,\"encoding\":0}%s"
                     "]}",
                     source_tag ? source_tag : "wellue",
                     (unsigned)st->period_us, (unsigned)SNT4_ENC_PLANAR_DELTA_VARINT,
                     has_pi ? ",{\"name\":\"pi_pct\",\"unit\":\"%\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768}" : "");
    bool ok = (n > 0 && n < 1024) && snt4_writer_write_schema(st->w, 1u, 0u, schema) == 0;
    free(schema);
    if (!ok) { snt4_writer_close(st->w); free(st); return NULL; }
    return st;
}

static bool ox_snt4_flush_block(ox_snt4_stream_t *st)
{
    if (st->n == 0) return true;
    static const snt4_channel_desc_t k_chs[6] = {
        { .name = "spo2",          .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "pulse",         .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "motion",        .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "status",        .dtype = SNT4_DTYPE_I16, .encoding_override = SNT4_ENC_RAW },
        { .name = "source_status", .dtype = SNT4_DTYPE_I16, .encoding_override = SNT4_ENC_RAW },
        { .name = "pi_pct",        .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    };
    const void *ptrs[6] = {
        st->spo2, st->pulse, st->motion, st->status, st->source_status, st->pi_pct
    };
    int n_ch = st->has_pi ? 6 : 5;
    uint64_t dur_us = (uint64_t)st->n * (uint64_t)st->period_us;
    if (snt4_writer_write_block(st->w, 1u, st->block_start_us, dur_us, st->n,
                                0u, SNT4_ENC_PLANAR_DELTA_VARINT, k_chs, ptrs, n_ch) != 0)
        return false;
    st->block_start_us += (int64_t)dur_us;
    st->n = 0;
    return true;
}

static bool ox_snt4_push(ox_snt4_stream_t *st, int16_t spo2, int16_t pulse,
                         int16_t motion, int16_t status, int16_t source_status,
                         int16_t pi_val)
{
    uint32_t i = st->n;
    st->spo2[i] = spo2;
    st->pulse[i] = pulse;
    st->motion[i] = motion;
    st->status[i] = status;
    st->source_status[i] = source_status;
    st->pi_pct[i] = pi_val;
    int16_t rec[6] = { spo2, pulse, motion, status, source_status, pi_val };
    size_t rbytes = (size_t)(st->has_pi ? 6 : 5) * sizeof(int16_t);
    st->crc = esp_rom_crc32_le(st->crc, (const uint8_t *)rec, rbytes);
    st->n++;
    st->total_count++;
    if (st->n == OX_SNT4_BATCH_CAP)
        return ox_snt4_flush_block(st);
    return true;
}

static bool ox_snt4_finish(ox_snt4_stream_t *st, bool commit,
                           uint32_t *out_count, uint32_t *out_crc)
{
    bool ok = commit && ox_snt4_flush_block(st);
    if (ok) {
        char meta[192];
        snprintf(meta, sizeof(meta),
                 "{\"sample_count\":%u,\"period_us\":%u,\"start_epoch_ms\":%lld,\"clean_close\":true}",
                 (unsigned)st->total_count, (unsigned)st->period_us, (long long)st->start_ms);
        if (snt4_writer_write_meta(st->w, meta) != 0) ok = false;
    }
    if (snt4_writer_close(st->w) != 0) ok = false;
    if (ok) {
        if (out_count) *out_count = st->total_count;
        if (out_crc) *out_crc = st->crc;
    }
    free(st);
    return ok;
}

static bool write_snt4_format_a(const char *src, const char *dst,
                                int64_t start_ms, uint32_t period_us,
                                const char *pi_s16_path,
                                uint32_t *out_count, uint32_t *out_crc)
{
    struct stat st;
    if (stat(src, &st) != 0 || st.st_size < OX_SOURCE_HEADER + OX_SOURCE_TRAILER)
        return false;
    uint64_t body = (uint64_t)st.st_size - OX_SOURCE_HEADER - OX_SOURCE_TRAILER;
    if (body == 0 || body % 3 != 0 || body / 3 > UINT32_MAX) return false;

    FILE *in = fopen(src, "rb");
    FILE *pi_in = pi_s16_path ? fopen(pi_s16_path, "rb") : NULL;
    if (!in || (pi_s16_path && !pi_in)) {
        if (in) fclose(in);
        if (pi_in) fclose(pi_in);
        return false;
    }

    uint32_t sample_count = (uint32_t)(body / 3);
    ox_snt4_stream_t *s4 = ox_snt4_begin(dst, "wellue_oxyii", start_ms, period_us, pi_in != NULL);
    if (!s4) {
        fclose(in);
        if (pi_in) fclose(pi_in);
        return false;
    }

    bool ok = (fseek(in, OX_SOURCE_HEADER, SEEK_SET) == 0);
    for (uint32_t i = 0; ok && i < sample_count; i++) {
        uint8_t raw[3];
        if (fread(raw, 1, sizeof(raw), in) != sizeof(raw)) { ok = false; break; }
        bool spo2_missing = raw[0] == 0 || raw[0] == 0xff;
        bool pulse_missing = raw[1] == 0 || raw[1] == 0xff;
        int16_t spo2 = spo2_missing ? OXIMETRY_CANONICAL_SNT_MISSING : (int16_t)raw[0] * 100;
        int16_t pulse = pulse_missing ? OXIMETRY_CANONICAL_SNT_MISSING : (int16_t)raw[1] * 100;
        int16_t motion = raw[2];
        int16_t status = (int16_t)((spo2_missing ? OX_STATUS_SPO2_MISSING : 0) |
                                   (pulse_missing ? OX_STATUS_PULSE_MISSING : 0));
        int16_t pi_val = OXIMETRY_CANONICAL_SNT_MISSING;
        if (pi_in && fread(&pi_val, sizeof(pi_val), 1, pi_in) != 1)
            pi_val = OXIMETRY_CANONICAL_SNT_MISSING;
        if (!ox_snt4_push(s4, spo2, pulse, motion, status, (int16_t)raw[2], pi_val))
            ok = false;
    }

    if (ok) {
        uint8_t magic[4];
        if (fseek(in, st.st_size - OX_SOURCE_TRAILER + OX_TRAILER_MAGIC_OFFSET, SEEK_SET) != 0 ||
            fread(magic, 1, sizeof(magic), in) != sizeof(magic) ||
            magic[0] != 0x48 || magic[1] != 0x12 || magic[2] != 0x5a || magic[3] != 0xda)
            ok = false;
    }

    fclose(in);
    if (pi_in) fclose(pi_in);
    if (!ox_snt4_finish(s4, ok, out_count, out_crc)) {
        unlink(dst);
        return false;
    }
    return true;
}

static bool source_complete_format_a(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < OX_SOURCE_HEADER + OX_SOURCE_TRAILER)
        return false;
    uint64_t body = (uint64_t)st.st_size - OX_SOURCE_HEADER - OX_SOURCE_TRAILER;
    if (body == 0 || body % 3 != 0) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    static const uint8_t format_a_header[OX_SOURCE_HEADER] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    uint8_t header[OX_SOURCE_HEADER];
    if (fread(header, 1, sizeof(header), f) != sizeof(header) ||
        memcmp(header, format_a_header, sizeof(header)) != 0) {
        fclose(f);
        return false;
    }
    if (fseek(f, st.st_size - OX_SOURCE_TRAILER + OX_TRAILER_MAGIC_OFFSET,
              SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    uint8_t magic[4];
    bool ok = fread(magic, 1, sizeof(magic), f) == sizeof(magic) &&
              magic[0] == 0x48 && magic[1] == 0x12 && magic[2] == 0x5a &&
              magic[3] == 0xda;
    fclose(f);
    return ok;
}

/* Path-buffer pool for convert_format_a / convert_vld3.  16 × 512 = 8 KB on
 * the stack was overflowing the 8 KB PSRAM task stack of ox_migrate.
 * Heap-allocating this block from PSRAM eliminates ~8 KB of stack pressure. */
typedef struct {
    char final_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char final_pointer[OXIMETRY_CANONICAL_MAX_PATH];
    char day_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_source_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_gen_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_data_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_source[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_track_tmp[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_track[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_gen_manifest[OXIMETRY_CANONICAL_MAX_PATH];
    char gen_parent[OXIMETRY_CANONICAL_MAX_PATH];
    char stage_pointer[OXIMETRY_CANONICAL_MAX_PATH];
    char pi_tmp[OXIMETRY_CANONICAL_MAX_PATH];
    char replaced_path[OXIMETRY_CANONICAL_MAX_PATH];
    oxyii_stats_acc_t stats_acc;
} convert_ctx_t;

/* ── VLD3 (Gen1 Legacy) source validation and conversion ──────────── */
#define VLD3_HEADER_LEN OX_VLD3_HEADER_LEN
#define VLD3_RECORD_LEN OX_VLD3_RECORD_LEN

typedef struct {
    int64_t header_ms;
    int64_t filename_ms;
    int64_t selected_ms;
    int64_t difference_ms;
    const char *source;
    const char *confidence;
    const char *warning;
    bool uploadable;
} vld3_time_t;

static bool read_vld3_header(const char *path, ox_vld3_header_t *out)
{
    struct stat st;
    if (!path || !out || stat(path, &st) != 0 || st.st_size <= 0)
        return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t bytes[VLD3_HEADER_LEN];
    bool read_ok = fread(bytes, 1, sizeof(bytes), f) == sizeof(bytes);
    fclose(f);
    return read_ok && ox_vld3_parse_header(bytes, sizeof(bytes), (size_t)st.st_size, out);
}

static bool source_complete_vld3(const char *path)
{
    ox_vld3_header_t header;
    return read_vld3_header(path, &header);
}

static bool select_vld3_time(const ox_vld3_header_t *header,
                             const char *recording_id, vld3_time_t *out)
{
    if (!header || !out) return false;
    memset(out, 0, sizeof(*out));
    if (header->datetime_valid) {
        out->header_ms = oximetry_civil_epoch_ms(header->year, header->month, header->day,
                                        header->hour, header->minute, header->second);
    }
    out->filename_ms = oximetry_filename_epoch_ms(recording_id);
    if (time_is_usable()) {
        int64_t latest = (int64_t)time(NULL) * 1000 + 24LL * 60 * 60 * 1000;
        if (out->header_ms > latest) out->header_ms = 0;
        if (out->filename_ms > latest) out->filename_ms = 0;
    }
    if (out->header_ms && out->filename_ms) {
        out->difference_ms = out->filename_ms - out->header_ms;
        if (llabs(out->difference_ms) <= 5000) {
            out->selected_ms = out->header_ms;
            out->source = "vld3_header_filename_match";
            out->confidence = "high";
            out->uploadable = true;
        } else {
            out->selected_ms = out->filename_ms;
            out->source = "filename";
            out->confidence = "mismatch";
            out->warning = "header_filename_mismatch";
        }
    } else if (out->header_ms) {
        out->selected_ms = out->header_ms;
        out->source = "vld3_header";
        out->confidence = "device";
        out->uploadable = true;
    } else if (out->filename_ms) {
        out->selected_ms = out->filename_ms;
        out->source = "filename";
        out->confidence = "recovered";
        out->warning = "invalid_header_time";
    }
    return out->selected_ms != 0;
}

/* Convert VLD3 to SNTv4 ox.vitals. */
static bool write_snt4_vld3(const char *src, const char *dst,
                             int64_t start_ms, uint32_t period_us,
                             uint32_t *out_count, uint32_t *out_crc)
{
    struct stat st;
    if (stat(src, &st) != 0 || st.st_size < VLD3_HEADER_LEN + VLD3_RECORD_LEN)
        return false;
    long body_len = st.st_size - VLD3_HEADER_LEN;
    if (body_len % VLD3_RECORD_LEN != 0) return false;
    uint32_t sample_count = (uint32_t)(body_len / VLD3_RECORD_LEN);
    if (sample_count == 0) return false;

    FILE *in = fopen(src, "rb");
    if (!in) return false;

    ox_snt4_stream_t *s4 = ox_snt4_begin(dst, "wellue_legacy", start_ms, period_us, false);
    if (!s4) { fclose(in); return false; }

    bool ok = (fseek(in, VLD3_HEADER_LEN, SEEK_SET) == 0);
    for (uint32_t i = 0; ok && i < sample_count; i++) {
        uint8_t raw[VLD3_RECORD_LEN];
        ox_vld3_record_t sample;
        if (fread(raw, 1, sizeof(raw), in) != sizeof(raw) ||
            !ox_vld3_parse_record(raw, &sample)) {
            ok = false;
            break;
        }
        bool spo2_missing = sample.spo2 == 0 || sample.spo2 > 100;
        bool pulse_missing = sample.pulse == 0 || sample.pulse > 300;
        int16_t spo2 = spo2_missing ? OXIMETRY_CANONICAL_SNT_MISSING : (int16_t)sample.spo2 * 100;
        int16_t pulse = pulse_missing ? OXIMETRY_CANONICAL_SNT_MISSING : (int16_t)sample.pulse * 100;
        int16_t motion = sample.acceleration;
        int16_t status = (int16_t)((spo2_missing ? OX_STATUS_SPO2_MISSING : 0) |
                                   (pulse_missing ? OX_STATUS_PULSE_MISSING : 0));
        if (!ox_snt4_push(s4, spo2, pulse, motion, status, (int16_t)sample.reserved, 0))
            ok = false;
    }
    fclose(in);
    if (!ox_snt4_finish(s4, ok, out_count, out_crc)) {
        unlink(dst);
        return false;
    }
    return true;
}

static void add_vitals_channels(cJSON *track, uint8_t n_channels)
{
    cJSON *channels = cJSON_AddArrayToObject(track, "channels");
    const char *semantics[] = { "spo2", "pulse_rate", "motion", "sample_status", "source_status", "perfusion_index" };
    const char *units[] = { "%", "bpm", "source_index", "bitset", "bitset", "%" };
    const double scales[] = { 0.01, 0.01, 1.0, 1.0, 1.0, 0.01 };
    size_t ch_n = n_channels >= OXIMETRY_CANONICAL_VITALS_CHANNELS_PI
                      ? OXIMETRY_CANONICAL_VITALS_CHANNELS_PI
                      : OXIMETRY_CANONICAL_VITALS_CHANNELS;
    for (size_t i = 0; i < ch_n; i++) {
        cJSON *ch = cJSON_CreateObject();
        cJSON_AddStringToObject(ch, "semantic", semantics[i]);
        cJSON_AddStringToObject(ch, "storage", "i16");
        cJSON_AddNumberToObject(ch, "scale", scales[i]);
        cJSON_AddStringToObject(ch, "unit", units[i]);
        cJSON_AddItemToArray(channels, ch);
    }
}

static esp_err_t build_generation_manifest_vld3(const char *path,
                                                  const char *device_id,
                                                  const char *recording_id,
                                                  const char *source_name,
                                                  int64_t start_ms,
                                                  int64_t end_ms,
                                                  uint32_t source_size,
                                                  uint32_t source_crc,
                                                  uint32_t sample_count,
                                                  uint32_t data_crc,
                                                  uint32_t period_us,
                                                  const vld3_time_t *time_meta,
                                                  const ox_vld3_header_t *source_header)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(root, "schema", "somnotrace.oximetry.generation/1");
    cJSON_AddStringToObject(root, "recording_id", recording_id);
    cJSON_AddNumberToObject(root, "generation", 1);
    cJSON_AddNumberToObject(root, "decoder_version", 2);
    cJSON_AddStringToObject(root, "state", "ready");
    cJSON_AddStringToObject(root, "terminal_reason", "completed");

    cJSON *device = cJSON_AddObjectToObject(root, "device");
    cJSON_AddStringToObject(device, "device_key", device_id);
    cJSON_AddStringToObject(device, "driver_id", "wellue_legacy");
    cJSON_AddStringToObject(device, "format_id", "wellue_vld_v3");

    cJSON *source = cJSON_AddArrayToObject(root, "source");
    cJSON *src = cJSON_CreateObject();
    char original_name[OXIMETRY_CANONICAL_MAX_COMPONENT];
    strlcpy(original_name, source_name, sizeof(original_name));
    size_t original_len = strlen(original_name);
    if (original_len > 4 && strcmp(original_name + original_len - 4, ".vld") == 0)
        original_name[original_len - 4] = '\0';
    cJSON_AddStringToObject(src, "original_name", original_name);
    cJSON_AddStringToObject(src, "stored_path", "source/source.vld");
    cJSON_AddStringToObject(src, "format_id", "wellue_vld_v3");
    cJSON_AddNumberToObject(src, "size", source_size);
    cJSON_AddNumberToObject(src, "crc32", source_crc);
    cJSON_AddItemToArray(source, src);
    cJSON *exports = cJSON_AddArrayToObject(root, "exports");
    cJSON *vld = cJSON_CreateObject();
    cJSON_AddStringToObject(vld, "id", "sleephq_vld3");
    cJSON_AddStringToObject(vld, "path", "exports/sleephq/recording.vld");
    cJSON_AddStringToObject(vld, "format_id", "wellue_vld_v3");
    cJSON_AddItemToArray(exports, vld);

    cJSON *time = cJSON_AddObjectToObject(root, "time");
    char tz_name[64] = "UTC";
    time_sync_get_tz_name(tz_name, sizeof(tz_name));
    cJSON_AddStringToObject(time, "timezone", tz_name);
    cJSON_AddStringToObject(time, "device_clock_basis", "local_wall");
    cJSON_AddNumberToObject(time, "start_epoch_ms", (double)start_ms);
    cJSON_AddNumberToObject(time, "end_epoch_ms", (double)end_ms);
    cJSON_AddStringToObject(time, "source", time_meta->source);
    cJSON_AddStringToObject(time, "confidence", time_meta->confidence);
    if (time_meta->header_ms)
        cJSON_AddNumberToObject(time, "header_epoch_ms", (double)time_meta->header_ms);
    if (time_meta->filename_ms)
        cJSON_AddNumberToObject(time, "filename_epoch_ms", (double)time_meta->filename_ms);
    if (time_meta->difference_ms)
        cJSON_AddNumberToObject(time, "header_filename_difference_ms", (double)time_meta->difference_ms);
    if (time_meta->warning)
        cJSON_AddStringToObject(time, "warning", time_meta->warning);

    cJSON *tracks = cJSON_AddArrayToObject(root, "tracks");
    cJSON *track = cJSON_CreateObject();
    cJSON_AddStringToObject(track, "id", "vitals");
    cJSON_AddStringToObject(track, "format", "snt4");
    cJSON_AddStringToObject(track, "path", "data/vitals.snt");
    cJSON_AddStringToObject(track, "timing", "uniform");
    cJSON_AddNumberToObject(track, "period_num_us", period_us);
    cJSON_AddNumberToObject(track, "period_den", 1);
    cJSON_AddNumberToObject(track, "sample_count", sample_count);
    cJSON_AddNumberToObject(track, "data_crc32", data_crc);
    add_vitals_channels(track, OXIMETRY_CANONICAL_VITALS_CHANNELS);
    cJSON_AddItemToArray(tracks, track);

    cJSON *integrity = cJSON_AddObjectToObject(root, "integrity");
    cJSON_AddBoolToObject(integrity, "verified", source_header->declared_size_matches);
    cJSON_AddStringToObject(integrity, "source_validator", "wellue_vld3_vendor_layout");
    cJSON_AddBoolToObject(integrity, "declared_size_matches", source_header->declared_size_matches);
    cJSON_AddBoolToObject(integrity, "uploadable", time_meta->uploadable && source_header->declared_size_matches);

    esp_err_t e = write_json_atomic(path, root);
    cJSON_Delete(root);
    return e;
}

esp_err_t oximetry_canonical_convert_vld3(const char *device_id,
                                           const char *recording_id,
                                           const char *source_path)
{
    if (!sd_storage_is_ready() || !safe_component(device_id, OXIMETRY_CANONICAL_MAX_COMPONENT) ||
        !valid_recording_id(recording_id) || !source_path)
        return ESP_ERR_INVALID_ARG;
    ox_vld3_header_t source_header;
    if (!read_vld3_header(source_path, &source_header)) {
        ESP_LOGW(TAG, "vld3 convert: invalid vendor-format header for '%s'", recording_id);
        return ESP_ERR_INVALID_ARG;
    }
    if (oximetry_canonical_ensure_dirs() != ESP_OK) return ESP_FAIL;

    vld3_time_t time_meta;
    if (!select_vld3_time(&source_header, recording_id, &time_meta)) {
        ESP_LOGW(TAG, "vld3 convert: cannot extract start time from header or filename");
        return ESP_ERR_INVALID_ARG;
    }
    int64_t start_ms = time_meta.selected_ms;
    uint32_t period_us = source_header.period_us;
    if (time_meta.warning)
        ESP_LOGW(TAG, "vld3 convert: %s for '%s' (header=%lld filename=%lld)",
                 time_meta.warning, recording_id, (long long)time_meta.header_ms,
                 (long long)time_meta.filename_ms);
    if (!source_header.declared_size_matches)
        ESP_LOGW(TAG, "vld3 convert: declared source size differs for '%s'", recording_id);

    char day[9];
    if (!day_for_epoch(start_ms, day)) return ESP_ERR_INVALID_ARG;
    char existing_day[9];
    if (find_recording_day(recording_id, existing_day) && strcmp(existing_day, day) != 0) {
        ESP_LOGW(TAG, "vld3 convert: %s already filed under %s (computed %s) — using existing dir",
                 recording_id, existing_day, day);
        memcpy(day, existing_day, 9);
    }

    struct stat st;
    if (stat(source_path, &st) != 0 || st.st_size > OXIMETRY_CANONICAL_MAX_SOURCE_BYTES)
        return ESP_ERR_INVALID_SIZE;
    uint32_t count = source_header.sample_count;
    int64_t end_ms = start_ms + (int64_t)(count - 1) * (int64_t)(period_us / 1000);

    /* Skip ring flash VLD3 downloads already covered (>=80% or <30 s uncovered)
     * by a richer Live PPG recording on the same day; see spec 0017 / 0018. */
    if (has_covering_live_ppg(device_id, day, start_ms, end_ms)) {
        ESP_LOGI(TAG, "vld3 convert skipped %s (covered by live_ppg recording on %s)",
                 recording_id, day);
        cleanup_superseded_staging(recording_id);
        return ESP_OK;
    }

    convert_ctx_t *p = heap_caps_malloc(sizeof(*p), MALLOC_CAP_SPIRAM);
    if (!p) p = malloc(sizeof(*p));
    if (!p) return ESP_ERR_NO_MEM;

    esp_err_t ret = ESP_FAIL;

    if (!path_join3(p->final_dir, sizeof(p->final_dir), OX_RECORDINGS, day, recording_id) ||
        !path_join2(p->final_pointer, sizeof(p->final_pointer), p->final_dir, "recording.json")) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }

    bool replace_existing = false;
    cJSON *existing = read_json_file(p->final_pointer);
    if (existing) {
        cJSON *decoder = cJSON_GetObjectItem(existing, "decoder_version");
        replace_existing = !cJSON_IsNumber(decoder) || decoder->valueint < 2;
        cJSON_Delete(existing);
        if (!replace_existing) {
            free(p);
            return ESP_OK;
        }
    }

    if (!path_join2(p->day_dir, sizeof(p->day_dir), OX_RECORDINGS, day) ||
        !path_join2(p->stage_dir, sizeof(p->stage_dir), OX_STAGING, recording_id) ||
        !path_join2(p->stage_source_dir, sizeof(p->stage_source_dir), p->stage_dir, "source") ||
        !path_join3(p->stage_gen_dir, sizeof(p->stage_gen_dir), p->stage_dir, OX_GEN, "1") ||
        !path_join2(p->stage_data_dir, sizeof(p->stage_data_dir), p->stage_gen_dir, "data") ||
        !path_join2(p->stage_source, sizeof(p->stage_source), p->stage_source_dir, "source.vld") ||
        !path_join2(p->stage_track_tmp, sizeof(p->stage_track_tmp), p->stage_data_dir, "vitals.snt.tmp") ||
        !path_join2(p->stage_track, sizeof(p->stage_track), p->stage_data_dir, "vitals.snt") ||
        !path_join2(p->stage_gen_manifest, sizeof(p->stage_gen_manifest), p->stage_gen_dir, "manifest.json")) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }

    mkdir_one(p->stage_dir);
    mkdir_one(p->stage_source_dir);
    if (!path_join2(p->gen_parent, sizeof(p->gen_parent), p->stage_dir, OX_GEN)) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }
    mkdir_one(p->gen_parent);
    mkdir_one(p->stage_gen_dir);
    mkdir_one(p->stage_data_dir);

    if (!path_join2(p->stage_pointer, sizeof(p->stage_pointer), p->stage_dir, "recording.json")) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }
    cJSON *pending = cJSON_CreateObject();
    if (!pending) { free(p); return ESP_ERR_NO_MEM; }
    cJSON_AddStringToObject(pending, "schema", "somnotrace.oximetry.recording/1");
    cJSON_AddStringToObject(pending, "recording_id", recording_id);
    cJSON_AddNumberToObject(pending, "active_generation", 1);
    cJSON_AddStringToObject(pending, "state", "converting");
    cJSON_AddStringToObject(pending, "device_key", device_id);
    cJSON_AddStringToObject(pending, "input_path", source_path);
    cJSON_AddNumberToObject(pending, "start_epoch_ms", (double)start_ms);
    esp_err_t pending_err = write_json_atomic(p->stage_pointer, pending);
    cJSON_Delete(pending);
    if (pending_err != ESP_OK) { free(p); return pending_err; }

    uint32_t source_crc = 0;
    uint32_t track_crc = 0;
    uint64_t source_size = 0;
    bool source_ok;
    if (strcmp(source_path, p->stage_source) == 0)
        source_ok = file_crc_size(source_path, &source_crc, &source_size);
    else
        source_ok = copy_file_crc(source_path, p->stage_source, &source_crc, &source_size);
    if (!source_ok || source_size != (uint64_t)st.st_size ||
        !write_snt4_vld3(source_path, p->stage_track_tmp, start_ms, period_us, &count, &track_crc) ||
        (unlink(p->stage_track), rename(p->stage_track_tmp, p->stage_track) != 0) ||
        build_generation_manifest_vld3(p->stage_gen_manifest, device_id, recording_id,
                                       basename_safe(source_path), start_ms, end_ms,
                                       (uint32_t)source_size, source_crc, count, track_crc,
                                       period_us, &time_meta, &source_header) != ESP_OK) {
        ESP_LOGW(TAG, "convert_vld3 %s: conversion step failed", recording_id);
        unlink(p->stage_track_tmp);
        free(p);
        return ESP_FAIL;
    }

    cJSON *pointer = cJSON_CreateObject();
    if (!pointer) { free(p); return ESP_ERR_NO_MEM; }
    cJSON_AddStringToObject(pointer, "schema", "somnotrace.oximetry.recording/1");
    cJSON_AddStringToObject(pointer, "recording_id", recording_id);
    cJSON_AddNumberToObject(pointer, "active_generation", 1);
    cJSON_AddNumberToObject(pointer, "decoder_version", 2);
    cJSON_AddStringToObject(pointer, "state", "ready");
    cJSON_AddStringToObject(pointer, "device_key", device_id);
    cJSON_AddStringToObject(pointer, "noon_day", day);
    cJSON_AddNumberToObject(pointer, "start_epoch_ms", (double)start_ms);
    cJSON_AddNumberToObject(pointer, "end_epoch_ms", (double)end_ms);
    cJSON_AddStringToObject(pointer, "time_source", time_meta.source);
    cJSON_AddStringToObject(pointer, "time_confidence", time_meta.confidence);
    cJSON_AddBoolToObject(pointer, "uploadable",
                          time_meta.uploadable && source_header.declared_size_matches);
    if (time_meta.warning)
        cJSON_AddStringToObject(pointer, "warning", time_meta.warning);
    else if (!source_header.declared_size_matches)
        cJSON_AddStringToObject(pointer, "warning", "declared_size_mismatch");
    esp_err_t pe = write_json_atomic(p->stage_pointer, pointer);
    cJSON_Delete(pointer);
    if (pe != ESP_OK) { free(p); return pe; }

    p->replaced_path[0] = '\0';
    if (replace_existing) {
        if (snprintf(p->replaced_path, sizeof(p->replaced_path), "%s/%s-decoder-v1",
                     OX_QUARANTINE, recording_id) >= (int)sizeof(p->replaced_path) ||
            rename(p->final_dir, p->replaced_path) != 0) {
            ESP_LOGW(TAG, "preserve old recording %s failed: %s", p->final_dir, strerror(errno));
            free(p);
            return ESP_FAIL;
        }
    }
    mkdir_one(p->day_dir);
    if (rename(p->stage_dir, p->final_dir) != 0) {
        ESP_LOGW(TAG, "publish %s -> %s failed: %s", p->stage_dir, p->final_dir, strerror(errno));
        if (p->replaced_path[0]) rename(p->replaced_path, p->final_dir);
        free(p);
        return ESP_FAIL;
    }
    ret = ESP_OK;
    oximetry_http_invalidate_days_cache();
    /* Recording published: queue post-session sleep staging (no-op on stub
     * builds or when the queue is full). */
    somno_ml_enqueue_ring(recording_id);
    free(p);
    return ret;
}

static bool valid_recording_id(const char *id)
{
    return safe_component(id, OXIMETRY_CANONICAL_MAX_COMPONENT);
}

static esp_err_t build_generation_manifest(const char *path, const char *device_id,
                                           const char *recording_id,
                                           const char *source_name,
                                           int64_t start_ms, int64_t end_ms,
                                           uint32_t source_size, uint32_t source_crc,
                                           uint32_t sample_count, uint32_t period_us,
                                           uint32_t data_crc, uint8_t n_channels)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(root, "schema", "somnotrace.oximetry.generation/1");
    cJSON_AddStringToObject(root, "recording_id", recording_id);
    cJSON_AddNumberToObject(root, "generation", 1);
    cJSON_AddStringToObject(root, "state", "ready");
    cJSON_AddStringToObject(root, "terminal_reason", "completed");

    cJSON *device = cJSON_AddObjectToObject(root, "device");
    cJSON_AddStringToObject(device, "device_key", device_id);
    cJSON_AddStringToObject(device, "driver_id", "wellue_oxyii");
    cJSON_AddStringToObject(device, "format_id", "wellue_oxyii_format_a");

    cJSON *source = cJSON_AddArrayToObject(root, "source");
    cJSON *src = cJSON_CreateObject();
    char original_name[OXIMETRY_CANONICAL_MAX_COMPONENT];
    strlcpy(original_name, source_name, sizeof(original_name));
    size_t original_len = strlen(original_name);
    if (original_len > 4 && strcmp(original_name + original_len - 4, ".bin") == 0)
        original_name[original_len - 4] = '\0';
    cJSON_AddStringToObject(src, "original_name", original_name);
    cJSON_AddStringToObject(src, "stored_path", "source/source.bin");
    cJSON_AddStringToObject(src, "format_id", "wellue_oxyii_format_a");
    cJSON_AddNumberToObject(src, "size", source_size);
    cJSON_AddNumberToObject(src, "crc32", source_crc);
    cJSON_AddItemToArray(source, src);
    cJSON *exports = cJSON_AddArrayToObject(root, "exports");
    cJSON *vld = cJSON_CreateObject();
    char export_path[OXIMETRY_CANONICAL_MAX_COMPONENT + 32];
    snprintf(export_path, sizeof(export_path), "exports/sleephq/recording.vld");
    cJSON_AddStringToObject(vld, "id", "sleephq_vld3");
    cJSON_AddStringToObject(vld, "path", export_path);
    cJSON_AddStringToObject(vld, "format_id", "wellue_vld_v3");
    cJSON_AddItemToArray(exports, vld);

    cJSON *time = cJSON_AddObjectToObject(root, "time");
    char tz_name[64] = "UTC";
    time_sync_get_tz_name(tz_name, sizeof(tz_name));
    cJSON_AddStringToObject(time, "timezone", tz_name);
    cJSON_AddStringToObject(time, "device_clock_basis", "local_wall");
    cJSON_AddNumberToObject(time, "start_epoch_ms", (double)start_ms);
    cJSON_AddNumberToObject(time, "end_epoch_ms", (double)end_ms);
    cJSON_AddStringToObject(time, "source", "device_filename");
    cJSON_AddStringToObject(time, "confidence", "provisional");

    cJSON *tracks = cJSON_AddArrayToObject(root, "tracks");
    cJSON *track = cJSON_CreateObject();
    cJSON_AddStringToObject(track, "id", "vitals");
    cJSON_AddStringToObject(track, "format", "snt4");
    cJSON_AddStringToObject(track, "path", "data/vitals.snt");
    cJSON_AddStringToObject(track, "timing", "uniform");
    cJSON_AddNumberToObject(track, "period_num_us", period_us);
    cJSON_AddNumberToObject(track, "period_den", 1);
    cJSON_AddNumberToObject(track, "sample_count", sample_count);
    cJSON_AddNumberToObject(track, "data_crc32", data_crc);
    add_vitals_channels(track, n_channels);
    cJSON_AddItemToArray(tracks, track);

    cJSON *integrity = cJSON_AddObjectToObject(root, "integrity");
    cJSON_AddBoolToObject(integrity, "verified", true);
    cJSON_AddStringToObject(integrity, "source_validator", "oxyii_format_a_trailer");

    esp_err_t e = write_json_atomic(path, root);
    cJSON_Delete(root);
    return e;
}


/* Common staging/publish tail for Format-A sources.  `p` must have its
 * stage_* and final_* paths populated and `stage_source` written if
 * `source_is_staged` is true (or copied from `source_path` otherwise). */
static esp_err_t publish_format_a_package(convert_ctx_t *p,
                                          const char *device_id,
                                          const char *recording_id,
                                          const char *day,
                                          const char *source_name,
                                          const char *source_path,
                                          bool source_is_staged,
                                          const char *source_kind,
                                          const char *pi_s16_path,
                                          bool replace_existing,
                                          int64_t start_utc_ms,
                                          uint32_t period_us,
                                          uint32_t expected_source_size)
{
    uint32_t count = (expected_source_size - OX_SOURCE_HEADER - OX_SOURCE_TRAILER) / 3;
    int64_t end_ms = start_utc_ms + (count > 1 ? (int64_t)(count - 1) * (int64_t)(period_us / 1000) : 0);

    if (!path_join2(p->stage_pointer, sizeof(p->stage_pointer), p->stage_dir, "recording.json")) {
        return ESP_ERR_INVALID_SIZE;
    }
    cJSON *pending = cJSON_CreateObject();
    if (!pending) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(pending, "schema", "somnotrace.oximetry.recording/1");
    cJSON_AddStringToObject(pending, "recording_id", recording_id);
    cJSON_AddNumberToObject(pending, "active_generation", 1);
    cJSON_AddStringToObject(pending, "state", "converting");
    cJSON_AddStringToObject(pending, "device_key", device_id);
    cJSON_AddStringToObject(pending, "input_path", source_path);
    cJSON_AddNumberToObject(pending, "start_epoch_ms", (double)start_utc_ms);
    esp_err_t pending_err = write_json_atomic(p->stage_pointer, pending);
    cJSON_Delete(pending);
    if (pending_err != ESP_OK) return pending_err;

    uint32_t source_crc = 0;
    uint32_t track_crc = 0;
    uint64_t source_size = 0;
    bool source_ok = (source_is_staged || strcmp(source_path, p->stage_source) == 0)
        ? file_crc_size(p->stage_source, &source_crc, &source_size)
        : copy_file_crc(source_path, p->stage_source, &source_crc, &source_size);
    uint8_t n_channels = pi_s16_path ? OXIMETRY_CANONICAL_VITALS_CHANNELS_PI
                                     : OXIMETRY_CANONICAL_VITALS_CHANNELS;
    if (!source_ok || source_size != expected_source_size ||
        !write_snt4_format_a(p->stage_source, p->stage_track_tmp, start_utc_ms, period_us,
                             pi_s16_path, &count, &track_crc) ||
        (unlink(p->stage_track), rename(p->stage_track_tmp, p->stage_track) != 0) ||
        build_generation_manifest(p->stage_gen_manifest, device_id, recording_id,
                                  source_name, start_utc_ms, end_ms,
                                  (uint32_t)source_size, source_crc, count, period_us,
                                  track_crc, n_channels) != ESP_OK) {
        ESP_LOGW(TAG, "convert %s: conversion step failed", recording_id);
        unlink(p->stage_track_tmp);
        return ESP_FAIL;
    }
    if (pi_s16_path) unlink(pi_s16_path);

    cJSON *pointer = cJSON_CreateObject();
    if (!pointer) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(pointer, "schema", "somnotrace.oximetry.recording/1");
    cJSON_AddStringToObject(pointer, "recording_id", recording_id);
    cJSON_AddNumberToObject(pointer, "active_generation", 1);
    cJSON_AddStringToObject(pointer, "state", "ready");
    cJSON_AddStringToObject(pointer, "source_kind",
                            source_kind ? source_kind : "device_file");
    cJSON_AddStringToObject(pointer, "device_key", device_id);
    cJSON_AddStringToObject(pointer, "noon_day", day);
    cJSON_AddNumberToObject(pointer, "start_epoch_ms", (double)start_utc_ms);
    cJSON_AddNumberToObject(pointer, "end_epoch_ms", (double)end_ms);
    esp_err_t pe = write_json_atomic(p->stage_pointer, pointer);
    cJSON_Delete(pointer);
    if (pe != ESP_OK) return pe;

    p->replaced_path[0] = '\0';
    if (replace_existing) {
        if (snprintf(p->replaced_path, sizeof(p->replaced_path), "%s/%s-live-fallback",
                     OX_QUARANTINE, recording_id) >= (int)sizeof(p->replaced_path)) {
            return ESP_ERR_INVALID_SIZE;
        }
        rm_tree(p->replaced_path, 5);
        if (rename(p->final_dir, p->replaced_path) != 0) {
            ESP_LOGW(TAG, "preserve fallback %s failed: %s", p->final_dir, strerror(errno));
            return ESP_FAIL;
        }
    }

    /* The stage and final directory are on the same FAT volume.  The root
     * pointer is written before publication and is the final readiness gate.
     * Create p->day_dir here (only after staging succeeded) so a failed
     * conversion never leaves an empty YYYYMMDD folder under OX_RECORDINGS. */
    mkdir_one(p->day_dir);
    if (rename(p->stage_dir, p->final_dir) != 0) {
        ESP_LOGW(TAG, "publish %s -> %s failed: %s", p->stage_dir, p->final_dir, strerror(errno));
        if (p->replaced_path[0]) rename(p->replaced_path, p->final_dir);
        return ESP_FAIL;
    }
    if (p->replaced_path[0]) {
        rm_tree(p->replaced_path, 5);
        ESP_LOGI(TAG, "real ring recording %s replaced live fallback", recording_id);
    }
    oximetry_http_invalidate_days_cache();
    /* Recording published: queue post-session sleep staging (no-op on stub
     * builds or when the queue is full). */
    somno_ml_enqueue_ring(recording_id);
    return ESP_OK;
}

static esp_err_t prepare_format_a_stage(const char *recording_id,
                                        int64_t start_utc_ms,
                                        int64_t incoming_dur_ms,
                                        bool allow_replace_fallback,
                                        char out_day[9],
                                        convert_ctx_t **out_ctx,
                                        bool *out_already_ready,
                                        bool *out_replace_existing)
{
    *out_ctx = NULL;
    *out_already_ready = false;
    *out_replace_existing = false;
    if (!day_for_epoch(start_utc_ms, out_day)) return ESP_ERR_INVALID_ARG;
    char existing_day[9];
    if (find_recording_day(recording_id, existing_day) && strcmp(existing_day, out_day) != 0) {
        ESP_LOGW(TAG, "convert %s: already filed under %s (computed %s) — using existing dir",
                 recording_id, existing_day, out_day);
        memcpy(out_day, existing_day, 9);
    }

    convert_ctx_t *p = heap_caps_malloc(sizeof(*p), MALLOC_CAP_SPIRAM);
    if (!p) p = malloc(sizeof(*p));
    if (!p) return ESP_ERR_NO_MEM;

    if (!path_join3(p->final_dir, sizeof(p->final_dir), OX_RECORDINGS, out_day, recording_id) ||
        !path_join2(p->final_pointer, sizeof(p->final_pointer), p->final_dir, "recording.json")) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }

    cJSON *existing = read_json_file(p->final_pointer);
    if (existing) {
        bool can_replace = false;
        if (allow_replace_fallback) {
            cJSON *sk = cJSON_GetObjectItemCaseSensitive(existing, "source_kind");
            cJSON *js = cJSON_GetObjectItemCaseSensitive(existing, "start_epoch_ms");
            cJSON *je = cJSON_GetObjectItemCaseSensitive(existing, "end_epoch_ms");
            if (cJSON_IsString(sk) && sk->valuestring &&
                strcmp(sk->valuestring, "live_metrics_fallback") == 0) {
                int64_t ex_dur = (cJSON_IsNumber(js) && cJSON_IsNumber(je))
                    ? (int64_t)(je->valuedouble - js->valuedouble) : 0;
                if (ex_dur <= 0 || incoming_dur_ms * 10 >= ex_dur * 8 ||
                    ex_dur - incoming_dur_ms <= 60000) {
                    can_replace = true;
                }
            }
        }
        cJSON_Delete(existing);
        if (!can_replace) {
            free(p);
            *out_already_ready = true;
            return ESP_OK;
        }
        *out_replace_existing = true;
    }

    if (!path_join2(p->day_dir, sizeof(p->day_dir), OX_RECORDINGS, out_day) ||
        !path_join2(p->stage_dir, sizeof(p->stage_dir), OX_STAGING, recording_id) ||
        !path_join2(p->stage_source_dir, sizeof(p->stage_source_dir), p->stage_dir, "source") ||
        !path_join3(p->stage_gen_dir, sizeof(p->stage_gen_dir), p->stage_dir, OX_GEN, "1") ||
        !path_join2(p->stage_data_dir, sizeof(p->stage_data_dir), p->stage_gen_dir, "data") ||
        !path_join2(p->stage_source, sizeof(p->stage_source), p->stage_source_dir, "source.bin") ||
        !path_join2(p->stage_track_tmp, sizeof(p->stage_track_tmp), p->stage_data_dir, "vitals.snt.tmp") ||
        !path_join2(p->stage_track, sizeof(p->stage_track), p->stage_data_dir, "vitals.snt") ||
        !path_join2(p->stage_gen_manifest, sizeof(p->stage_gen_manifest), p->stage_gen_dir, "manifest.json") ||
        !path_join2(p->gen_parent, sizeof(p->gen_parent), p->stage_dir, OX_GEN)) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }

    if (*out_replace_existing) rm_tree(p->stage_dir, 5);
    mkdir_one(p->stage_dir);
    mkdir_one(p->stage_source_dir);
    mkdir_one(p->gen_parent);
    mkdir_one(p->stage_gen_dir);
    mkdir_one(p->stage_data_dir);
    *out_ctx = p;
    return ESP_OK;
}

static bool recording_overlaps_window(cJSON *ptr, const char *device_id,
                                      int64_t start_ms, int64_t end_ms,
                                      bool require_live_fallback,
                                      int min_pct)
{
    if (!ptr || !device_id) return false;
    cJSON *st_j = cJSON_GetObjectItemCaseSensitive(ptr, "state");
    cJSON *dk = cJSON_GetObjectItemCaseSensitive(ptr, "device_key");
    if (!cJSON_IsString(st_j) || strcmp(st_j->valuestring, "ready") != 0 ||
        !cJSON_IsString(dk) || strcmp(dk->valuestring, device_id) != 0)
        return false;
    if (require_live_fallback) {
        cJSON *sk = cJSON_GetObjectItemCaseSensitive(ptr, "source_kind");
        if (!cJSON_IsString(sk) || strcmp(sk->valuestring, "live_metrics_fallback") != 0)
            return false;
    }
    cJSON *js = cJSON_GetObjectItemCaseSensitive(ptr, "start_epoch_ms");
    cJSON *je = cJSON_GetObjectItemCaseSensitive(ptr, "end_epoch_ms");
    if (!cJSON_IsNumber(js) || !cJSON_IsNumber(je)) return false;
    int64_t cs = (int64_t)js->valuedouble;
    int64_t ce = (int64_t)je->valuedouble;
    if (ce < cs) ce = cs;
    int64_t ov_start = cs > start_ms ? cs : start_ms;
    int64_t ov_end = ce < end_ms ? ce : end_ms;
    int64_t overlap = ov_end - ov_start;
    if (overlap <= 0) return false;
    int64_t ref_dur = require_live_fallback ? (ce - cs) : (end_ms - start_ms);
    if (ref_dur <= 0) return true;
    return overlap * 100 >= ref_dur * min_pct || ref_dur - overlap <= 60000;
}

static void retire_overlapping_live_fallbacks(const char *device_id, const char *day,
                                              const char *new_id,
                                              int64_t new_start_ms, int64_t new_end_ms)
{
    char day_path[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, day)) return;
    DIR *d = opendir(day_path);
    if (!d) return;
    char *cand_dir = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    char *ptr_path = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    if (cand_dir && ptr_path) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!safe_component(e->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
            if (strcmp(e->d_name, new_id) == 0) continue;
            if (!path_join2(cand_dir, OXIMETRY_CANONICAL_MAX_PATH, day_path, e->d_name) ||
                !path_join2(ptr_path, OXIMETRY_CANONICAL_MAX_PATH, cand_dir, "recording.json"))
                continue;
            cJSON *ptr = read_json_file(ptr_path);
            bool drop = recording_overlaps_window(ptr, device_id,
                                                  new_start_ms, new_end_ms,
                                                  true, 80);
            cJSON_Delete(ptr);
            if (drop) {
                ESP_LOGI(TAG, "real ring recording %s supersedes live fallback %s — removing fallback",
                         new_id, e->d_name);
                rm_tree(cand_dir, 5);
            }
        }
    }
    free(cand_dir);
    free(ptr_path);
    closedir(d);
}

static void cleanup_superseded_staging(const char *recording_id)
{
    if (!recording_id || !recording_id[0]) return;
    char stage_dir[OXIMETRY_CANONICAL_MAX_PATH];
    if (path_join2(stage_dir, sizeof(stage_dir), OX_STAGING, recording_id)) {
        rm_tree(stage_dir, 5);
    }
}

/* Return true when existing Live PPG recording(s) on ``day`` already cover
 * >= 80% of [start_ms, end_ms] (or leave < 30 s uncovered).
 *
 * The ring's internal flash file opens ~8-11 s later than BLE Live PPG and
 * produces a different recording_id. Merging all overlapping Live PPG segments
 * avoids double-counting multi-session coverage while still keeping the ring's
 * flash copy whenever Live PPG dropped mid-night (<80% coverage). */
static bool has_covering_live_ppg(const char *device_id, const char *day,
                                  int64_t start_ms, int64_t end_ms)
{
    if (!device_id || !device_id[0] || !day || !day[0]) return false;
    if (end_ms < start_ms) end_ms = start_ms;
    int64_t incoming_dur_ms = end_ms - start_ms;

    char day_path[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, day)) return false;
    DIR *d = opendir(day_path);
    if (!d) return false;

    typedef struct { int64_t s; int64_t e; } span_ms_t;
    enum { MAX_SPANS = 32 };
    span_ms_t spans[MAX_SPANS];
    size_t n_spans = 0;

    char *cand_dir = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    char *ptr_path = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    if (cand_dir && ptr_path) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!safe_component(e->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
            if (!path_join2(cand_dir, OXIMETRY_CANONICAL_MAX_PATH, day_path, e->d_name) ||
                !path_join2(ptr_path, OXIMETRY_CANONICAL_MAX_PATH, cand_dir, "recording.json"))
                continue;
            cJSON *ptr = read_json_file(ptr_path);
            if (!ptr) continue;
            cJSON *st_j = cJSON_GetObjectItemCaseSensitive(ptr, "state");
            cJSON *dk = cJSON_GetObjectItemCaseSensitive(ptr, "device_key");
            cJSON *sk = cJSON_GetObjectItemCaseSensitive(ptr, "source_kind");
            cJSON *js = cJSON_GetObjectItemCaseSensitive(ptr, "start_epoch_ms");
            cJSON *je = cJSON_GetObjectItemCaseSensitive(ptr, "end_epoch_ms");
            if (cJSON_IsString(st_j) && strcmp(st_j->valuestring, "ready") == 0 &&
                cJSON_IsString(dk) && strcmp(dk->valuestring, device_id) == 0 &&
                cJSON_IsString(sk) && strcmp(sk->valuestring, "live_ppg") == 0 &&
                cJSON_IsNumber(js) && cJSON_IsNumber(je)) {
                int64_t cs = (int64_t)js->valuedouble;
                int64_t ce = (int64_t)je->valuedouble;
                int64_t ov_s = cs > start_ms ? cs : start_ms;
                int64_t ov_e = ce < end_ms ? ce : end_ms;
                if (ov_e > ov_s && n_spans < MAX_SPANS) {
                    spans[n_spans].s = ov_s;
                    spans[n_spans].e = ov_e;
                    n_spans++;
                } else if (incoming_dur_ms <= 0 && cs == start_ms && n_spans < MAX_SPANS) {
                    spans[n_spans].s = cs;
                    spans[n_spans].e = ce;
                    n_spans++;
                }
            }
            cJSON_Delete(ptr);
        }
    }
    free(cand_dir);
    free(ptr_path);
    closedir(d);

    if (n_spans == 0) return false;
    if (incoming_dur_ms <= 0) return true;

    for (size_t i = 0; i < n_spans; i++) {
        for (size_t j = i + 1; j < n_spans; j++) {
            if (spans[j].s < spans[i].s ||
                (spans[j].s == spans[i].s && spans[j].e < spans[i].e)) {
                span_ms_t tmp = spans[i];
                spans[i] = spans[j];
                spans[j] = tmp;
            }
        }
    }
    int64_t cur_s = spans[0].s;
    int64_t cur_e = spans[0].e;
    int64_t covered_ms = 0;
    for (size_t i = 1; i < n_spans; i++) {
        if (spans[i].s <= cur_e) {
            if (spans[i].e > cur_e) cur_e = spans[i].e;
        } else {
            covered_ms += (cur_e - cur_s);
            cur_s = spans[i].s;
            cur_e = spans[i].e;
        }
    }
    covered_ms += (cur_e - cur_s);
    return covered_ms * 100 >= incoming_dur_ms * 80 ||
           (incoming_dur_ms - covered_ms) < 30000;
}

static void retire_overlapping_lower_fidelity(const char *device_id, const char *day,
                                              const char *new_id,
                                              int64_t new_start_ms, int64_t new_end_ms)
{
    char day_path[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, day)) return;
    DIR *d = opendir(day_path);
    if (!d) return;
    char *cand_dir = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    char *ptr_path = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    if (cand_dir && ptr_path) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!safe_component(e->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
            if (strcmp(e->d_name, new_id) == 0) continue;
            if (!path_join2(cand_dir, OXIMETRY_CANONICAL_MAX_PATH, day_path, e->d_name) ||
                !path_join2(ptr_path, OXIMETRY_CANONICAL_MAX_PATH, cand_dir, "recording.json"))
                continue;
            cJSON *ptr = read_json_file(ptr_path);
            bool drop = false;
            if (ptr) {
                cJSON *sk = cJSON_GetObjectItemCaseSensitive(ptr, "source_kind");
                bool is_live_ppg = cJSON_IsString(sk) && strcmp(sk->valuestring, "live_ppg") == 0;
                cJSON *st_j = cJSON_GetObjectItemCaseSensitive(ptr, "state");
                cJSON *dk = cJSON_GetObjectItemCaseSensitive(ptr, "device_key");
                cJSON *js = cJSON_GetObjectItemCaseSensitive(ptr, "start_epoch_ms");
                cJSON *je = cJSON_GetObjectItemCaseSensitive(ptr, "end_epoch_ms");
                if (!is_live_ppg &&
                    cJSON_IsString(st_j) && strcmp(st_j->valuestring, "ready") == 0 &&
                    cJSON_IsString(dk) && strcmp(dk->valuestring, device_id) == 0 &&
                    cJSON_IsNumber(js) && cJSON_IsNumber(je)) {
                    int64_t cs = (int64_t)js->valuedouble;
                    int64_t ce = (int64_t)je->valuedouble;
                    if (ce < cs) ce = cs;
                    int64_t cdur = ce - cs;
                    int64_t ov_s = cs > new_start_ms ? cs : new_start_ms;
                    int64_t ov_e = ce < new_end_ms ? ce : new_end_ms;
                    int64_t cov = ov_e > ov_s ? (ov_e - ov_s) : 0;
                    if (cdur <= 0 || (cov > 0 && (cov * 100 >= cdur * 80 || (cdur - cov) < 30000)))
                        drop = true;
                }
                cJSON_Delete(ptr);
            }
            if (drop) {
                ESP_LOGI(TAG, "live_ppg %s supersedes lower-fidelity recording %s — removing",
                         new_id, e->d_name);
                rm_tree(cand_dir, 5);
            }
        }
    }
    free(cand_dir);
    free(ptr_path);
    closedir(d);
}

bool oximetry_canonical_has_overlapping_recording(const char *device_id,
                                                  int64_t start_utc_ms,
                                                  int64_t end_utc_ms)
{
    if (!sd_storage_is_ready() || !device_id || !device_id[0] || start_utc_ms <= 0)
        return false;
    if (end_utc_ms < start_utc_ms) end_utc_ms = start_utc_ms;
    char day[9];
    if (!day_for_epoch(start_utc_ms, day)) return false;
    char day_path[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, day)) return false;
    DIR *d = opendir(day_path);
    if (!d) return false;
    bool found = false;
    char *cand_dir = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    char *ptr_path = malloc(OXIMETRY_CANONICAL_MAX_PATH);
    if (cand_dir && ptr_path) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!safe_component(e->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
            if (!path_join2(cand_dir, OXIMETRY_CANONICAL_MAX_PATH, day_path, e->d_name) ||
                !path_join2(ptr_path, OXIMETRY_CANONICAL_MAX_PATH, cand_dir, "recording.json"))
                continue;
            cJSON *ptr = read_json_file(ptr_path);
            found = recording_overlaps_window(ptr, device_id,
                                              start_utc_ms, end_utc_ms,
                                              false, 50);
            cJSON_Delete(ptr);
            if (found) break;
        }
    }
    free(cand_dir);
    free(ptr_path);
    closedir(d);
    return found;
}

esp_err_t oximetry_canonical_convert_format_a(const char *device_id,
                                               const char *recording_id,
                                               const char *source_path,
                                               int64_t start_utc_ms)
{
    if (!sd_storage_is_ready() || !safe_component(device_id, OXIMETRY_CANONICAL_MAX_COMPONENT) ||
        !valid_recording_id(recording_id) || !source_path ||
        !source_complete_format_a(source_path))
        return ESP_ERR_INVALID_ARG;
    if (oximetry_canonical_ensure_dirs() != ESP_OK) return ESP_FAIL;

    /* 0 is what every filename parser returns for "not a time".  day_for_epoch()
     * would label it 1970-01-01 and the timeline would start there. */
    if (start_utc_ms <= 0) return ESP_ERR_INVALID_ARG;

    struct stat st;
    if (stat(source_path, &st) != 0 || st.st_size > OXIMETRY_CANONICAL_MAX_SOURCE_BYTES)
        return ESP_ERR_INVALID_SIZE;
    uint32_t count = (uint32_t)(((uint64_t)st.st_size - OX_SOURCE_HEADER - OX_SOURCE_TRAILER) / 3);

    /* Prefer what the file says about itself over what its size implies. The
     * interval is a device setting, so 1 Hz is a default and not a law; and a
     * stated count that disagrees with the body length is a truncation the
     * size alone cannot reveal. Neither is fatal - the body remains the
     * authority for how many samples were actually read - but a silent
     * disagreement is exactly the kind that surfaces months later. */
    oxyii_trailer_t trailer;
    uint32_t period_us = 1000000;
    if (read_format_a_trailer(source_path, &trailer)) {
        period_us = trailer.period_us;
        if (!trailer.interval_valid)
            ESP_LOGW(TAG, "convert %s: trailer interval %u implausible, assuming 1 Hz",
                     recording_id, (unsigned)trailer.interval_s);
        if (trailer.sample_count != count)
            ESP_LOGW(TAG, "convert %s: trailer states %u samples, body holds %u",
                     recording_id, (unsigned)trailer.sample_count, (unsigned)count);
    } else {
        ESP_LOGW(TAG, "convert %s: trailer unreadable, assuming 1 Hz", recording_id);
    }

    int64_t dur_ms = count > 1 ? (int64_t)(count - 1) * (int64_t)(period_us / 1000) : 0;
    char chk_day[9];
    if (day_for_epoch(start_utc_ms, chk_day) &&
        has_covering_live_ppg(device_id, chk_day, start_utc_ms, start_utc_ms + dur_ms)) {
        ESP_LOGI(TAG, "format_a convert skipped %s (covered by live_ppg recording on %s)",
                 recording_id, chk_day);
        cleanup_superseded_staging(recording_id);
        return ESP_OK;
    }

    char day[9];
    convert_ctx_t *p = NULL;
    bool already_ready = false;
    bool replace_existing = false;
    esp_err_t prep = prepare_format_a_stage(recording_id, start_utc_ms, dur_ms,
                                            true, day, &p, &already_ready,
                                            &replace_existing);
    if (prep != ESP_OK || already_ready) return prep;

    esp_err_t ret = publish_format_a_package(p, device_id, recording_id, day,
                                             basename_safe(source_path), source_path,
                                             false, "device_file", NULL, replace_existing,
                                             start_utc_ms, period_us,
                                             (uint32_t)st.st_size);
    free(p);
    if (ret == ESP_OK) {
        retire_overlapping_live_fallbacks(device_id, day, recording_id,
                                          start_utc_ms, start_utc_ms + dur_ms);
    }
    return ret;
}

static bool filter_live_bin_spo2_warmup(FILE *bin, uint32_t count)
{
    if (count < 20u) return true;
    if (fseek(bin, OX_SOURCE_HEADER, SEEK_SET) != 0) return false;

    uint32_t i = 0u;
    uint32_t gap_run = 0u;
    bool seen_initial = false;
    uint8_t buf[128 * 3];
    uint32_t buf_base = 0u;
    uint32_t buf_len = 0u;

    while (i < count) {
        if (buf_len == 0u || i < buf_base || i >= buf_base + buf_len) {
            if (fseek(bin, (long)OX_SOURCE_HEADER + (long)i * 3L, SEEK_SET) != 0)
                return false;
            uint32_t want = count - i;
            if (want > 128u) want = 128u;
            if (fread(buf, 3, want, bin) != want) return false;
            buf_base = i;
            buf_len = want;
        }
        uint8_t spo2 = buf[(i - buf_base) * 3u];
        if (spo2 == 0u || spo2 > 100u) {
            seen_initial = true;
            gap_run++;
            i++;
            continue;
        }
        bool candidate = (!seen_initial && i <= 15u) || (gap_run >= 10u);
        seen_initial = true;
        gap_run = 0u;
        if (!candidate) {
            i++;
            continue;
        }

        size_t win_n = count - i;
        if (win_n > 105u) win_n = 105u;
        uint8_t win_recs[105 * 3];
        uint8_t win_spo2[105];
        if (fseek(bin, (long)OX_SOURCE_HEADER + (long)i * 3L, SEEK_SET) != 0 ||
            fread(win_recs, 3, win_n, bin) != win_n) {
            return false;
        }
        for (size_t k = 0u; k < win_n; k++) {
            win_spo2[k] = win_recs[k * 3u];
        }
        size_t masked = oxyii_mask_spo2_warmup_window(win_spo2, win_n);
        if (masked > 0u) {
            for (size_t k = 0u; k < masked; k++) {
                win_recs[k * 3u] = 0xffu;
            }
            if (fseek(bin, (long)OX_SOURCE_HEADER + (long)i * 3L, SEEK_SET) != 0 ||
                fwrite(win_recs, 3, masked, bin) != masked ||
                fflush(bin) != 0) {
                return false;
            }
            buf_len = 0u;
            i += (uint32_t)masked;
        } else {
            i++;
        }
    }
    return true;
}

esp_err_t oximetry_canonical_convert_live_metrics(const char *device_id,
                                                  const char *recording_id,
                                                  const char *metrics_csv_path,
                                                  int64_t start_utc_ms)
{
    if (!sd_storage_is_ready() || !safe_component(device_id, OXIMETRY_CANONICAL_MAX_COMPONENT) ||
        !valid_recording_id(recording_id) || !metrics_csv_path || start_utc_ms <= 0)
        return ESP_ERR_INVALID_ARG;
    if (oximetry_canonical_ensure_dirs() != ESP_OK) return ESP_FAIL;

    /* Short-circuit if this recording_id is already published anywhere. */
    char existing_day[9];
    if (find_recording_day(recording_id, existing_day)) {
        char existing_ptr[OXIMETRY_CANONICAL_MAX_PATH];
        if (path_join4(existing_ptr, sizeof(existing_ptr),
                       OX_RECORDINGS, existing_day, recording_id, "recording.json")) {
            cJSON *ex = read_json_file(existing_ptr);
            if (ex) {
                cJSON_Delete(ex);
                return ESP_OK;
            }
        }
    }

    convert_ctx_t *p = heap_caps_calloc(1, sizeof(*p), MALLOC_CAP_SPIRAM);
    if (!p) p = calloc(1, sizeof(*p));
    if (!p) return ESP_ERR_NO_MEM;

    if (!path_join2(p->stage_dir, sizeof(p->stage_dir), OX_STAGING, recording_id) ||
        !path_join2(p->stage_source_dir, sizeof(p->stage_source_dir), p->stage_dir, "source") ||
        !path_join2(p->gen_parent, sizeof(p->gen_parent), p->stage_dir, OX_GEN) ||
        !path_join3(p->stage_gen_dir, sizeof(p->stage_gen_dir), p->stage_dir, OX_GEN, "1") ||
        !path_join2(p->stage_data_dir, sizeof(p->stage_data_dir), p->stage_gen_dir, "data") ||
        !path_join2(p->stage_source, sizeof(p->stage_source), p->stage_source_dir, "source.bin") ||
        !path_join2(p->stage_track_tmp, sizeof(p->stage_track_tmp), p->stage_data_dir, "vitals.snt.tmp") ||
        !path_join2(p->stage_track, sizeof(p->stage_track), p->stage_data_dir, "vitals.snt") ||
        !path_join2(p->stage_gen_manifest, sizeof(p->stage_gen_manifest), p->stage_gen_dir, "manifest.json") ||
        !path_join2(p->pi_tmp, sizeof(p->pi_tmp), p->stage_data_dir, "pi.tmp")) {
        free(p);
        return ESP_ERR_INVALID_SIZE;
    }

    rm_tree(p->stage_dir, 5);
    mkdir_one(p->stage_dir);
    mkdir_one(p->stage_source_dir);
    mkdir_one(p->gen_parent);
    mkdir_one(p->stage_gen_dir);
    mkdir_one(p->stage_data_dir);

    FILE *csv = fopen(metrics_csv_path, "r");
    FILE *bin = fopen(p->stage_source, "w+b");
    FILE *pi_f = fopen(p->pi_tmp, "wb");
    if (!csv || !bin || !pi_f) {
        if (csv) fclose(csv);
        if (bin) fclose(bin);
        if (pi_f) fclose(pi_f);
        rm_tree(p->stage_dir, 5);
        free(p);
        return ESP_FAIL;
    }

    static const uint8_t hdr10[OX_SOURCE_HEADER] =
        { 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00 };
    oxyii_stats_init(&p->stats_acc, hdr10, sizeof(hdr10));
    bool ok = fwrite(hdr10, 1, sizeof(hdr10), bin) == sizeof(hdr10);
    uint32_t count = 0;
    int64_t prev_sec = -1;
    int64_t first_csv_sec = -1;
    int64_t lead_skip_s = 0;
    uint8_t prev_rec3[3] = { 0xff, 0xff, 0x00 };
    int16_t prev_pi_x100 = OXIMETRY_CANONICAL_SNT_MISSING;
    char line[256];
    bool first = true;
    while (ok && fgets(line, sizeof(line), csv)) {
        if (first) {
            first = false;
            if (strncmp(line, "unix_ts", 7) == 0) continue;
        }
        double ts = 0.0;
        unsigned pkt = 0, state_u = 0, rec_flag = 0, spo2_u = 0, hr_u = 0, mot_u = 0;
        unsigned mot2_u = 0, pi_raw_u = 0, bat_u = 0, ppg_cnt_u = 0;
        int nf = sscanf(line, "%lf,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                        &ts, &pkt, &state_u, &rec_flag, &spo2_u, &hr_u, &mot_u,
                        &mot2_u, &pi_raw_u, &bat_u, &ppg_cnt_u);
        if (nf < 7) continue;
        int64_t cur_sec = (int64_t)ts;
        if (first_csv_sec < 0) first_csv_sec = cur_sec;
        uint8_t rec3[3];
        rec3[0] = (spo2_u > 0 && spo2_u <= 100) ? (uint8_t)spo2_u : 0xff;
        rec3[1] = (hr_u > 0 && hr_u <= 250) ? (uint8_t)hr_u : 0xff;
        rec3[2] = (mot_u <= 255) ? (uint8_t)mot_u : 255;
        if (count == 0 && rec3[0] == 0xff && rec3[1] == 0xff) continue;
        if (prev_sec >= 0 && cur_sec <= prev_sec) continue;
        if (count == 0 && first_csv_sec >= 0 && cur_sec > first_csv_sec) {
            lead_skip_s = cur_sec - first_csv_sec;
        }
        if (prev_sec >= 0 && cur_sec > prev_sec + 1) {
            int64_t gap = cur_sec - prev_sec - 1;
            if (gap > 3600) gap = 3600;
            uint8_t pad[3] = { 0xff, 0xff, 0x00 };
            int16_t pi_pad = OXIMETRY_CANONICAL_SNT_MISSING;
            if (gap == 1) {
                /* Hold SpO2/HR/PI across a single-second BLE poll slip; zero motion. */
                pad[0] = prev_rec3[0];
                pad[1] = prev_rec3[1];
                pi_pad = prev_pi_x100;
            }
            for (int64_t g = 0; g < gap; g++) {
                if (fwrite(pad, 1, sizeof(pad), bin) != sizeof(pad) ||
                    fwrite(&pi_pad, sizeof(pi_pad), 1, pi_f) != 1) {
                    ok = false;
                    break;
                }
                count++;
            }
            if (!ok) break;
        }

        int16_t pi_x100 = OXIMETRY_CANONICAL_SNT_MISSING;
        if (nf >= 9 && pi_raw_u > 0 && pi_raw_u <= 255) {
            pi_x100 = (int16_t)(pi_raw_u * 10u);
        }

        if (fwrite(rec3, 1, sizeof(rec3), bin) != sizeof(rec3) ||
            fwrite(&pi_x100, sizeof(pi_x100), 1, pi_f) != 1) {
            ok = false;
            break;
        }
        prev_sec = cur_sec;
        memcpy(prev_rec3, rec3, sizeof(prev_rec3));
        prev_pi_x100 = pi_x100;
        count++;
    }
    fclose(csv);

    uint32_t valid_post_warmup = 0;
    if (ok && count > 0) {
        if (!filter_live_bin_spo2_warmup(bin, count)) {
            ok = false;
        } else {
            oxyii_stats_init(&p->stats_acc, hdr10, sizeof(hdr10));
            if (fseek(bin, OX_SOURCE_HEADER, SEEK_SET) != 0) ok = false;
            uint32_t rem = count;
            uint8_t sbuf[128 * 3];
            while (ok && rem > 0u) {
                uint32_t chunk = rem > 128u ? 128u : rem;
                if (fread(sbuf, 3, chunk, bin) != chunk) {
                    ok = false;
                    break;
                }
                for (uint32_t j = 0u; j < chunk; j++) {
                    const uint8_t *r = &sbuf[j * 3u];
                    oxyii_stats_feed(&p->stats_acc, r[0], r[1], r[2]);
                    if ((r[0] > 0u && r[0] <= 100u) || (r[1] > 0u && r[1] <= 250u))
                        valid_post_warmup++;
                }
                rem -= chunk;
            }
            if (valid_post_warmup == 0u) ok = false;
            if (ok && fseek(bin, (long)OX_SOURCE_HEADER + (long)count * 3L, SEEK_SET) != 0) {
                ok = false;
            }
        }
    }

    if (ok && count > 0) {
        uint8_t trailer[OX_SOURCE_TRAILER];
        uint32_t wall_ts = oximetry_filename_wall_epoch_s(recording_id);
        if (wall_ts > 0 && lead_skip_s > 0 && lead_skip_s <= 86400)
            wall_ts += (uint32_t)lead_skip_s;
        oxyii_trailer_stats_t stats;
        oxyii_stats_finish(&p->stats_acc, &stats);
        oxyii_trailer_build_with_stats(trailer, wall_ts, count, 1u, &stats);
        if (fwrite(trailer, 1, sizeof(trailer), bin) != sizeof(trailer) ||
            fflush(bin) != 0 || fsync(fileno(bin)) != 0 ||
            fflush(pi_f) != 0)
            ok = false;
    } else {
        ok = false;
    }
    if (fclose(bin) != 0) ok = false;
    if (fclose(pi_f) != 0) ok = false;

    int64_t eff_start_utc_ms = start_utc_ms + lead_skip_s * 1000LL;
    char day[9];
    if (!ok || !day_for_epoch(eff_start_utc_ms, day) ||
        !path_join2(p->day_dir, sizeof(p->day_dir), OX_RECORDINGS, day) ||
        !path_join3(p->final_dir, sizeof(p->final_dir), OX_RECORDINGS, day, recording_id) ||
        !path_join2(p->final_pointer, sizeof(p->final_pointer), p->final_dir, "recording.json")) {
        rm_tree(p->stage_dir, 5);
        free(p);
        return ESP_FAIL;
    }

    cJSON *existing = read_json_file(p->final_pointer);
    if (existing) {
        cJSON_Delete(existing);
        rm_tree(p->stage_dir, 5);
        free(p);
        return ESP_OK;
    }

    uint32_t expected_size = OX_SOURCE_HEADER + count * 3u + OX_SOURCE_TRAILER;
    esp_err_t ret = publish_format_a_package(p, device_id, recording_id, day,
                                             recording_id, metrics_csv_path,
                                             true, "live_ppg", p->pi_tmp,
                                             false,
                                             eff_start_utc_ms, 1000000u,
                                             expected_size);
    if (ret != ESP_OK) {
        rm_tree(p->stage_dir, 5);
    }
    free(p);
    if (ret == ESP_OK) {
        int64_t eff_end_ms = eff_start_utc_ms + (count > 1 ? (int64_t)(count - 1) * 1000LL : 0);
        retire_overlapping_lower_fidelity(device_id, day, recording_id,
                                          eff_start_utc_ms, eff_end_ms);
    }
    return ret;
}

static bool valid_day_name(const char *s)
{
    if (!s || strlen(s) != 8) return false;
    for (int i = 0; i < 8; i++) if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

static bool recording_ready_at(const char *dir)
{
    char pointer[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(pointer, sizeof(pointer), dir, "recording.json")) return false;
    cJSON *p = read_json_file(pointer);
    if (!p) return false;
    cJSON *state = cJSON_GetObjectItem(p, "state");
    cJSON *gen = cJSON_GetObjectItem(p, "active_generation");
    bool ok = cJSON_IsString(state) && strcmp(state->valuestring, "ready") == 0 &&
              cJSON_IsNumber(gen) && gen->valueint > 0;
    if (ok) {
        char manifest[OXIMETRY_CANONICAL_MAX_PATH];
        snprintf(manifest, sizeof(manifest), "%s/%s/%d/manifest.json", dir, OX_GEN,
                 gen->valueint);
        cJSON *m = read_json_file(manifest);
        ok = m != NULL;
        if (m) cJSON_Delete(m);
    }
    cJSON_Delete(p);
    return ok;
}

esp_err_t oximetry_canonical_migrate_legacy(const char *device_id)
{
    if (!device_id || !safe_component(device_id, OXIMETRY_CANONICAL_MAX_COMPONENT) ||
        oximetry_canonical_ensure_dirs() != ESP_OK)
        return ESP_ERR_INVALID_STATE;
    char dir[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(dir, sizeof(dir), OX_ROOT "/files", device_id)) return ESP_ERR_INVALID_SIZE;
    DIR *d = opendir(dir);
    if (!d) return ESP_OK;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (len < 18 || strcmp(e->d_name + len - 4, ".bin") != 0) continue;
        char name[OXIMETRY_CANONICAL_MAX_COMPONENT];
        if (len - 4 >= sizeof(name)) continue;
        memcpy(name, e->d_name, len - 4); name[len - 4] = '\0';
        int64_t start = oximetry_filename_epoch_ms(name);
        if (!start) continue;
        char source[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(source, sizeof(source), dir, e->d_name)) continue;
        char ready_dir[OXIMETRY_CANONICAL_MAX_PATH];
        if (resolve_recording_internal(name, NULL, ready_dir, sizeof(ready_dir)) == ESP_OK) {
            ox_store_index_mark_converted(device_id, name, true, NULL);
            continue;
        }
        if (!source_complete_format_a(source)) {
            ESP_LOGI(TAG, "legacy migration skipped %s (not a complete OxyII Format A file; retained)", source);
            continue;
        }
        if (ox_store_index_check(device_id, name) < 0) {
            struct stat source_st;
            if (stat(source, &source_st) == 0)
                ox_store_index_add(device_id, name, (uint32_t)source_st.st_size, true);
        }
        esp_err_t conversion = oximetry_canonical_convert_format_a(device_id, name, source, start);
        ox_store_index_mark_converted(device_id, name, conversion == ESP_OK,
                                      conversion == ESP_OK ? NULL : esp_err_to_name(conversion));
        if (conversion != ESP_OK)
            ESP_LOGW(TAG, "legacy migration failed %s (source retained)", source);
        vTaskDelay(1);
    }
    /* Also migrate VLD3 files from Gen1 O2 Ring. */
    rewinddir(d);
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        bool has_vld = len > 4 && strcmp(e->d_name + len - 4, ".vld") == 0;
        size_t id_len = has_vld ? len - 4 : len;
        if (id_len != 14) continue;
        bool numeric = true;
        for (size_t i = 0; i < id_len; i++)
            if (e->d_name[i] < '0' || e->d_name[i] > '9') numeric = false;
        if (!numeric) continue;
        char name[OXIMETRY_CANONICAL_MAX_COMPONENT];
        memcpy(name, e->d_name, id_len); name[id_len] = '\0';
        char source[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(source, sizeof(source), dir, e->d_name)) continue;
        char ready_dir[OXIMETRY_CANONICAL_MAX_PATH];
        if (resolve_recording_internal(name, NULL, ready_dir, sizeof(ready_dir)) == ESP_OK) {
            ox_store_index_mark_converted(device_id, e->d_name, true, NULL);
            continue;
        }
        if (!source_complete_vld3(source)) {
            ESP_LOGI(TAG, "vld3 migration skipped %s (not a complete VLD3 file; retained)", source);
            continue;
        }
        if (ox_store_index_check(device_id, e->d_name) < 0) {
            struct stat source_st;
            if (stat(source, &source_st) == 0)
                ox_store_index_add(device_id, e->d_name, (uint32_t)source_st.st_size, true);
        }
        esp_err_t conversion = oximetry_canonical_convert_vld3(device_id, name, source);
        ox_store_index_mark_converted(device_id, e->d_name, conversion == ESP_OK,
                                      conversion == ESP_OK ? NULL : esp_err_to_name(conversion));
        if (conversion != ESP_OK)
            ESP_LOGW(TAG, "vld3 migration failed %s (source retained)", source);
        vTaskDelay(1);
    }
    closedir(d);
    return ESP_OK;
}

esp_err_t oximetry_canonical_migrate_all_legacy(void)
{
    if (oximetry_canonical_ensure_dirs() != ESP_OK) return ESP_ERR_INVALID_STATE;
    char files_dir[OXIMETRY_CANONICAL_MAX_PATH];
    if (snprintf(files_dir, sizeof(files_dir), "%s/files", OX_ROOT) >= (int)sizeof(files_dir))
        return ESP_ERR_INVALID_SIZE;
    DIR *d = opendir(files_dir);
    if (!d) return ESP_OK;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!safe_component(e->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
        oximetry_canonical_migrate_legacy(e->d_name);
    }
    closedir(d);
    return ESP_OK;
}

static void repair_live_source_bin_trailer(const char *record_path,
                                           const char *recording_id)
{
    uint32_t wall_ts = oximetry_filename_wall_epoch_s(recording_id);
    if (!record_path || !recording_id || wall_ts == 0) return;

    struct repair_paths {
        char ptr[OXIMETRY_CANONICAL_MAX_PATH];
        char src[OXIMETRY_CANONICAL_MAX_PATH];
        char tmp[OXIMETRY_CANONICAL_MAX_PATH + 8];
        char man[OXIMETRY_CANONICAL_MAX_PATH];
        char pi[OXIMETRY_CANONICAL_MAX_PATH];
        uint8_t io_buf[4096];
        oxyii_stats_acc_t acc;
    };
    struct repair_paths *rp = heap_caps_malloc(sizeof(*rp), MALLOC_CAP_SPIRAM);
    if (!rp) rp = malloc(sizeof(*rp));
    if (!rp) return;

    int gen = 1;
    bool is_live_source = false;
    if (path_join2(rp->ptr, sizeof(rp->ptr), record_path, "recording.json")) {
        cJSON *p = read_json_file(rp->ptr);
        if (p) {
            cJSON *ag = cJSON_GetObjectItemCaseSensitive(p, "active_generation");
            if (cJSON_IsNumber(ag) && ag->valueint >= 1 && ag->valueint <= 64)
                gen = ag->valueint;
            cJSON *sk = cJSON_GetObjectItemCaseSensitive(p, "source_kind");
            if (cJSON_IsString(sk) && sk->valuestring &&
                (strcmp(sk->valuestring, "live_ppg") == 0 ||
                 strcmp(sk->valuestring, "live_metrics_fallback") == 0)) {
                is_live_source = true;
            }
            cJSON_Delete(p);
        }
    }

    /* Legacy live-PPG packages left a temporary pi.tmp alongside vitals.snt. */
    if (snprintf(rp->pi, sizeof(rp->pi), "%s/%s/%d/data/pi.tmp",
                 record_path, OX_GEN, gen) < (int)sizeof(rp->pi)) {
        struct stat pst;
        if (stat(rp->pi, &pst) == 0) unlink(rp->pi);
    }

    if (!path_join3(rp->src, sizeof(rp->src), record_path, "source", "source.bin") ||
        snprintf(rp->tmp, sizeof(rp->tmp), "%s.tmp", rp->src) >= (int)sizeof(rp->tmp)) {
        free(rp);
        return;
    }

    struct stat st;
    if (stat(rp->src, &st) != 0 ||
        st.st_size < (off_t)(OX_SOURCE_HEADER + OX_SOURCE_TRAILER) ||
        st.st_size > OXIMETRY_CANONICAL_MAX_SOURCE_BYTES) {
        free(rp);
        return;
    }

    FILE *in = fopen(rp->src, "rb");
    if (!in) { free(rp); return; }

    uint8_t trailer[OX_SOURCE_TRAILER];
    oxyii_trailer_t tr;
    off_t body_end = st.st_size - (off_t)OX_SOURCE_TRAILER;
    bool parsed_tr = fseek(in, body_end, SEEK_SET) == 0 &&
                     fread(trailer, 1, sizeof(trailer), in) == sizeof(trailer) &&
                     oxyii_trailer_parse(trailer, sizeof(trailer), &tr);
    bool need_ts = parsed_tr && tr.start_wall_s == 0;
    bool need_stats = parsed_tr && is_live_source &&
                      tr.checksum == 0 && tr.avg_spo2 == 0 &&
                      tr.min_spo2 == 0 && tr.sample_count > 0;
    bool need_repair = need_ts || need_stats;
    if (!need_repair) {
        fclose(in);
        free(rp);
        return;
    }

    if (fseek(in, 0, SEEK_SET) != 0) {
        fclose(in);
        free(rp);
        return;
    }

    FILE *out = fopen(rp->tmp, "wb");
    if (!out) {
        fclose(in);
        free(rp);
        return;
    }

    bool ok = true;
    off_t rem = body_end;
    off_t pos = 0;
    uint8_t r3[3];
    size_t r3_n = 0;
    if (need_stats) {
        oxyii_stats_init(&rp->acc, NULL, 0);
    }
    while (rem > 0) {
        size_t chunk = (rem > (off_t)sizeof(rp->io_buf)) ? sizeof(rp->io_buf) : (size_t)rem;
        if (fread(rp->io_buf, 1, chunk, in) != chunk ||
            fwrite(rp->io_buf, 1, chunk, out) != chunk) {
            ok = false;
            break;
        }
        if (need_stats) {
            for (size_t i = 0; i < chunk; i++, pos++) {
                if (pos < (off_t)OX_SOURCE_HEADER) {
                    rp->acc.checksum += rp->io_buf[i];
                } else {
                    r3[r3_n++] = rp->io_buf[i];
                    if (r3_n == 3u) {
                        oxyii_stats_feed(&rp->acc, r3[0], r3[1], r3[2]);
                        r3_n = 0;
                    }
                }
            }
        }
        rem -= (off_t)chunk;
    }
    fclose(in);

    oxyii_trailer_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    if (ok) {
        if (need_stats) {
            uint32_t eff_ts = need_ts ? wall_ts : tr.start_wall_s;
            uint8_t iv = tr.interval_valid ? tr.interval_s : 1u;
            oxyii_stats_finish(&rp->acc, &stats);
            oxyii_trailer_build_with_stats(trailer, eff_ts, tr.sample_count, iv, &stats);
        } else if (need_ts) {
            trailer[OXYII_TRAILER_TIMESTAMP_OFFSET + 0] = (uint8_t)(wall_ts & 0xffu);
            trailer[OXYII_TRAILER_TIMESTAMP_OFFSET + 1] = (uint8_t)((wall_ts >> 8) & 0xffu);
            trailer[OXYII_TRAILER_TIMESTAMP_OFFSET + 2] = (uint8_t)((wall_ts >> 16) & 0xffu);
            trailer[OXYII_TRAILER_TIMESTAMP_OFFSET + 3] = (uint8_t)((wall_ts >> 24) & 0xffu);
            if (trailer[OXYII_TRAILER_INTERVAL_OFFSET + 1] == 0 &&
                trailer[OXYII_TRAILER_INTERVAL_OFFSET + 2] == 0) {
                trailer[OXYII_TRAILER_INTERVAL_OFFSET + 1] = 0x01;
                trailer[OXYII_TRAILER_INTERVAL_OFFSET + 2] = 0x03;
            }
        }
        if (fwrite(trailer, 1, sizeof(trailer), out) != sizeof(trailer) ||
            fflush(out) != 0 || fsync(fileno(out)) != 0)
            ok = false;
    }
    if (fclose(out) != 0) ok = false;

    if (!ok) {
        unlink(rp->tmp);
        free(rp);
        return;
    }

    unlink(rp->src);
    if (rename(rp->tmp, rp->src) != 0) {
        ESP_LOGW(TAG, "repair trailer rename failed %s: %s", rp->src, strerror(errno));
        unlink(rp->tmp);
        free(rp);
        return;
    }

    uint32_t new_crc = 0;
    uint64_t new_sz = 0;
    if (file_crc_size(rp->src, &new_crc, &new_sz) &&
        snprintf(rp->man, sizeof(rp->man), "%s/%s/%d/manifest.json",
                 record_path, OX_GEN, gen) < (int)sizeof(rp->man)) {
        cJSON *man = read_json_file(rp->man);
        if (man) {
            cJSON *sources = cJSON_GetObjectItemCaseSensitive(man, "source");
            cJSON *src0 = sources ? cJSON_GetArrayItem(sources, 0) : NULL;
            if (cJSON_IsObject(src0)) {
                cJSON *crc_item = cJSON_CreateNumber((double)new_crc);
                if (crc_item) {
                    if (cJSON_GetObjectItemCaseSensitive(src0, "crc32"))
                        cJSON_ReplaceItemInObjectCaseSensitive(src0, "crc32", crc_item);
                    else
                        cJSON_AddItemToObject(src0, "crc32", crc_item);
                }
                write_json_atomic(rp->man, man);
            }
            cJSON_Delete(man);
        }
    }

    ESP_LOGI(TAG, "repaired trailer in %s (ts=%u->%lu stats=%d avg=%u min=%u d3=%u d4=%u score=%u)",
             recording_id, (unsigned)tr.start_wall_s,
             (unsigned long)(need_ts ? wall_ts : tr.start_wall_s),
             (int)need_stats, (unsigned)stats.avg_spo2, (unsigned)stats.min_spo2,
             (unsigned)stats.drops_3, (unsigned)stats.drops_4,
             (unsigned)stats.o2_score_x10);
    free(rp);
}

static void reconcile_index_converted_flags(void)
{
    char *diag = ox_store_conversion_diagnostics_json();
    if (!diag) return;
    cJSON *arr = cJSON_Parse(diag);
    cJSON_free(diag);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return;
    }
    char ready_dir[OXIMETRY_CANONICAL_MAX_PATH];
    cJSON *entry;
    cJSON_ArrayForEach(entry, arr) {
        cJSON *ser = cJSON_GetObjectItem(entry, "serial");
        cJSON *nm = cJSON_GetObjectItem(entry, "name");
        if (!cJSON_IsString(ser) || !cJSON_IsString(nm)) continue;
        char rec_id[OXIMETRY_CANONICAL_MAX_COMPONENT];
        strlcpy(rec_id, nm->valuestring, sizeof(rec_id));
        size_t rlen = strlen(rec_id);
        if (rlen > 4 && (strcmp(rec_id + rlen - 4, ".bin") == 0 ||
                         strcmp(rec_id + rlen - 4, ".vld") == 0)) {
            rec_id[rlen - 4] = '\0';
        }
        if (valid_recording_id(rec_id) &&
            resolve_recording_internal(rec_id, NULL, ready_dir, sizeof(ready_dir)) == ESP_OK) {
            ox_store_index_mark_converted(ser->valuestring, nm->valuestring, true, NULL);
        }
        vTaskDelay(1);
    }
    cJSON_Delete(arr);
}

/* Repair live_ppg recordings filed under a pre-noon charger start day when
 * lead_skip_s shifted start_epoch_ms past 12:00 noon (#385).
 * Requiring day_for_epoch(id_epoch_ms) == cur_day proves the device timezone
 * has not changed since the recording was created, so historical nights from
 * another timezone are never moved. */
static void maybe_relocate_shifted_live_recording(const char *cur_day,
                                                  const char *rec_id,
                                                  const char *record_path)
{
    char pointer[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(pointer, sizeof(pointer), record_path, "recording.json"))
        return;
    cJSON *ptr = read_json_file(pointer);
    if (!ptr) return;

    const cJSON *sk = cJSON_GetObjectItemCaseSensitive(ptr, "source_kind");
    const cJSON *js = cJSON_GetObjectItemCaseSensitive(ptr, "start_epoch_ms");
    bool is_live = cJSON_IsString(sk) && sk->valuestring &&
                   (strcmp(sk->valuestring, "live_ppg") == 0 ||
                    strcmp(sk->valuestring, "live_metrics_fallback") == 0);
    int64_t start_ms = cJSON_IsNumber(js) ? (int64_t)js->valuedouble : 0;
    int64_t id_ms = oximetry_filename_epoch_ms(rec_id);
    char id_day[9] = "", true_day[9] = "";
    if (!is_live || start_ms <= 0 || id_ms <= 0 || start_ms <= id_ms ||
        !day_for_epoch(id_ms, id_day) || strcmp(id_day, cur_day) != 0 ||
        !day_for_epoch(start_ms, true_day) || strcmp(true_day, cur_day) == 0) {
        cJSON_Delete(ptr);
        return;
    }

    char target_day_dir[OXIMETRY_CANONICAL_MAX_PATH];
    char target_rec_dir[OXIMETRY_CANONICAL_MAX_PATH];
    struct stat tst;
    if (!path_join2(target_day_dir, sizeof(target_day_dir), OX_RECORDINGS, true_day) ||
        !path_join3(target_rec_dir, sizeof(target_rec_dir), OX_RECORDINGS, true_day, rec_id) ||
        stat(target_rec_dir, &tst) == 0) {
        cJSON_Delete(ptr);
        return;
    }

    if (cJSON_GetObjectItemCaseSensitive(ptr, "noon_day"))
        cJSON_ReplaceItemInObjectCaseSensitive(ptr, "noon_day", cJSON_CreateString(true_day));
    else
        cJSON_AddStringToObject(ptr, "noon_day", true_day);

    if (write_json_atomic(pointer, ptr) == ESP_OK) {
        mkdir_one(target_day_dir);
        if (rename(record_path, target_rec_dir) == 0) {
            ESP_LOGI(TAG, "reconcile: relocated shifted live recording %s from %s to %s",
                     rec_id, cur_day, true_day);
        } else {
            cJSON_ReplaceItemInObjectCaseSensitive(ptr, "noon_day", cJSON_CreateString(cur_day));
            write_json_atomic(pointer, ptr);
        }
    }
    cJSON_Delete(ptr);
}

static bool day_has_ready_recording(const char *day_path)
{
    DIR *records = opendir(day_path);
    if (!records) return false;
    bool found = false;
    struct dirent *re;
    while ((re = readdir(records)) != NULL) {
        if (!safe_component(re->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
        char record_path[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(record_path, sizeof(record_path), day_path, re->d_name)) continue;
        if (recording_ready_at(record_path)) {
            found = true;
            break;
        }
    }
    closedir(records);
    return found;
}

esp_err_t oximetry_canonical_reconcile(void)
{
    if (oximetry_canonical_ensure_dirs() != ESP_OK) return ESP_ERR_INVALID_STATE;

    /* A converting pointer plus a complete source is enough to resume the
     * deterministic conversion after reboot. */
    DIR *staging = opendir(OX_STAGING);
    if (staging) {
        struct dirent *se;
        while ((se = readdir(staging)) != NULL) {
            if (!safe_component(se->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
            char stage_dir[OXIMETRY_CANONICAL_MAX_PATH], pointer[OXIMETRY_CANONICAL_MAX_PATH];
            if (!path_join2(stage_dir, sizeof(stage_dir), OX_STAGING, se->d_name) ||
                !path_join2(pointer, sizeof(pointer), stage_dir, "recording.json")) continue;
            cJSON *p = read_json_file(pointer);
            if (!p) continue;
            cJSON *state = cJSON_GetObjectItem(p, "state");
            cJSON *device = cJSON_GetObjectItem(p, "device_key");
            cJSON *start = cJSON_GetObjectItem(p, "start_epoch_ms");
            char source[OXIMETRY_CANONICAL_MAX_PATH];
            bool can_resume = cJSON_IsString(state) && strcmp(state->valuestring, "converting") == 0 &&
                              cJSON_IsString(device);
            esp_err_t resumed = ESP_ERR_INVALID_STATE;
            if (can_resume && path_join3(source, sizeof(source), stage_dir, "source", "source.vld") &&
                access(source, F_OK) == 0)
                resumed = oximetry_canonical_convert_vld3(device->valuestring, se->d_name, source);
            else if (can_resume && cJSON_IsNumber(start) &&
                     path_join3(source, sizeof(source), stage_dir, "source", "source.bin") &&
                     access(source, F_OK) == 0)
                resumed = oximetry_canonical_convert_format_a(
                    device->valuestring, se->d_name, source, (int64_t)start->valuedouble);
            if (can_resume && resumed != ESP_OK)
                ESP_LOGW(TAG, "staging conversion still pending: %s", se->d_name);
            cJSON_Delete(p);
            vTaskDelay(1);
        }
        closedir(staging);
    }

    DIR *days = opendir(OX_RECORDINGS);
    if (!days) return ESP_OK;
    struct dirent *de;
    while ((de = readdir(days)) != NULL) {
        if (!valid_day_name(de->d_name)) continue;
        char day_path[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, de->d_name)) continue;
        DIR *records = opendir(day_path);
        if (!records) continue;
        struct dirent *re;
        while ((re = readdir(records)) != NULL) {
            if (!safe_component(re->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
            char record_path[OXIMETRY_CANONICAL_MAX_PATH];
            if (!path_join2(record_path, sizeof(record_path), day_path, re->d_name)) continue;
            if (!recording_ready_at(record_path)) {
                ESP_LOGW(TAG, "recording is not ready: %s", record_path);
            } else {
                repair_live_source_bin_trailer(record_path, re->d_name);
                maybe_relocate_shifted_live_recording(de->d_name, re->d_name, record_path);
            }
            vTaskDelay(1);
        }
        closedir(records);
        /* Remove empty YYYYMMDD directories left behind by failed conversions. */
        rmdir(day_path);
    }
    closedir(days);
    reconcile_index_converted_flags();
    oximetry_http_invalidate_days_cache();
    return ESP_OK;
}

static int list_day_records(const char *day_path, cJSON *arr, int count_so_far, int max_records)
{
    DIR *records = opendir(day_path);
    if (!records) return count_so_far;
    struct dirent *re;
    while ((re = readdir(records)) != NULL && count_so_far < max_records) {
        if (!safe_component(re->d_name, OXIMETRY_CANONICAL_MAX_COMPONENT)) continue;
        char record_path[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(record_path, sizeof(record_path), day_path, re->d_name)) continue;
        char pointer[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(pointer, sizeof(pointer), record_path, "recording.json")) continue;
        cJSON *p = read_json_file(pointer);
        if (!p) continue;
        cJSON *state = cJSON_GetObjectItem(p, "state");
        cJSON *gen = cJSON_GetObjectItem(p, "active_generation");
        if (!cJSON_IsString(state) || strcmp(state->valuestring, "ready") != 0 ||
            !cJSON_IsNumber(gen) || gen->valueint <= 0) {
            cJSON_Delete(p);
            continue;
        }
        cJSON_AddItemToArray(arr, p);
        count_so_far++;
    }
    closedir(records);
    return count_so_far;
}

esp_err_t oximetry_canonical_list_ready_for_day(const char *day, cJSON **out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    if (!valid_day_name(day)) return ESP_ERR_INVALID_ARG;
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return ESP_ERR_NO_MEM;

    char day_path[OXIMETRY_CANONICAL_MAX_PATH];
    if (path_join2(day_path, sizeof(day_path), OX_RECORDINGS, day)) {
        list_day_records(day_path, arr, 0, OXIMETRY_CANONICAL_MAX_RECORDINGS);
    }
    *out = arr;
    return ESP_OK;
}

static int cmp_ox_day(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

esp_err_t oximetry_canonical_list_days(cJSON **out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return ESP_ERR_NO_MEM;

    DIR *days = opendir(OX_RECORDINGS);
    if (!days) {
        *out = arr;
        return ESP_OK;
    }
    int cap = 64, n = 0;
    char (*list)[9] = heap_caps_malloc((size_t)cap * sizeof(*list), MALLOC_CAP_SPIRAM);
    if (!list) list = malloc((size_t)cap * sizeof(*list));
    if (!list) {
        closedir(days);
        cJSON_Delete(arr);
        return ESP_ERR_NO_MEM;
    }
    struct dirent *de;
    while ((de = readdir(days)) != NULL) {
        if (de->d_type != DT_UNKNOWN && de->d_type != DT_DIR) continue;
        if (!valid_day_name(de->d_name)) continue;
        char day_path[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, de->d_name)) continue;
        if (!day_has_ready_recording(day_path)) continue;
        if (n >= cap) {
            int next_cap = cap * 2;
            char (*tmp)[9] = heap_caps_malloc((size_t)next_cap * sizeof(*tmp), MALLOC_CAP_SPIRAM);
            if (!tmp) tmp = malloc((size_t)next_cap * sizeof(*tmp));
            if (!tmp) break;
            memcpy(tmp, list, (size_t)n * sizeof(*list));
            free(list);
            list = tmp;
            cap = next_cap;
        }
        memcpy(list[n], de->d_name, 9);
        n++;
    }
    closedir(days);
    if (n > 1) qsort(list, n, sizeof(*list), cmp_ox_day);
    for (int i = 0; i < n; i++) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(list[i]));
    }
    free(list);
    *out = arr;
    return ESP_OK;
}

esp_err_t oximetry_canonical_list_ready(cJSON **out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return ESP_ERR_NO_MEM;

    DIR *days = opendir(OX_RECORDINGS);
    if (!days) {
        *out = arr;
        return ESP_OK;
    }
    struct dirent *de;
    int count = 0;
    while ((de = readdir(days)) != NULL && count < OXIMETRY_CANONICAL_MAX_RECORDINGS) {
        if (!valid_day_name(de->d_name)) continue;
        char day_path[OXIMETRY_CANONICAL_MAX_PATH];
        if (!path_join2(day_path, sizeof(day_path), OX_RECORDINGS, de->d_name)) continue;
        count = list_day_records(day_path, arr, count, OXIMETRY_CANONICAL_MAX_RECORDINGS);
    }
    closedir(days);
    *out = arr;
    return ESP_OK;
}


static bool prev_day_yyyymmdd(const char *day8, char prev8[9])
{
    if (!day8 || !valid_day_name(day8)) return false;
    int y = 0, m = 0, d = 0;
    if (sscanf(day8, "%4d%2d%2d", &y, &m, &d) != 3) return false;
    struct tm tmv = {0};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m - 1;
    tmv.tm_mday = d - 1;
    tmv.tm_hour = 12;
    tmv.tm_isdst = -1;
    if (mktime(&tmv) == (time_t)-1) return false;
    if (tmv.tm_year < 0 || tmv.tm_year > 8099) return false;
    char tmp[32];
    int len = snprintf(tmp, sizeof(tmp), "%04d%02d%02d",
                       tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    if (len != 8) return false;
    memcpy(prev8, tmp, 9);
    return true;
}

static esp_err_t try_recording_in_day(const char *day, const char *recording_id,
                                      char *out, size_t out_size)
{
    if (!day || !valid_day_name(day)) return ESP_ERR_NOT_FOUND;
    char candidate[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join3(candidate, sizeof(candidate), OX_RECORDINGS, day, recording_id))
        return ESP_ERR_NOT_FOUND;
    struct stat st;
    if (stat(candidate, &st) != 0 || !S_ISDIR(st.st_mode) || !recording_ready_at(candidate))
        return ESP_ERR_NOT_FOUND;
    if (strlen(candidate) + 1 > out_size) return ESP_ERR_INVALID_SIZE;
    strcpy(out, candidate);
    return ESP_OK;
}

static esp_err_t resolve_recording_internal(const char *recording_id,
                                            const char *day_hint,
                                            char *out,
                                            size_t out_size)
{
    if (!valid_recording_id(recording_id) || !out || out_size == 0) return ESP_ERR_INVALID_ARG;

    char tried1[9] = "", tried2[9] = "";
    if (day_hint && valid_day_name(day_hint)) {
        esp_err_t e = try_recording_in_day(day_hint, recording_id, out, out_size);
        if (e != ESP_ERR_NOT_FOUND) return e;
        memcpy(tried1, day_hint, 9);
    }

    if (strlen(recording_id) >= 8) {
        char id_day[9];
        memcpy(id_day, recording_id, 8);
        id_day[8] = '\0';
        if (valid_day_name(id_day)) {
            char prev_day[9] = "";
            bool have_prev = prev_day_yyyymmdd(id_day, prev_day);
            bool before_noon = strlen(recording_id) >= 10 &&
                               recording_id[8] >= '0' && recording_id[8] <= '9' &&
                               recording_id[9] >= '0' && recording_id[9] <= '9' &&
                               ((recording_id[8] - '0') * 10 + (recording_id[9] - '0')) < 12;
            const char *order[2] = {
                (before_noon && have_prev) ? prev_day : id_day,
                (before_noon && have_prev) ? id_day : (have_prev ? prev_day : NULL)
            };
            for (int i = 0; i < 2; i++) {
                const char *probe = order[i];
                if (!probe) continue;
                if (tried1[0] && strcmp(probe, tried1) == 0) continue;
                if (tried2[0] && strcmp(probe, tried2) == 0) continue;
                esp_err_t e = try_recording_in_day(probe, recording_id, out, out_size);
                if (e != ESP_ERR_NOT_FOUND) return e;
                if (!tried1[0]) memcpy(tried1, probe, 9);
                else memcpy(tried2, probe, 9);
            }
        }
    }

    DIR *days = opendir(OX_RECORDINGS);
    if (!days) return ESP_ERR_NOT_FOUND;
    struct dirent *de;
    while ((de = readdir(days)) != NULL) {
        if (de->d_type != DT_UNKNOWN && de->d_type != DT_DIR) continue;
        if (!valid_day_name(de->d_name)) continue;
        if (tried1[0] && strcmp(de->d_name, tried1) == 0) continue;
        if (tried2[0] && strcmp(de->d_name, tried2) == 0) continue;
        esp_err_t e = try_recording_in_day(de->d_name, recording_id, out, out_size);
        if (e != ESP_ERR_NOT_FOUND) {
            closedir(days);
            return e;
        }
    }
    closedir(days);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t oximetry_canonical_resolve_recording(const char *recording_id,
                                               char *out_path,
                                               size_t out_path_size)
{
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    return resolve_recording_internal(recording_id, NULL, out_path, out_path_size);
}

esp_err_t oximetry_canonical_resolve_track_for_day(const char *day_hint,
                                                   const char *recording_id,
                                                   const char *track_id,
                                                   char *out_path,
                                                   size_t out_path_size)
{
    if (!track_id || !safe_component(track_id, 32) ||
        (strcmp(track_id, "vitals") != 0 && strcmp(track_id, "pleth") != 0 &&
         strcmp(track_id, "pleth_mm") != 0 && strcmp(track_id, "events") != 0 &&
         strcmp(track_id, "stages") != 0))
        return ESP_ERR_INVALID_ARG;
    if (!sd_storage_is_ready()) return ESP_ERR_INVALID_STATE;
    char dir[OXIMETRY_CANONICAL_MAX_PATH];
    esp_err_t e = resolve_recording_internal(recording_id, day_hint, dir, sizeof(dir));
    if (e != ESP_OK) return e;
    char pointer[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(pointer, sizeof(pointer), dir, "recording.json")) return ESP_ERR_INVALID_SIZE;
    cJSON *p = read_json_file(pointer);
    if (!p) return ESP_ERR_NOT_FOUND;
    cJSON *gen = cJSON_GetObjectItem(p, "active_generation");
    int generation = cJSON_IsNumber(gen) ? gen->valueint : 0;
    cJSON_Delete(p);
    if (generation <= 0 || generation > 100000) return ESP_ERR_NOT_FOUND;
    if (strcmp(track_id, "stages") == 0) {
        struct stat st;
        if (snprintf(out_path, out_path_size, "%s/%s/%d/data/stages.snt",
                     dir, OX_GEN, generation) >= (int)out_path_size)
            return ESP_ERR_INVALID_SIZE;
        if (stat(out_path, &st) == 0) return ESP_OK;
        if (snprintf(out_path, out_path_size, "%s/%s/%d/data/stages.sst",
                     dir, OX_GEN, generation) >= (int)out_path_size)
            return ESP_ERR_INVALID_SIZE;
        return stat(out_path, &st) == 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
    }
    const char *ext = strcmp(track_id, "events") == 0 ? "jsonl" : "snt";
    if (snprintf(out_path, out_path_size, "%s/%s/%d/data/%s.%s", dir, OX_GEN,
                 generation, track_id, ext) >= (int)out_path_size)
        return ESP_ERR_INVALID_SIZE;
    struct stat st;
    return stat(out_path, &st) == 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t oximetry_canonical_resolve_track(const char *recording_id,
                                           const char *track_id,
                                           char *out_path,
                                           size_t out_path_size)
{
    return oximetry_canonical_resolve_track_for_day(NULL, recording_id, track_id,
                                                    out_path, out_path_size);
}

esp_err_t oximetry_canonical_get_manifest(const char *recording_id, cJSON **out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    char dir[OXIMETRY_CANONICAL_MAX_PATH];
    esp_err_t e = oximetry_canonical_resolve_recording(recording_id, dir, sizeof(dir));
    if (e != ESP_OK) return e;
    char pointer[OXIMETRY_CANONICAL_MAX_PATH];
    if (!path_join2(pointer, sizeof(pointer), dir, "recording.json")) return ESP_ERR_INVALID_SIZE;
    cJSON *p = read_json_file(pointer);
    if (!p) return ESP_ERR_NOT_FOUND;
    cJSON *gen = cJSON_GetObjectItem(p, "active_generation");
    int generation = cJSON_IsNumber(gen) ? gen->valueint : 0;
    cJSON_Delete(p);
    if (generation <= 0) return ESP_ERR_NOT_FOUND;
    char manifest[OXIMETRY_CANONICAL_MAX_PATH];
    char gen_name[16];
    snprintf(gen_name, sizeof(gen_name), "%d", generation);
    if (!path_join4(manifest, sizeof(manifest), dir, OX_GEN, gen_name, "manifest.json"))
        return ESP_ERR_INVALID_SIZE;
    *out = read_json_file(manifest);
    return *out ? ESP_OK : ESP_ERR_NOT_FOUND;
}

char *oximetry_canonical_list_json(void)
{
    cJSON *arr = NULL;
    if (oximetry_canonical_list_ready(&arr) != ESP_OK || !arr) return NULL;
    char *s = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return s;
}

char *oximetry_canonical_manifest_json(const char *recording_id)
{
    cJSON *obj = NULL;
    if (oximetry_canonical_get_manifest(recording_id, &obj) != ESP_OK || !obj) return NULL;
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return s;
}
