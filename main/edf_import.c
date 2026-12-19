/*
 * SomnoTrace - EDF → SNT import engine (historical ResMed card imports)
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

/* ────────────────────────────────────────────────────────────────────
 *  See edf_import.h and .ai/IMPORT-EDFs.md for the architecture.
 *
 *  Timestamp domains (same convention as the live pipeline):
 *   - "device domain" / t_dev_ms: the source CPAP's clock, expressed as a
 *     UTC-epoch number.  Filename prefixes and EDF header startdate/
 *     starttime are the device's *local civil* time, so they are parsed
 *     with mktime() in the ESP's configured timezone — the same inverse
 *     used by as11_time_format_session_prefix()/format_edf_datetime(),
 *     which keeps import→export a byte-stable round-trip whenever the
 *     ESP zone matches the source device's zone.
 *   - "NTP domain" / start_epoch_ms: t_dev_ms + clock_drift_ms.
 *     Manual/FTP imports have no drift measurement: drift is 0 with
 *     valid/usable = false.  SomnoBridge imports carry the measured
 *     offset from <day>/_bridge_drift.json.
 *   - Noon-day stream folders are labelled from t_dev_ms (raw device
 *     time), never from the drifted NTP time.
 * ──────────────────────────────────────────────────────────────────── */

#include "edf_import.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "cJSON.h"
#include "sd_storage.h"
#include "snt_format.h"
#include "snt4_writer.h"
#include "snt4_reader.h"
#include "snt4_gzip.h"
#include "as11_time.h"
#include "settings_provenance.h"
#include "source_store.h"
#include "edf_as10_settings.h"
#include "edf_data_dict.h"
#include "import_spool_marker.h"

#ifndef EDF_IMPORT_HOST
#include "uploader_projects.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "mbedtls/sha256.h"
#include "psram_task.h"
#include "esp_timer.h"
#include "edf_gen.h"
#include "session_graph.h"
#include "somno_ml.h"
#include "uploader.h"
#include "ftp.h"
#endif

static const char *TAG = "edf_import";

/* PSRAM-first heap helpers — keep large EDF/group/histogram buffers out of
 * scarce internal SRAM on target while compiling with plain libc on host. */
#ifdef EDF_IMPORT_HOST
static inline void *imp_malloc(size_t sz) { return malloc(sz); }
static inline void *imp_calloc(size_t n, size_t sz) { return calloc(n, sz); }
static inline void *imp_realloc(void *p, size_t sz) { return realloc(p, sz); }
static inline void *imp_psram_malloc(size_t sz) { return malloc(sz); }
static inline void *imp_psram_calloc(size_t n, size_t sz) { return calloc(n, sz); }
#else
static inline void *imp_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p || sz > 4096 ? p : malloc(sz);
}
static inline void *imp_calloc(size_t n, size_t sz)
{
    if (n && sz > SIZE_MAX / n) return NULL;
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p || n * sz > 4096 ? p : calloc(n, sz);
}
static inline void *imp_realloc(void *p, size_t sz)
{
    void *r = heap_caps_realloc(p, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return r || sz > 4096 ? r : realloc(p, sz);
}
static inline void *imp_psram_malloc(size_t sz)
{
    return heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static inline void *imp_psram_calloc(size_t n, size_t sz)
{
    return heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
#endif

/* ── Tunables / bounds ─────────────────────────────────────────────── */
#define IMP_MAX_SIGS        140   /* STR has 134 (133 + Crc16) */
#define IMP_MAX_FILES       192   /* per day group */
#define IMP_MAX_SESSIONS    24    /* per day group */
#define IMP_MAX_STR_REC     EDF_STR_MAX_RECORDS
#define IMP_MAX_SKIPPED_GROUPS 64
#define IMP_MAX_RECORD_BYTES (1024 * 1024)
#define IMP_MATCH_MS        60000 /* EVE↔wave cluster max TherapyStart→MaskOn gap */
#define IMP_CLUSTER_MS      2000  /* same-cluster timestamp tolerance */
#define IMP_HDR_SKEW_MS     5000  /* EDF header vs. filename start skew */
#define IMP_SESS_DUP_MS     45000 /* existing-session duplicate window */
#define IMP_UNCERTAIN_MS    (24LL * 60 * 60 * 1000) /* defer unproven same-day pair */
#define IMP_LINE_MAX        470   /* keep event JSON lines < consumer buffers */
#define IMP_NATIVE_DIRTY    SD_SUMMARIES_DIR "/native-str.needs_rebuild"
/* An incomplete source untouched for this long is a stalled transfer, not
 * a slow one — same staging, different report. */
#define IMP_STALL_S         3600

/* SomnoBridge drift sidecar */
#define IMP_DRIFT_FILE      "_bridge_drift.json"

/* ── Small utilities ────────────────────────────────────────────────── */

/* CRC16-CCITT (0x1021, init 0xFFFF) — same polynomial the ResMed record
 * trailer and edf_header.c's edf_crc16_ccitt() use.  Kept local so the
 * importer stays host-testable without dragging in the export stack. */
static uint16_t imp_crc16(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)buf[i] << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
    }
    return crc;
}

/* Howard Hinnant's civil↔days algorithm (proleptic Gregorian). */
static void imp_civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp + (mp < 10 ? 3 : -9));
    *y = (int)(yy + (*m <= 2));
}

/* Epoch ms for a device-civil datetime, interpreted in the ESP's local
 * timezone (see file-header comment).  Returns -1 on bad input. */
static int64_t imp_civil_to_dev_ms(int y, int mo, int d, int h, int mi, int s)
{
    struct tm tm = {
        .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d,
        .tm_hour = h, .tm_min = mi, .tm_sec = s, .tm_isdst = -1,
    };
    time_t t = mktime(&tm);
    return (t == (time_t)-1) ? -1 : (int64_t)t * 1000;
}

/* "YYYY-MM-DDTHH:MM:SS.mmmZ" (device domain ms, so formatted as UTC). */
static void imp_dev_to_iso(int64_t dev_ms, char *out, size_t out_len)
{
    time_t t = (time_t)(dev_ms / 1000);
    int ms = (int)(dev_ms % 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(out, out_len, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             (tm.tm_year + 1900) % 10000, (tm.tm_mon + 1) % 100,
             tm.tm_mday % 100, tm.tm_hour % 100, tm.tm_min % 100,
             tm.tm_sec % 100, ms % 1000);
}

/* "YYYY-MM-DDTHH:MM:SS" in ESP local time (matches session_writer.c's
 * start_iso / end_iso manifest fields). */
static void imp_epoch_to_local_iso(int64_t epoch_ms, char *out, size_t out_len)
{
    time_t t = (time_t)(epoch_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, out_len, "%Y-%m-%dT%H:%M:%S", &tm);
}

/* FATFS cannot rename over an existing file. Keep the previous file until
 * the replacement succeeds, and leave the backup available after a crash. */
static int imp_recover_replace(const char *dst, char *backup, size_t backup_len)
{
    int n = snprintf(backup, backup_len, "%s.replace-backup", dst);
    if (n < 0 || (size_t)n >= backup_len) { errno = ENAMETOOLONG; return -1; }
    struct stat st;
    if (stat(backup, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    if (stat(dst, &st) == 0) {
        if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
        if (unlink(dst) != 0) return -1;
    } else if (errno != ENOENT) return -1;
    return rename(backup, dst);
}

static int imp_rename_replace(const char *src, const char *dst)
{
    char backup[700];
    if (imp_recover_replace(dst, backup, sizeof(backup)) != 0) return -1;
    if (rename(src, dst) == 0) return 0;
    if (errno != EEXIST) return -1;
    if (rename(dst, backup) != 0) return -1;
    if (rename(src, dst) != 0) {
        int saved = errno;
        if (rename(backup, dst) != 0)
            ESP_LOGE(TAG, "import: previous file retained at %s", backup);
        errno = saved;
        return -1;
    }
    if (unlink(backup) != 0) {
        ESP_LOGE(TAG, "import: previous file retained at %s; retry required", backup);
        return -1;
    }
    return 0;
}

/* Parse a filename session prefix "YYYYMMDD_HHMMSS" at *p (needs the first
 * 15 chars).  Returns device-domain epoch ms or -1. */
static int64_t imp_parse_prefix_ms(const char *p)
{
    int y, mo, d, h, mi, s;
    if (sscanf(p, "%4d%2d%2d_%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) != 6)
        return -1;
    if (y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
        h > 23 || mi > 59 || s > 60)
        return -1;
    return imp_civil_to_dev_ms(y, mo, d, h, mi, s);
}

/* fsync a file and close it.  Returns ESP_OK only when everything flushed. */
static esp_err_t imp_flush_close(FILE *f, const char *path)
{
    (void)path;   /* only used by ESP_LOGE — a no-op under the host shim */
    if (fflush(f) != 0) {
        ESP_LOGE(TAG, "fflush %s: %s", path, strerror(errno));
        fclose(f);
        return ESP_FAIL;
    }
    if (fsync(fileno(f)) != 0) {
        ESP_LOGE(TAG, "fsync %s: %s", path, strerror(errno));
        fclose(f);
        return ESP_FAIL;
    }
    return fclose(f) == 0 ? ESP_OK : ESP_FAIL;
}

/* ── EDF file model ─────────────────────────────────────────────────── */

typedef struct {
    char   label[17];
    double pmin, pmax;
    int    dmin, dmax;
    int    spr;          /* samples per record */
    long   rec_off;      /* byte offset of this signal inside a record */
    bool   is_crc;       /* label == "Crc16" — the 2-byte record trailer */
    bool   is_annot;     /* label == "EDF Annotations" */
    char   unit[9];
} imp_sig_t;

typedef struct {
    char      path[300];
    int64_t   ts_dev_ms;      /* header startdate+starttime → device epoch ms */
    int       header_day;     /* civil day number from the EDF header */
    int64_t   n_records;      /* clamped to whole records actually on disk */
    int64_t   n_declared;     /* n_records as written in the header */
    double    rdur_s;
    int       n_sigs;
    int       crc_sig;        /* index of the "Crc16" signal, -1 when absent */
    imp_sig_t sigs[IMP_MAX_SIGS];
    long      data_off;       /* header_bytes */
    long      rec_stride;     /* bytes per data record incl. Crc16 */
    bool      incomplete;     /* declared records or trailing record are torn */
    bool      is_ann;         /* "EDF+D"/"EDF+C" */
    char      rec_id[81];     /* recording_id (carries SRN=/MID=/VID=) */
} imp_edf_t;

static void imp_trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\0')) s[--n] = '\0';
    /* ResMed pads with spaces; also drop stray leading spaces. */
    if (s[0] == ' ') {
        size_t i = 0;
        while (s[i] == ' ') i++;
        memmove(s, s + i, strlen(s + i) + 1);
    }
}

static void imp_field(const uint8_t *raw, char *out, int out_len)
{
    memcpy(out, raw, out_len - 1);
    out[out_len - 1] = '\0';
    imp_trim(out);
}

/* Parse and validate an EDF fixed header + signal table.
 * CRC record trailers are part of the declared record size when the file
 * carries a "Crc16" signal, which every ResMed writer emits.
 * Returns ESP_OK and fills *e on success. */
static esp_err_t imp_edf_open(imp_edf_t *e, const char *path)
{
    memset(e, 0, sizeof(*e));
    e->crc_sig = -1;
    snprintf(e->path, sizeof(e->path), "%s", path);

    FILE *f = fopen(path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;
    struct stat st;
    if (stat(path, &st) != 0) { fclose(f); return ESP_FAIL; }
    if (st.st_size < 256) { fclose(f); return ESP_ERR_INVALID_SIZE; }

    uint8_t fixed[256];
    if (fread(fixed, 1, 256, f) != 256) { fclose(f); return ESP_ERR_INVALID_SIZE; }

    char buf[96];
    /* version must be "0" */
    imp_field(fixed + 0, buf, 9);
    if (strcmp(buf, "0") != 0) { fclose(f); return ESP_ERR_INVALID_VERSION; }

    imp_field(fixed + 88, e->rec_id, sizeof(e->rec_id));
    char sdate[9], stime[9], rsvd[45];
    imp_field(fixed + 168, sdate, sizeof(sdate));
    imp_field(fixed + 176, stime, sizeof(stime));
    imp_field(fixed + 192, rsvd, sizeof(rsvd));
    e->is_ann = (strncmp(rsvd, "EDF+", 4) == 0 || strncmp(rsvd, "EDF+C", 5) == 0);

    char hb[9], nrec[9], rdur[9], nsig[5];
    imp_field(fixed + 184, hb, sizeof(hb));
    imp_field(fixed + 236, nrec, sizeof(nrec));
    imp_field(fixed + 244, rdur, sizeof(rdur));
    imp_field(fixed + 252, nsig, sizeof(nsig));
    e->n_declared = strtol(nrec, NULL, 10);
    e->rdur_s     = strtod(rdur, NULL);
    e->n_sigs     = (int)strtol(nsig, NULL, 10);
    long hdr_bytes = strtol(hb, NULL, 10);

    /* EDF+D annotation files (EVE/CSL) declare a data-record duration of 0
     * on real ResMed cards — every record carries its own time-keeping TAL.
     * Only waveform/summary files need a positive duration. */
    bool rdur_ok = e->rdur_s > 0 || (e->rdur_s == 0 && e->is_ann);
    if (e->n_sigs < 1 || e->n_sigs > IMP_MAX_SIGS ||
        hdr_bytes != 256L * (e->n_sigs + 1) || !rdur_ok) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    e->data_off = hdr_bytes;

    /* startdate "dd.mm.yy" + starttime "hh.mm.ss" → device epoch ms */
    {
        int dd = 0, mm = 0, yy = 0, hh = 0, mi = 0, ss = 0;
        if (sscanf(sdate, "%2d.%2d.%2d", &dd, &mm, &yy) == 3 &&
            sscanf(stime, "%2d.%2d.%2d", &hh, &mi, &ss) == 3) {
            int year = (yy >= 85) ? 1900 + yy : 2000 + yy;
            e->ts_dev_ms = imp_civil_to_dev_ms(year, mm, dd, hh, mi, ss);
            char label[16];
            snprintf(label, sizeof(label), "%04d%02d%02d", year, mm, dd);
            e->header_day = as11_time_day_number(label);
        } else {
            e->ts_dev_ms = -1;
            e->header_day = -1;
        }
    }

    /* Signal table — EDF stores the header field-major: every label first,
     * then every phys_min, etc. */
    uint8_t *blk = imp_malloc(256 * (size_t)e->n_sigs);
    if (!blk) { fclose(f); return ESP_ERR_NO_MEM; }
    if (fread(blk, 1, 256 * (size_t)e->n_sigs, f) != 256 * (size_t)e->n_sigs) {
        free(blk); fclose(f); return ESP_ERR_INVALID_SIZE;
    }
    const int S = e->n_sigs;
    e->rec_stride = 0;
    for (int i = 0; i < S; i++) {
        imp_sig_t *sg = &e->sigs[i];
        imp_field(blk + i * 16, sg->label, sizeof(sg->label));
        char pmn[9], pmx[9], dmn[9], dmx[9], spr[9];
        /* EDF signal table is field-major over all S signals:
         *  label 16B · transducer 80B · unit 8B · phys min/max 8B ·
         *  dig min/max 8B · prefilter 80B · samples/record 8B · rsvd 32B */
        imp_field(blk + 96 * S + i * 8, sg->unit, sizeof(sg->unit));
        imp_field(blk + 104 * S + i * 8, pmn, sizeof(pmn));
        imp_field(blk + 112 * S + i * 8, pmx, sizeof(pmx));
        imp_field(blk + 120 * S + i * 8, dmn, sizeof(dmn));
        imp_field(blk + 128 * S + i * 8, dmx, sizeof(dmx));
        imp_field(blk + 216 * S + i * 8, spr, sizeof(spr));
        sg->pmin = strtod(pmn, NULL);
        sg->pmax = strtod(pmx, NULL);
        sg->dmin = (int)strtol(dmn, NULL, 10);
        sg->dmax = (int)strtol(dmx, NULL, 10);
        sg->spr  = (int)strtol(spr, NULL, 10);
        sg->is_crc   = (strcmp(sg->label, "Crc16") == 0);
        if (sg->spr <= 0 || sg->spr > (IMP_MAX_RECORD_BYTES - e->rec_stride) / 2 ||
            (sg->is_crc && sg->spr != 1)) {
            free(blk);
            fclose(f);
            return ESP_ERR_INVALID_SIZE;
        }
        if (sg->is_crc) e->crc_sig = i;
        sg->is_annot = (strcmp(sg->label, "EDF Annotations") == 0);
        sg->rec_off  = e->rec_stride;
        e->rec_stride += sg->spr * 2;
    }
    free(blk);
    fclose(f);

    if (e->rec_stride <= 0) return ESP_ERR_INVALID_SIZE;

    /* Clamp record count to whole records physically present (torn tail). */
    long avail = (long)st.st_size - e->data_off;
    int64_t have = avail / e->rec_stride;
    e->incomplete = avail < 0 || avail % e->rec_stride != 0 ||
                    (e->n_declared > 0 && e->n_declared > have);
    if (e->n_declared <= 0 || e->n_declared > have)
        e->n_records = have;
    else
        e->n_records = e->n_declared;
    if (e->n_records < 0) e->n_records = 0;
    return ESP_OK;
}

/* Read whole record `r` into buf (rec_stride bytes). */
static bool imp_edf_read_rec(const imp_edf_t *e, FILE *f, int64_t r,
                             uint8_t *buf)
{
    if (fseek(f, e->data_off + (long)r * e->rec_stride, SEEK_SET) != 0)
        return false;
    return fread(buf, 1, e->rec_stride, f) == (size_t)e->rec_stride;
}

/* Verify a record's CRC16-CCITT trailer (written by the ResMed writer as
 * the trailing "Crc16" signal, covering every byte before it).  Foreign
 * EDFs without the signal pass unconditionally. */
static bool imp_edf_rec_crc_ok(const imp_edf_t *e, const uint8_t *rec)
{
    if (e->crc_sig < 0) return true;
    const imp_sig_t *cs = &e->sigs[e->crc_sig];
    int16_t got;
    memcpy(&got, rec + cs->rec_off, 2);
    return got == (int16_t)imp_crc16(rec, (size_t)cs->rec_off);
}

/* Find the first signal whose label matches `prefix` (either exact or
 * followed by '.' rate suffix like "Flow.40ms"), in table order.
 * Skips Crc16/annotation signals. */
static int imp_sig_find(const imp_edf_t *e, const char *prefix)
{
    size_t n = strlen(prefix);
    bool prefix_has_dot = (memchr(prefix, '.', n) != NULL);
    for (int i = 0; i < e->n_sigs; i++) {
        if (e->sigs[i].is_crc || e->sigs[i].is_annot) continue;
        const char *lbl = e->sigs[i].label;
        if (strncasecmp(lbl, prefix, n) == 0 &&
            (lbl[n] == '\0' || (!prefix_has_dot && lbl[n] == '.')))
            return i;
    }
    return -1;
}

/* EDF digital → stored phys×100 int16 (the SNT v2 encoding).
 * Invalid/out-of-range digital values become SNT_MISSING when
 * mark_missing is set, or are scaled/clamped into range otherwise.
 * target_unit is the SNT channel's expected unit; a source declaring a
 * different unit is rescaled where we know how (L/min ↔ L/s). */
static int16_t imp_dig_to_snt(const imp_sig_t *sg, int16_t dig, bool mark_missing,
                              const char *target_unit)
{
    if (mark_missing && (dig < sg->dmin || dig > sg->dmax || dig == -1))
        return SNT_MISSING;
    double dspan = (double)sg->dmax - sg->dmin;
    if (dspan <= 0) return 0;
    double phys = sg->pmin + ((double)dig - sg->dmin) * (sg->pmax - sg->pmin) / dspan;
    if (strcmp(sg->unit, target_unit) != 0) {
        if (!strcmp(sg->unit, "L/min") && !strcmp(target_unit, "L/s"))
            phys /= 60.0;
        else if (!strcmp(sg->unit, "L/s") && !strcmp(target_unit, "L/min"))
            phys *= 60.0;
        /* other unit mismatches: store the physical value as-is */
    }
    long v = lrint(phys * 100.0);
    if (v > INT16_MAX) v = INT16_MAX;
    if (v <= INT16_MIN) v = INT16_MIN + 1;
    return (int16_t)v;
}

/* ── Source file model ──────────────────────────────────────────────── */

typedef enum {
    K_BRP = 0, K_PLD, K_SA2, K_EVE, K_CSL, K_OTHER
} imp_kind_t;

typedef struct {
    char        path[300];
    char        prefix[20];   /* "YYYYMMDD_HHMMSS" from the filename */
    int64_t     ts_dev_ms;    /* filename-derived device-domain start */
    imp_kind_t  kind;
} imp_file_t;

/* <prefix>_<KIND>.edf — case-insensitive suffix. */
static bool imp_classify(const char *dir_path, const char *name, imp_file_t *out)
{
    size_t nl = strlen(name);
    if (nl < 9) return false;
    const char *ext = name + nl - 4;
    if (strcasecmp(ext, ".edf") != 0) return false;
    if (nl < 20 || name[8] != '_') return false;

    char stem[16];
    memcpy(stem, name, 15);
    stem[15] = '\0';
    int64_t ts = imp_parse_prefix_ms(stem);
    if (ts < 0) return false;

    char kind[16];
    size_t kl = nl - 4 - 16;          /* between '<ts>_' and '.edf' */
    if (kl == 0 || kl >= sizeof(kind)) return false;
    memcpy(kind, name + 16, kl);
    kind[kl] = '\0';

    imp_kind_t k;
    if      (strcasecmp(kind, "BRP") == 0) k = K_BRP;
    else if (strcasecmp(kind, "PLD") == 0) k = K_PLD;
    else if (strcasecmp(kind, "SA2") == 0 || strcasecmp(kind, "SAD") == 0) k = K_SA2;
    else if (strcasecmp(kind, "EVE") == 0) k = K_EVE;
    else if (strcasecmp(kind, "CSL") == 0) k = K_CSL;
    else return false;

    memset(out, 0, sizeof(*out));
    snprintf(out->path, sizeof(out->path), "%s/%s", dir_path, name);
    memcpy(out->prefix, stem, 16);
    out->ts_dev_ms = ts;
    out->kind = k;
    return true;
}

/* ── SNTv4 stream writers (staging .part / .stg → rename on commit) ─── */

#define IMP_SNT4_BATCH 250u

static const char *const IMP_PLD_NAMES[12] = {
    "mask_press", "therapy_press", "epr_press", "leak",
    "resp_rate", "tid_vol", "min_vent", "tgt_vent",
    "ie_ratio", "snore", "flow_lim", "insp_time",
};

static const char *const IMP_PLD_UNITS_V4[12] = {
    "cmH2O", "cmH2O", "cmH2O", "L/min", "bpm", "L",
    "L/min", "L/min", "%", "index", "index", "s",
};

typedef struct {
    snt4_writer_t       *w4;
    char                 tmp_path[340];
    char                 final_path[330];
    uint16_t             stream_id;
    uint32_t             period_us;
    uint8_t              n_ch;
    int64_t              next_start_us;
    uint32_t             written;
    snt4_channel_desc_t  ch_descs[12];
    int16_t             *backing;
    uint32_t             fill;
} imp_snt4_w_t;

static esp_err_t imp_snt4_open(imp_snt4_w_t *w, const char *final_path,
                               const char *ext_suffix, const char *stream_type,
                               uint32_t period_us, uint8_t n_ch,
                               const char *const *ch_names,
                               const char *const *ch_units,
                               const char *const *ch_scales,
                               int64_t start_epoch_ms)
{
    memset(w, 0, sizeof(*w));
    if (n_ch == 0 || n_ch > 12) return ESP_ERR_INVALID_ARG;
    snprintf(w->final_path, sizeof(w->final_path), "%s", final_path);
    snprintf(w->tmp_path, sizeof(w->tmp_path), "%s%s", final_path, ext_suffix);

    w->backing = imp_malloc((size_t)n_ch * IMP_SNT4_BATCH * sizeof(int16_t));
    if (!w->backing) return ESP_ERR_NO_MEM;

    w->w4 = snt4_writer_open(w->tmp_path, false);
    if (!w->w4) {
        free(w->backing);
        w->backing = NULL;
        ESP_LOGE(TAG, "import: cannot create %s: %s", w->tmp_path, strerror(errno));
        return ESP_FAIL;
    }

    w->stream_id = 1u;
    w->period_us = period_us;
    w->n_ch = n_ch;
    w->next_start_us = start_epoch_ms * 1000LL;

    char *schema = imp_malloc(2048);
    if (!schema) {
        snt4_writer_close(w->w4);
        w->w4 = NULL;
        free(w->backing);
        w->backing = NULL;
        unlink(w->tmp_path);
        return ESP_ERR_NO_MEM;
    }

    int pos = snprintf(schema, 2048,
                       "{\"stream_type\":\"%s\",\"source\":\"edf_import\",\"kind\":\"periodic\","
                       "\"period_us\":[%u,1],\"default_encoding\":1,\"channels\":[",
                       stream_type, (unsigned)period_us);
    for (uint8_t c = 0; c < n_ch && pos > 0 && pos < 1900; c++) {
        snprintf(w->ch_descs[c].name, sizeof(w->ch_descs[c].name), "%s", ch_names[c]);
        w->ch_descs[c].dtype = SNT4_DTYPE_I16;
        w->ch_descs[c].encoding_override = -1;
        pos += snprintf(schema + pos, (size_t)(2048 - pos),
                        "%s{\"name\":\"%s\",\"unit\":\"%s\",\"dtype\":\"i16\",\"scale\":%s,\"missing\":-32768}",
                        c ? "," : "", ch_names[c], ch_units[c], ch_scales[c]);
    }
    if (pos > 0 && pos < 2040) {
        pos += snprintf(schema + pos, (size_t)(2048 - pos), "]}");
    }

    int rc = (pos > 0 && pos < 2048) ? snt4_writer_write_schema(w->w4, 1u, 0u, schema) : -1;
    free(schema);
    if (rc != 0) {
        snt4_writer_close(w->w4);
        w->w4 = NULL;
        free(w->backing);
        w->backing = NULL;
        unlink(w->tmp_path);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t imp_snt4_flush_batch(imp_snt4_w_t *w)
{
    if (!w->w4 || w->fill == 0) return ESP_OK;
    if (w->n_ch > 12) return ESP_FAIL;
    const void *ptrs[12] = {0};
    for (uint8_t c = 0; c < w->n_ch; c++) {
        ptrs[c] = w->backing + (size_t)c * IMP_SNT4_BATCH;
    }
    uint64_t dur_us = (uint64_t)w->fill * (uint64_t)w->period_us;
    if (snt4_writer_write_block(w->w4, w->stream_id, w->next_start_us, dur_us,
                                w->fill, 0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                w->ch_descs, ptrs, w->n_ch) != 0) {
        return ESP_FAIL;
    }
    w->next_start_us += (int64_t)dur_us;
    w->fill = 0;
    return ESP_OK;
}

/* Write n interleaved frames (n_channels each) and bump the count. */
static esp_err_t imp_snt4_frames(imp_snt4_w_t *w, const int16_t *frames, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        const int16_t *fr = frames + (size_t)i * w->n_ch;
        for (uint8_t c = 0; c < w->n_ch; c++) {
            w->backing[(size_t)c * IMP_SNT4_BATCH + w->fill] = fr[c];
        }
        w->fill++;
        w->written++;
        if (w->fill == IMP_SNT4_BATCH) {
            if (imp_snt4_flush_batch(w) != ESP_OK) return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/* Flush + fsync + close; leaves the .part/.stg in place. */
static esp_err_t imp_snt4_finish(imp_snt4_w_t *w)
{
    esp_err_t ret = ESP_OK;
    if (w->w4) {
        if (imp_snt4_flush_batch(w) != ESP_OK) ret = ESP_FAIL;
        if (snt4_writer_close(w->w4) != 0) ret = ESP_FAIL;
        w->w4 = NULL;
    }
    free(w->backing);
    w->backing = NULL;
    return ret;
}

static void imp_snt4_abort(imp_snt4_w_t *w)
{
    if (w->w4) { snt4_writer_close(w->w4); w->w4 = NULL; }
    free(w->backing);
    w->backing = NULL;
    unlink(w->tmp_path);
}

/* ── Waveform converters ────────────────────────────────────────────── */

/* BRP.edf → _flow.snt.part (1ch 25Hz) + _press.snt.part (1ch 25Hz) +
 * _flow_mm.snt.stg (2ch 1Hz min/max envelope for _overview.snt). */
static esp_err_t conv_brp(imp_edf_t *e, const char *dir, const char *id,
                          int64_t wav_ntp_ms, uint32_t *out_n,
                          uint32_t *out_n_press, uint32_t *out_n_mm)
{
    int fi = imp_sig_find(e, "Flow");
    if (fi < 0) fi = imp_sig_find(e, "BlowFlow");
    int pi = imp_sig_find(e, "Press");
    if (pi < 0) pi = imp_sig_find(e, "MaskPress");
    if (fi < 0) {
        ESP_LOGW(TAG, "import: %s has no Flow signal — skipped", e->path);
        return ESP_ERR_NOT_FOUND;
    }
    const imp_sig_t *fs = &e->sigs[fi];

    static const char *const k_f_n[1]  = { "flow" };
    static const char *const k_f_u[1]  = { "L/min" };
    static const char *const k_f_s[1]  = { "0.6" };
    static const char *const k_p_n[1]  = { "press" };
    static const char *const k_p_u[1]  = { "cmH2O" };
    static const char *const k_p_s[1]  = { "0.01" };
    static const char *const k_m_n[2]  = { "flow_min", "flow_max" };
    static const char *const k_m_u[2]  = { "L/min", "L/min" };
    static const char *const k_m_s[2]  = { "0.6", "0.6" };

    char p[400];
    imp_snt4_w_t wf, wp, wm;
    memset(&wp, 0, sizeof(wp));
    snprintf(p, sizeof(p), "%s/%s_flow.snt", dir, id);
    if (imp_snt4_open(&wf, p, ".part", "cpap.flow", 40000u, 1, k_f_n, k_f_u, k_f_s, wav_ntp_ms) != ESP_OK)
        return ESP_FAIL;
    snprintf(p, sizeof(p), "%s/%s_press.snt", dir, id);
    if (pi >= 0 && imp_snt4_open(&wp, p, ".part", "cpap.press", 40000u, 1, k_p_n, k_p_u, k_p_s, wav_ntp_ms) != ESP_OK) {
        imp_snt4_abort(&wf); return ESP_FAIL;
    }
    snprintf(p, sizeof(p), "%s/%s_flow_mm.snt", dir, id);
    if (imp_snt4_open(&wm, p, ".stg", "cpap.flow_mm", 1000000u, 2, k_m_n, k_m_u, k_m_s, wav_ntp_ms) != ESP_OK) {
        imp_snt4_abort(&wf); if (pi >= 0) imp_snt4_abort(&wp); return ESP_FAIL;
    }

    FILE *f = fopen(e->path, "rb");
    if (!f) { imp_snt4_abort(&wf); if (pi >= 0) imp_snt4_abort(&wp); imp_snt4_abort(&wm); return ESP_FAIL; }

    esp_err_t ret = ESP_FAIL;
    uint8_t *rec = imp_malloc((size_t)e->rec_stride);
    if (!rec) { fclose(f); goto out_abort; }

    {
        int16_t mm_min = INT16_MAX, mm_max = INT16_MIN + 1;
        int mm_fill = 0;
        for (int64_t r = 0; r < e->n_records; r++) {
            if (!imp_edf_read_rec(e, f, r, rec)) {
                ESP_LOGW(TAG, "import: %s torn at record %lld", e->path, (long long)r);
                break;
            }
            /* A record that fails its CRC trailer is positional noise
             * (torn tail or media rot) — keep its slot as missing. */
            bool ok = imp_edf_rec_crc_ok(e, rec);
            const uint8_t *fblk = rec + fs->rec_off;
            const uint8_t *pblk = (pi >= 0) ? rec + e->sigs[pi].rec_off : NULL;
            for (int s = 0; s < fs->spr; s++) {
                int16_t sv = SNT_MISSING;
                if (ok) {
                    int16_t fv;
                    memcpy(&fv, fblk + s * 2, 2);
                    sv = imp_dig_to_snt(fs, fv, false, "L/s");
                }
                if (imp_snt4_frames(&wf, &sv, 1) != ESP_OK) goto out_free;
                if (pblk) {
                    int16_t sp = SNT_MISSING;
                    if (ok) {
                        int16_t pv;
                        memcpy(&pv, pblk + s * 2, 2);
                        sp = imp_dig_to_snt(&e->sigs[pi], pv, false, "cmH2O");
                    }
                    if (imp_snt4_frames(&wp, &sp, 1) != ESP_OK) goto out_free;
                }
                if (sv == SNT_MISSING) { /* keep envelope clean */ }
                else {
                    if (sv < mm_min) mm_min = sv;
                    if (sv > mm_max) mm_max = sv;
                }
                if (++mm_fill == 25) {
                    int16_t mm[2] = {
                        (mm_min == INT16_MAX) ? SNT_MISSING : mm_min,
                        (mm_max == (int16_t)(INT16_MIN + 1)) ? SNT_MISSING : mm_max,
                    };
                    if (imp_snt4_frames(&wm, mm, 1) != ESP_OK) goto out_free;
                    mm_min = INT16_MAX; mm_max = INT16_MIN + 1; mm_fill = 0;
                }
            }
        }
    }
    if (imp_snt4_finish(&wf) != ESP_OK) goto out_free;
    if (pi >= 0 && imp_snt4_finish(&wp) != ESP_OK) goto out_free;
    if (imp_snt4_finish(&wm) != ESP_OK) goto out_free;
    *out_n = wf.written;
    *out_n_press = (pi >= 0) ? wp.written : 0;
    *out_n_mm = wm.written;
    ret = ESP_OK;

out_free:
    free(rec);
    fclose(f);
out_abort:
    if (ret != ESP_OK) {
        imp_snt4_abort(&wf); if (pi >= 0) imp_snt4_abort(&wp); imp_snt4_abort(&wm);
    }
    /* Success: flow/press .part and flow_mm .stg are flushed; commit/augment
     * folds .stg into _overview.snt.part and publish_parts() renames them. */
    return ret;
}

/* SA2.edf/SAD.edf → _sa2.snt.stg (2ch 1Hz: Pulse, SpO2). */
static esp_err_t conv_sa2(imp_edf_t *e, const char *dir, const char *id,
                          int64_t wav_ntp_ms, uint32_t *out_n)
{
    int pi = imp_sig_find(e, "Pulse");
    int si = imp_sig_find(e, "SpO2");
    if (pi < 0 && si < 0) return ESP_ERR_NOT_FOUND;

    static const char *const k_s_n[2] = { "pulse", "spo2" };
    static const char *const k_s_u[2] = { "bpm", "%" };
    static const char *const k_s_s[2] = { "0.01", "0.01" };

    char p[400];
    snprintf(p, sizeof(p), "%s/%s_sa2.snt", dir, id);
    imp_snt4_w_t w;
    if (imp_snt4_open(&w, p, ".stg", "cpap.sa2", 1000000u, 2, k_s_n, k_s_u, k_s_s, wav_ntp_ms) != ESP_OK)
        return ESP_FAIL;

    FILE *f = fopen(e->path, "rb");
    if (!f) { imp_snt4_abort(&w); return ESP_FAIL; }
    esp_err_t ret = ESP_FAIL;
    uint8_t *rec = imp_malloc((size_t)e->rec_stride);
    if (!rec) { fclose(f); imp_snt4_abort(&w); return ESP_FAIL; }

    for (int64_t r = 0; r < e->n_records; r++) {
        if (!imp_edf_read_rec(e, f, r, rec)) {
            ESP_LOGW(TAG, "import: %s torn at record %lld", e->path, (long long)r);
            break;
        }
        bool ok = imp_edf_rec_crc_ok(e, rec);
        int n = e->sigs[pi >= 0 ? pi : si].spr;
        for (int s = 0; s < n; s++) {
            int16_t fr[2] = { SNT_MISSING, SNT_MISSING };
            if (ok && pi >= 0) {
                int16_t d; memcpy(&d, rec + e->sigs[pi].rec_off + s * 2, 2);
                fr[0] = imp_dig_to_snt(&e->sigs[pi], d, true, "bpm");
            }
            if (ok && si >= 0) {
                int16_t d; memcpy(&d, rec + e->sigs[si].rec_off + s * 2, 2);
                fr[1] = imp_dig_to_snt(&e->sigs[si], d, true, "%");
            }
            if (imp_snt4_frames(&w, fr, 1) != ESP_OK) goto out;
        }
    }
    ret = imp_snt4_finish(&w);
out:
    free(rec);
    fclose(f);
    if (ret != ESP_OK) { imp_snt4_abort(&w); return ret; }
    *out_n = w.written;
    return ESP_OK;   /* staged .stg */
}

/* Write an all-SNT_MISSING sa2.snt.stg covering `secs` seconds. */
static esp_err_t write_missing_sa2(const char *dir, const char *id,
                                   int64_t start_ntp_ms, uint32_t secs,
                                   uint32_t *out_n)
{
    static const char *const k_s_n[2] = { "pulse", "spo2" };
    static const char *const k_s_u[2] = { "bpm", "%" };
    static const char *const k_s_s[2] = { "0.01", "0.01" };

    char p[400];
    snprintf(p, sizeof(p), "%s/%s_sa2.snt", dir, id);
    imp_snt4_w_t w;
    if (imp_snt4_open(&w, p, ".stg", "cpap.sa2", 1000000u, 2, k_s_n, k_s_u, k_s_s, start_ntp_ms) != ESP_OK)
        return ESP_FAIL;
    int16_t fr[2] = { SNT_MISSING, SNT_MISSING };
    esp_err_t ret = ESP_OK;
    for (uint32_t i = 0; i < secs && ret == ESP_OK; i++)
        ret = imp_snt4_frames(&w, fr, 1);
    if (ret == ESP_OK) ret = imp_snt4_finish(&w);
    if (ret != ESP_OK) { imp_snt4_abort(&w); return ret; }
    *out_n = w.written;
    return ESP_OK;   /* staged .stg */
}

/* PLD.edf → _pld.snt.stg (12ch 0.5Hz). */
static const char *const PLD_LABELS[12][2] = {
    { "MaskPress", NULL }, { "Press", NULL },     { "EprPress", NULL },
    { "Leak", NULL },      { "RespRate", "RR" },  { "TidVol", "Vt" },
    { "MinVent", "MV" },   { "TgtVent", "TgMV" }, { "IERatio", "I:E" },
    { "Snore", NULL },     { "FlowLim", "FL" },   { "Ti", NULL },
};
static const char *const PLD_UNITS[12] = {
    "cmH2O", "cmH2O", "cmH2O", "L/s", "bpm", "L",
    "L/min", "L/min", "%", "", "", "s",
};

static esp_err_t conv_pld(imp_edf_t *e, const char *dir, const char *id,
                          int64_t wav_ntp_ms, uint32_t *out_n)
{
    static const char *const k_pld_scales[12] = {
        "0.01", "0.01", "0.01", "0.6", "0.01", "0.01",
        "0.01", "0.01", "0.01", "0.01", "0.01", "0.01",
    };

    int map[12];
    bool taken[IMP_MAX_SIGS] = {0};
    for (int ch = 0; ch < 12; ch++) {
        map[ch] = -1;
        for (int a = 0; a < 2 && PLD_LABELS[ch][a] && map[ch] < 0; a++) {
            size_t n = strlen(PLD_LABELS[ch][a]);
            for (int i = 0; i < e->n_sigs; i++) {
                if (taken[i] || e->sigs[i].is_crc || e->sigs[i].is_annot) continue;
                const char *lbl = e->sigs[i].label;
                if (strncasecmp(lbl, PLD_LABELS[ch][a], n) == 0 &&
                    (lbl[n] == '\0' || lbl[n] == '.')) {
                    map[ch] = i;
                    taken[i] = true;
                    break;
                }
            }
        }
    }
    if (map[0] < 0 && map[1] < 0) return ESP_ERR_NOT_FOUND;  /* not a PLD */

    char p[400];
    snprintf(p, sizeof(p), "%s/%s_pld.snt", dir, id);
    imp_snt4_w_t w;
    if (imp_snt4_open(&w, p, ".stg", "cpap.pld", 2000000u, 12,
                      IMP_PLD_NAMES, IMP_PLD_UNITS_V4, k_pld_scales, wav_ntp_ms) != ESP_OK)
        return ESP_FAIL;

    FILE *f = fopen(e->path, "rb");
    if (!f) { imp_snt4_abort(&w); return ESP_FAIL; }
    esp_err_t ret = ESP_FAIL;
    uint8_t *rec = imp_malloc((size_t)e->rec_stride);
    if (!rec) { fclose(f); imp_snt4_abort(&w); return ESP_FAIL; }

    for (int64_t r = 0; r < e->n_records; r++) {
        if (!imp_edf_read_rec(e, f, r, rec)) {
            ESP_LOGW(TAG, "import: %s torn at record %lld", e->path, (long long)r);
            break;
        }
        bool ok = imp_edf_rec_crc_ok(e, rec);
        /* Sample count = min spr over matched signals (they should agree). */
        int n = INT16_MAX;
        for (int ch = 0; ch < 12; ch++)
            if (map[ch] >= 0 && e->sigs[map[ch]].spr < n) n = e->sigs[map[ch]].spr;
        if (n <= 0 || n > 600) break;
        for (int s = 0; s < n; s++) {
            int16_t fr[12] = {0};
            if (!ok) {
                for (int ch = 0; ch < 12; ch++)
                    if (map[ch] >= 0) fr[ch] = SNT_MISSING;
            } else {
                for (int ch = 0; ch < 12; ch++) {
                    if (map[ch] < 0) continue;   /* unpopulated channel → 0 */
                    int16_t d;
                    memcpy(&d, rec + e->sigs[map[ch]].rec_off + s * 2, 2);
                    fr[ch] = imp_dig_to_snt(&e->sigs[map[ch]], d, ch == 10,
                                            PLD_UNITS[ch]);
                }
            }
            if (imp_snt4_frames(&w, fr, 1) != ESP_OK) goto out;
        }
    }
    ret = imp_snt4_finish(&w);
out:
    free(rec);
    fclose(f);
    if (ret != ESP_OK) { imp_snt4_abort(&w); return ret; }
    *out_n = w.written;
    return ESP_OK;   /* staged .stg */
}

/* ── Annotation (TAL) → _events.snt ─────────────────────────────────── */

typedef struct {
    int64_t onset_ms;       /* relative to the EDF file's own start */
    int64_t dur_ms;
    char    label[64];
} imp_ev_t;

typedef struct {
    imp_ev_t *ev;
    int      n, cap;
} imp_ev_list_t;

/* Parse one TAL: "+<onset>[\x15<dur>]\x14<label>\x14[<label>\x14]...\x00".
 * Onsets are relative to the owning record's start. */
static int tal_events(const uint8_t *p, const uint8_t *end, double rec_onset_s,
                      imp_ev_list_t *L, bool csl)
{
    int added = 0;
    /* TALs are individually NUL-terminated; the channel is NUL-padded, so
     * a '\0' means "next TAL", not end-of-record. */
    while (p < end) {
        if (*p != '+' && *p != '-') { p++; continue; }
        char *q;
        double onset = strtod((const char *)p, &q);
        if (q == (char *)p) { p++; continue; }
        p = (const uint8_t *)q;
        double dur = 0;
        if (p < end && *p == 0x15) {
            dur = strtod((const char *)p + 1, &q);
            if (q == (char *)p + 1) dur = 0;
            p = (const uint8_t *)q;
        }
        if (p >= end || *p != 0x14) continue;
        p++;
        /* annotation strings until NUL or non-printable */
        while (p < end && *p != '\0' && *p != 0x14) {
            const uint8_t *s = p;
            while (p < end && *p && *p != 0x14 && *p != 0x15 && *p >= 0x20) p++;
            size_t ln = (size_t)(p - s);
            if (ln > 0 && ln < sizeof(((imp_ev_t *)0)->label)) {
                if (L->n >= L->cap) {
                    int ncap = L->cap ? L->cap * 2 : 32;
                    imp_ev_t *t = imp_realloc(L->ev, (size_t)ncap * sizeof(imp_ev_t));
                    if (!t) return -1;
                    L->ev = t; L->cap = ncap;
                }
                imp_ev_t *e = &L->ev[L->n];
                e->onset_ms = (int64_t)llround((rec_onset_s + onset) * 1000.0);
                e->dur_ms   = csl ? 0 : (int64_t)llround(dur * 1000.0);
                memcpy(e->label, s, ln);
                e->label[ln] = '\0';
                L->n++; added++;
            }
            if (p < end && *p == 0x14) p++;
        }
        while (p < end && *p == '\0') p++;
    }
    return added;
}

/* EDF+D annotation label → canonical AS11 JSON event name. */
static const char *imp_event_name(const char *label, bool csl)
{
    if (csl) {
        if (!strcmp(label, "CSR Start")) return "CsrStart";
        if (!strcmp(label, "CSR End"))   return "CsrEnd";
        return NULL;
    }
    if (!strcmp(label, "Obstructive Apnea"))   return "ObstructiveApneaEnd";
    if (!strcmp(label, "Central Apnea"))       return "CentralApneaEnd";
    if (!strcmp(label, "Hypopnea"))            return "HypopneaEnd";
    if (!strcmp(label, "Arousal"))             return "ReraEnd";
    if (!strcmp(label, "RERA"))                return "ReraEnd";
    if (!strcmp(label, "Apnea"))               return "ApneaEnd";
    if (!strcmp(label, "Unclassified Apnea"))  return "ApneaEnd";
    return NULL;   /* "Recording starts" and anything unknown */
}

static int imp_event_cmp(const void *a, const void *b)
{
    const imp_ev_t *x = a, *y = b;
    if (x->onset_ms != y->onset_ms) return x->onset_ms < y->onset_ms ? -1 : 1;
    return strcmp(x->label, y->label);
}

/* Collect all annotation events from an EDF+D file (EVE or CSL). */
static esp_err_t collect_tal(const char *path, imp_ev_list_t *L, bool csl)
{
    imp_edf_t *e = imp_malloc(sizeof(imp_edf_t));
    if (!e) return ESP_ERR_NO_MEM;
    if (imp_edf_open(e, path) != ESP_OK) { free(e); return ESP_FAIL; }

    FILE *f = fopen(path, "rb");
    if (!f) { free(e); return ESP_FAIL; }
    esp_err_t ret = ESP_OK;
    uint8_t *rec = imp_malloc((size_t)e->rec_stride);
    if (!rec) { fclose(f); free(e); return ESP_ERR_NO_MEM; }

    /* Locate the annotation channel */
    int ai = -1;
    for (int i = 0; i < e->n_sigs; i++)
        if (e->sigs[i].is_annot || e->sigs[i].spr > 1) { ai = i; break; }
    if (ai < 0) { ret = ESP_ERR_NOT_FOUND; goto out; }

    for (int64_t r = 0; r < e->n_records; r++) {
        if (!imp_edf_read_rec(e, f, r, rec)) {
            ESP_LOGW(TAG, "import: %s torn at record %lld", path, (long long)r);
            ret = ESP_FAIL;
            break;
        }
        if (!imp_edf_rec_crc_ok(e, rec)) {
            ESP_LOGW(TAG, "import: %s record %lld CRC fail — source kept",
                     path, (long long)r);
            ret = ESP_ERR_INVALID_CRC;
            break;
        }
        const uint8_t *blk = rec + e->sigs[ai].rec_off;
        if (tal_events(blk, blk + e->sigs[ai].spr * 2,
                       (double)r * e->rdur_s, L, csl) < 0) {
            ret = ESP_ERR_NO_MEM;
            break;
        }
    }
out:
    free(rec);
    fclose(f);
    free(e);
    return ret;
}

/* End of the last annotation (onset + duration) relative to the file's own
 * start, in ms; 0 when the file has none or can't be read. */
static esp_err_t imp_ann_span_ms(const char *path, bool csl, int64_t *out_end)
{
    imp_ev_list_t L = {0};
    int64_t end = 0;
    esp_err_t err = collect_tal(path, &L, csl);
    if (err == ESP_OK)
        for (int i = 0; i < L.n; i++) {
            int64_t t = L.ev[i].onset_ms + L.ev[i].dur_ms;
            if (t > end) end = t;
        }
    free(L.ev);
    if (err == ESP_OK) *out_end = end;
    return err;
}

/* Emit one EventNotification JSON line per event (each well under the
 * 512/640-byte consumer line buffers).  fmt_event_line is the single
 * source for the line format so in-memory renders stay byte-identical
 * to file output. */
static int fmt_event_line(char *line, size_t cap, const char *data_id,
                          const char *event, int64_t dev_ms, int dur_s,
                          int backdate_s, int64_t shift_ms)
{
    char iso[32];
    imp_dev_to_iso(dev_ms, iso, sizeof(iso));
    int64_t dur_us = (dur_s > 0) ? (int64_t)dur_s * 1000000LL : 0;
    int64_t t_us = (dev_ms + shift_ms) * 1000LL;
    if (dur_us > 0 && strstr(event, "End")) t_us -= dur_us;
    int n;
    if (backdate_s > 0)
        n = snprintf(line, cap,
            "{\"t_us\":%lld,\"dur_us\":%lld,\"type\":\"%s\",\"source\":\"edf_import\","
            "\"data\":{\"dataId\":\"%s\",\"event\":\"%s\",\"reportTime\":\"%s\","
            "\"backdateSeconds\":%d}}\n",
            (long long)t_us, (long long)dur_us, event, data_id, event, iso, backdate_s);
    else if (dur_s > 0)
        n = snprintf(line, cap,
            "{\"t_us\":%lld,\"dur_us\":%lld,\"type\":\"%s\",\"source\":\"edf_import\","
            "\"data\":{\"dataId\":\"%s\",\"event\":\"%s\",\"reportTime\":\"%s\","
            "\"durationSeconds\":%d}}\n",
            (long long)t_us, (long long)dur_us, event, data_id, event, iso, dur_s);
    else
        n = snprintf(line, cap,
            "{\"t_us\":%lld,\"dur_us\":%lld,\"type\":\"%s\",\"source\":\"edf_import\","
            "\"data\":{\"dataId\":\"%s\",\"event\":\"%s\",\"reportTime\":\"%s\"}}\n",
            (long long)t_us, (long long)dur_us, event, data_id, event, iso);
    return (n > 0 && n < (int)cap) ? n : -1;
}

static int emit_event_line(FILE *f, const char *data_id, const char *event,
                           int64_t dev_ms, int dur_s, int backdate_s,
                           int64_t shift_ms)
{
    char line[512];
    int n = fmt_event_line(line, sizeof(line), data_id, event, dev_ms,
                           dur_s, backdate_s, shift_ms);
    if (n <= 0) return -1;
    if ((int)fwrite(line, 1, (size_t)n, f) != n) return -1;
    return n;
}

typedef int (*imp_emit_fn)(void *ctx, const char *data_id,
                           const char *event, int64_t dev_ms, int dur_s,
                           int backdate_s, int64_t shift_ms);

static int emit_to_file(void *ctx, const char *data_id, const char *event,
                        int64_t dev_ms, int dur_s, int backdate_s,
                        int64_t shift_ms)
{
    return emit_event_line((FILE *)ctx, data_id, event, dev_ms, dur_s,
                           backdate_s, shift_ms);
}

typedef struct {
    char **v;      /* each entry is a malloc'd NUL-free line incl '\n' */
    int     n, cap;
} imp_line_set_t;

static int emit_to_set(void *ctx, const char *data_id, const char *event,
                       int64_t dev_ms, int dur_s, int backdate_s,
                       int64_t shift_ms)
{
    imp_line_set_t *S = (imp_line_set_t *)ctx;
    char line[512];
    int n = fmt_event_line(line, sizeof(line), data_id, event, dev_ms,
                           dur_s, backdate_s, shift_ms);
    if (n <= 0) return -1;
    if (S->n >= S->cap) {
        int ncap = S->cap ? S->cap * 2 : 64;
        char **t = imp_realloc(S->v, (size_t)ncap * sizeof(char *));
        if (!t) return -1;
        S->v = t; S->cap = ncap;
    }
    char *dup = imp_malloc((size_t)n + 1);
    if (!dup) return -1;
    memcpy(dup, line, (size_t)n + 1);
    S->v[S->n++] = dup;
    return n;
}

static void line_set_free(imp_line_set_t *S)
{
    for (int i = 0; i < S->n; i++) free(S->v[i]);
    free(S->v);
    S->v = NULL; S->n = S->cap = 0;
}

/* The full events render: synthetic Therapy/Mask window (device domain)
 * then respiratory (EVE) + CSR (CSL) annotations, byte-identical via emit. */
static esp_err_t events_render(const imp_file_t *eve_f,
                               const imp_file_t *csl_f,
                               int64_t t_eve_dev, int64_t t_wav_dev,
                               int64_t end_dev_ms, int64_t shift_ms,
                               imp_emit_fn emit, void *ctx,
                               uint32_t *out_events)
{
    esp_err_t ret = ESP_OK;
    uint32_t n_ev = 0;

    int64_t sess_start = (t_eve_dev >= 0) ? t_eve_dev : t_wav_dev;

    if (sess_start >= 0 &&
        emit(ctx, "UsageEvents-TherapyStatusEvents", "TherapyStart",
             sess_start, 0, 0, shift_ms) < 0) ret = ESP_FAIL;
    if (ret == ESP_OK && t_wav_dev >= 0 &&
        emit(ctx, "UsageEvents-TherapyStatusEvents", "MaskOn",
             t_wav_dev, 0, 0, shift_ms) < 0) ret = ESP_FAIL;
    if (ret == ESP_OK && t_wav_dev >= 0 && end_dev_ms > t_wav_dev &&
        emit(ctx, "UsageEvents-TherapyStatusEvents", "MaskOff",
             end_dev_ms, 0, 0, shift_ms) < 0) ret = ESP_FAIL;
    if (ret == ESP_OK && end_dev_ms > sess_start &&
        emit(ctx, "UsageEvents-TherapyStatusEvents", "TherapyStop",
             end_dev_ms, 0, 0, shift_ms) < 0) ret = ESP_FAIL;

    for (int pass = 0; pass < 2 && ret == ESP_OK; pass++) {
        const imp_file_t *src = pass ? csl_f : eve_f;
        if (!src) continue;
        bool csl = (pass == 1);
        imp_ev_list_t L = {0};
        esp_err_t cr = collect_tal(src->path, &L, csl);
        if (cr != ESP_OK) {
            ESP_LOGW(TAG, "import: %s annotations unreadable (%s) — source kept",
                     src->path, esp_err_to_name(cr));
            ret = cr;
        }
        if (cr == ESP_OK && L.n > 0) {
            qsort(L.ev, L.n, sizeof(imp_ev_t), imp_event_cmp);
            for (int i = 0; i < L.n && ret == ESP_OK; i++) {
                const char *name = imp_event_name(L.ev[i].label, csl);
                if (!name) continue;
                if (emit(ctx, "TherapyEvents-RespiratoryEvents",
                         name, src->ts_dev_ms + L.ev[i].onset_ms,
                         (int)(L.ev[i].dur_ms / 1000), 0, shift_ms) < 0)
                    ret = ESP_FAIL;
                else
                    n_ev++;
            }
        }
        free(L.ev);
    }
    if (ret == ESP_OK) *out_events = n_ev;
    return ret;
}

/* Build staged <id>_events.snt.stg (JSONL lines for _overview.snt). */
static esp_err_t write_events_snt(const char *dir, const char *id,
                                  const imp_file_t *eve_f, const imp_file_t *csl_f,
                                  int64_t t_eve_dev, int64_t t_wav_dev,
                                  int64_t end_dev_ms, int64_t shift_ms,
                                  uint32_t *out_events)
{
    char tmp[408];
    snprintf(tmp, sizeof(tmp), "%s/%s_events.snt.stg", dir, id);
    FILE *f = fopen(tmp, "w");
    if (!f) return ESP_FAIL;
    esp_err_t ret = events_render(eve_f, csl_f, t_eve_dev, t_wav_dev,
                                  end_dev_ms, shift_ms, emit_to_file, f, out_events);
    if (ret == ESP_OK) ret = imp_flush_close(f, tmp);
    else fclose(f);
    if (ret != ESP_OK) { unlink(tmp); return ret; }
    return ESP_OK;
}

/* Collect the TherapyEvents lines the offered annotation files would emit. */
static esp_err_t collect_ann_lines(const imp_file_t *eve_f,
                                   const imp_file_t *csl_f,
                                   int64_t shift_ms,
                                   imp_line_set_t *S, uint32_t *out_events)
{
    esp_err_t ret = ESP_OK;
    uint32_t n_ev = 0;
    for (int pass = 0; pass < 2 && ret == ESP_OK; pass++) {
        const imp_file_t *src = pass ? csl_f : eve_f;
        if (!src) continue;
        bool csl = (pass == 1);
        imp_ev_list_t L = {0};
        esp_err_t cr = collect_tal(src->path, &L, csl);
        if (cr != ESP_OK) {
            ESP_LOGW(TAG, "import: %s annotations unreadable (%s)",
                     src->path, esp_err_to_name(cr));
            ret = ESP_FAIL;
        }
        if (ret == ESP_OK && L.n > 0) {
            qsort(L.ev, L.n, sizeof(imp_ev_t), imp_event_cmp);
            for (int i = 0; i < L.n && ret == ESP_OK; i++) {
                const char *name = imp_event_name(L.ev[i].label, csl);
                if (!name) continue;
                if (emit_to_set(S, "TherapyEvents-RespiratoryEvents",
                                name, src->ts_dev_ms + L.ev[i].onset_ms,
                                (int)(L.ev[i].dur_ms / 1000), 0, shift_ms) < 0)
                    ret = ESP_FAIL;
                else
                    n_ev++;
            }
        }
        free(L.ev);
    }
    if (ret == ESP_OK) *out_events = n_ev;
    return ret;
}

/* ── Identification / settings resolution ───────────────────────────── */

/* Parse SRN=/MID=/VID= out of an EDF recording_id into a flat ident JSON. */
static cJSON *ident_from_rec_id(const char *rec_id)
{
    char srn[32] = "", mid[8] = "", vid[8] = "";
    const char *p;
    if ((p = strstr(rec_id, "SRN="))) sscanf(p + 4, "%31s", srn);
    if ((p = strstr(rec_id, "MID="))) sscanf(p + 4, "%7s", mid);
    if ((p = strstr(rec_id, "VID="))) sscanf(p + 4, "%7s", vid);
    /* Strip any trailing spaces the %s scan picked up */
    imp_trim(srn); imp_trim(mid); imp_trim(vid);

    cJSON *j = cJSON_CreateObject();
    if (!j) return NULL;
    if (srn[0]) cJSON_AddStringToObject(j, "SerialNumber", srn);
    if (mid[0]) {
        cJSON_AddNumberToObject(j, "PlatformIdentifier", atoi(mid));
        /* MID identifies the platform family: < 40 → AirSense 10 */
        cJSON_AddStringToObject(j, "ProductName",
                                atoi(mid) >= 40 ? "AirSense 11" : "AirSense 10");
    }
    if (vid[0]) cJSON_AddNumberToObject(j, "VariantIdentifier", atoi(vid));
    if (!srn[0] && !mid[0]) { cJSON_Delete(j); return NULL; }
    return j;
}

/* AS11 Identification.json: {"FlowGenerator":{"IdentificationProfiles":{
 * "Product":{...},"Hardware":{...},"Software":{...}}}} → flat ident. */
static cJSON *ident_from_ident_json(const cJSON *root)
{
    const cJSON *fg = cJSON_GetObjectItem(root, "FlowGenerator");
    const cJSON *ip = cJSON_GetObjectItem(fg ? fg : root, "IdentificationProfiles");
    if (!ip) return NULL;
    cJSON *out = cJSON_CreateObject();
    static const char *const secs[] = { "Product", "Hardware", "Software" };
    for (int s = 0; s < 3; s++) {
        const cJSON *sec = cJSON_GetObjectItem(ip, secs[s]);
        if (!sec) continue;
        cJSON *v = sec->child;
        while (v) {
            if (cJSON_IsString(v) || cJSON_IsNumber(v)) {
                cJSON *cp = cJSON_CreateString(v->valuestring ? v->valuestring : "");
                if (cJSON_IsNumber(v)) { cJSON_Delete(cp); cp = cJSON_CreateNumber(v->valuedouble); }
                cJSON_AddItemToObject(out, v->string, cp);
            }
            v = v->next;
        }
    }
    return out;
}

/* AS10 Identification.tgt: "#KEY VALUE" lines → flat ident.  Values are
 * written as hex by ResMed firmware (#MID 0024 → 0x24). */
static cJSON *ident_from_tgt(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    cJSON *j = cJSON_CreateObject();
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] != '#') continue;
        char key[16], val[200];
        if (sscanf(line + 1, "%15s %199[^\n]", key, val) != 2) continue;
        imp_trim(val);
        if (!strcmp(key, "SRN"))      cJSON_AddStringToObject(j, "SerialNumber", val);
        else if (!strcmp(key, "PCD")) cJSON_AddStringToObject(j, "ProductCode", val);
        else if (!strcmp(key, "PNA")) {
            for (char *c = val; *c; c++) if (*c == '_') *c = ' ';
            cJSON_AddStringToObject(j, "ProductName", val);
        }
        else if (!strcmp(key, "MID")) cJSON_AddNumberToObject(j, "PlatformIdentifier", (int)strtol(val, NULL, 16));
        else if (!strcmp(key, "VID")) cJSON_AddNumberToObject(j, "VariantIdentifier", (int)strtol(val, NULL, 16));
        else if (!strcmp(key, "CID")) cJSON_AddStringToObject(j, "ConfigurationIdentifier", val);
        else if (!strcmp(key, "SID")) cJSON_AddStringToObject(j, "SoftwareIdentifier", val);
        else if (!strcmp(key, "RGN")) cJSON_AddStringToObject(j, "ProductGeographicIdentifier", val);
    }
    fclose(f);
    return j;
}

static cJSON *read_json_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) { fclose(f); return NULL; }
    char *buf = imp_malloc(sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, sz, f);
    fclose(f);
    buf[rd] = '\0';
    cJSON *j = cJSON_Parse(buf);
    free(buf);
    return j;
}

/* Native day snapshots are durable evidence: reject short reads, embedded
 * NULs and trailing junk instead of accepting a valid JSON prefix. */
static cJSON *read_native_day_json(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 256 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = imp_malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    bool ok = rd == (size_t)sz && !ferror(f);
    if (fclose(f) != 0) ok = false;
    buf[sz] = '\0';
    cJSON *j = ok && !memchr(buf, '\0', (size_t)sz)
               ? cJSON_ParseWithLengthOpts(buf, (size_t)sz + 1, NULL, true) : NULL;
    free(buf);
    return j;
}

/* A parse failure can also be an allocation or I/O failure. Only quarantine
 * bytes which cannot be JSON regardless of parser memory availability. */
static bool json_file_provably_corrupt(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char buf[256];
    size_t n;
    bool nonspace = false, invalid = false;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t i = 0; i < n; i++) {
            unsigned char ch = buf[i];
            if (ch < 0x20 && ch != '\t' && ch != '\r' && ch != '\n')
                invalid = true;
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
                nonspace = true;
        }
    }
    bool complete = !ferror(f);
    if (fclose(f) != 0) complete = false;
    return complete && (invalid || !nonspace);
}

static esp_err_t write_json_atomic(const char *path, const cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    if (!s) return ESP_ERR_NO_MEM;
    char tmp[340];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) { free(s); return ESP_FAIL; }
    esp_err_t ret = (fputs(s, f) >= 0 && fputc('\n', f) == '\n')
                    ? imp_flush_close(f, tmp) : (fclose(f), ESP_FAIL);
    free(s);
    if (ret != ESP_OK) { unlink(tmp); return ret; }
    if (imp_rename_replace(tmp, path) != 0) { unlink(tmp); return ESP_FAIL; }
    return ESP_OK;
}

/* ── Protobuf spool encoder ─────────────────────────────────────────── */

typedef struct { uint8_t *buf; size_t len, cap; bool ovf; } pbuf_t;

static void pbuf_put(pbuf_t *b, const void *d, size_t n)
{
    if (b->ovf) return;
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + n) nc *= 2;
        uint8_t *t = imp_realloc(b->buf, nc);
        if (!t) { b->ovf = true; return; }
        b->buf = t; b->cap = nc;
    }
    memcpy(b->buf + b->len, d, n);
    b->len += n;
}

static void pbuf_varint(pbuf_t *b, uint64_t v)
{
    uint8_t tmp[10]; int n = 0;
    do { tmp[n++] = (uint8_t)(v | 0x80); v >>= 7; } while (v);
    tmp[n - 1] &= 0x7F;
    pbuf_put(b, tmp, n);
}

static void pbuf_field_varint(pbuf_t *b, int field, int64_t v)
{
    pbuf_varint(b, (uint64_t)(field << 3));
    pbuf_varint(b, (uint64_t)v);   /* negative → 10-byte two's complement */
}

static void pbuf_field_bytes(pbuf_t *b, int field, const uint8_t *d, size_t n)
{
    pbuf_varint(b, ((uint64_t)field << 3) | 2);
    pbuf_varint(b, n);
    pbuf_put(b, d, n);
}

/* Field numbers — mirrors edf_summary.c's SUM_F_* / sub-field map. */
enum {
    SF_PERIOD_START = 2, SF_PERIOD_END = 3, SF_DURATION_MIN = 5,
    SF_SESSION_MODE = 6,
    SF_AHI = 7, SF_AI = 8, SF_HI = 9, SF_OAI = 10, SF_CAI = 11,
    SF_UAI = 12, SF_RIN = 13, SF_LEAK = 14, SF_INSP_PRESS = 15,
    SF_CSR = 16, SF_SAU = 17, SF_SPONT_TRIG = 18, SF_SPONT_CYC = 19,
    SF_EXP_PRESS = 20, SF_MEAN_MASK_PRESS = 21, SF_TIDAL_VOL = 22,
    SF_MIN_VENT = 23, SF_TGT_VENT = 24, SF_RESP_RATE = 25,
    SF_INSP_DUR = 26, SF_IE_RATIO = 27, SF_SPO2 = 28,
    SF_AMB_HUMID = 29, SF_HUM_TEMP = 30, SF_HTUBE_TEMP = 31,
    SF_HUM_POWER = 32, SF_HTUBE_POWER = 33,
    SF_HUM_CONNECTED = 34, SF_TUBE_CONNECTED = 35,
    SF_BLOWER_PRESS = 36, SF_RESP_FLOW = 37, SF_BLOWER_FLOW = 38,
    SF_SESSION_COUNT = 39, SF_CLOCK_B = 40,
};

/* A decoded STR record, ready to re-encode as a Summary protobuf day. */
typedef struct {
    int      day_number;                 /* "Date" signal (days since 1970) */
    int64_t  mask_on[20], mask_off[20];  /* minutes from local noon, -1 pad */
    int      n_pairs;
    int      duration_min;
    int      mode_dig;                   /* STR "Mode" digital value */
    /* scalars[field] holds the spool raw value; metric subs in metrics. */
    int64_t  scalars[64];
    bool     has_scalar[64];
    struct { int64_t v[6]; bool has[6]; } metrics[64];
} str_day_t;

/* STR label → (field, sub, num, den) inverting spool_to_edf/raw conventions.
 * sub==0 → plain scalar field; else metric submessage sub-field index.
 * raw = dig * den / num (inverse of spool_to_edf's raw*num/den). */
typedef struct { const char *label; int field, sub, num, den; } str_map_t;
static const str_map_t STR_MAP[] = {
    { "BlowPress.95",  SF_BLOWER_PRESS,     3, 1, 2 },
    { "BlowPress.5",   SF_BLOWER_PRESS,     1, 1, 2 },
    { "Flow.95",       SF_RESP_FLOW,        3, 5, 1 },
    { "Flow.5",        SF_RESP_FLOW,        1, 5, 1 },
    { "BlowFlow.50",   SF_BLOWER_FLOW,      2, 5, 1 },
    { "AmbHumidity.50",SF_AMB_HUMID,        2, 1, 10 },
    { "HumTemp.50",    SF_HUM_TEMP,         2, 1, 10 },
    { "HTubeTemp.50",  SF_HTUBE_TEMP,       2, 1, 10 },
    { "HTubePow.50",   SF_HTUBE_POWER,      2, 1, 10 },
    { "HumPow.50",     SF_HUM_POWER,        2, 1, 10 },
    { "SpO2.50",       SF_SPO2,             2, 1, 100 },
    { "SpO2.95",       SF_SPO2,             3, 1, 100 },
    { "SpO2.Max",      SF_SPO2,             4, 1, 100 },
    { "SpO2Thresh",    SF_SAU,              0, 1, 1 },
    { "SpontTrig%",    SF_SPONT_TRIG,       0, 1, 50 },
    { "SpontCyc%",     SF_SPONT_CYC,        0, 1, 50 },
    { "MaskPress.50",  SF_MEAN_MASK_PRESS,  2, 1, 2 },
    { "MaskPress.95",  SF_MEAN_MASK_PRESS,  3, 1, 2 },
    { "MaskPress.Max", SF_MEAN_MASK_PRESS,  4, 1, 2 },
    { "TgtIPAP.50",    SF_INSP_PRESS,       2, 1, 2 },
    { "TgtIPAP.95",    SF_INSP_PRESS,       3, 1, 2 },
    { "TgtIPAP.Max",   SF_INSP_PRESS,       4, 1, 2 },
    { "TgtEPAP.50",    SF_EXP_PRESS,        2, 1, 2 },
    { "TgtEPAP.95",    SF_EXP_PRESS,        3, 1, 2 },
    { "TgtEPAP.Max",   SF_EXP_PRESS,        4, 1, 2 },
    { "Leak.50",       SF_LEAK,             2, 1, 2 },
    { "Leak.95",       SF_LEAK,             4, 1, 2 },
    { "Leak.70",       SF_LEAK,             3, 1, 2 },
    { "Leak.Max",      SF_LEAK,             5, 1, 2 },
    { "MinVent.50",    SF_MIN_VENT,         2, 2, 25 },
    { "MinVent.95",    SF_MIN_VENT,         3, 2, 25 },
    { "MinVent.Max",   SF_MIN_VENT,         4, 2, 25 },
    { "RespRate.50",   SF_RESP_RATE,        2, 1, 20 },
    { "RespRate.95",   SF_RESP_RATE,        3, 1, 20 },
    { "RespRate.Max",  SF_RESP_RATE,        4, 1, 20 },
    { "TidVol.50",     SF_TIDAL_VOL,        2, 1, 2 },
    { "TidVol.95",     SF_TIDAL_VOL,        3, 1, 2 },
    { "TidVol.Max",    SF_TIDAL_VOL,        4, 1, 2 },
    { "TgtVent.50",    SF_TGT_VENT,         2, 2, 25 },
    { "TgtVent.95",    SF_TGT_VENT,         3, 2, 25 },
    { "TgtVent.Max",   SF_TGT_VENT,         4, 2, 25 },
    { "IERatio.50",    SF_IE_RATIO,         2, 1, 100 },
    { "IERatio.95",    SF_IE_RATIO,         3, 1, 100 },
    { "IERatio.Max",   SF_IE_RATIO,         4, 1, 100 },
    { "Ti.50",         SF_INSP_DUR,         2, 1, 20 },
    { "Ti.95",         SF_INSP_DUR,         3, 1, 20 },
    { "Ti.Max",        SF_INSP_DUR,         4, 1, 20 },
    { "AHI",           SF_AHI,              0, 1, 10 },
    { "HI",            SF_HI,               0, 1, 10 },
    { "AI",            SF_AI,               0, 1, 10 },
    { "OAI",           SF_OAI,              0, 1, 10 },
    { "CAI",           SF_CAI,              0, 1, 10 },
    { "UAI",           SF_UAI,              0, 1, 10 },
    { "RIN",           SF_RIN,              0, 1, 10 },
    { "CSR",           SF_CSR,              0, 1, 1 },
    { "HeatedTube",    SF_TUBE_CONNECTED,   0, 1, 1 },
    { "Humidifier",    SF_HUM_CONNECTED,    0, 1, 1 },
};

static int16_t str_dig_at(const uint8_t *rec, const imp_sig_t *sg, int sub)
{
    int16_t v = -1;
    if (sub < sg->spr)
        memcpy(&v, rec + sg->rec_off + sub * 2, 2);
    return v;
}

/* Decode one STR record into str_day_t (label-driven — works for AS10
 * variants whose field catalogue differs from AS11's). */
static void decode_str_record(const imp_edf_t *e, const uint8_t *rec,
                              str_day_t *d)
{
    memset(d, 0, sizeof(*d));
    d->day_number = -1;
    d->mode_dig = -1;
    for (int k = 0; k < 20; k++) d->mask_on[k] = d->mask_off[k] = -1;

    int i_date  = imp_sig_find(e, "Date");
    int i_on    = imp_sig_find(e, "MaskOn");
    int i_off   = imp_sig_find(e, "MaskOff");
    int i_dur   = imp_sig_find(e, "Duration");
    int i_mode  = imp_sig_find(e, "Mode");

    if (i_date >= 0) d->day_number = str_dig_at(rec, &e->sigs[i_date], 0);
    if (i_dur  >= 0) d->duration_min = str_dig_at(rec, &e->sigs[i_dur], 0);
    if (i_mode >= 0) d->mode_dig = str_dig_at(rec, &e->sigs[i_mode], 0);
    if (i_on >= 0 && i_off >= 0) {
        for (int k = 0; k < 20 && d->n_pairs < 20; k++) {
            int on  = str_dig_at(rec, &e->sigs[i_on], k);
            int off = str_dig_at(rec, &e->sigs[i_off], k);
            if (on < 0 && off < 0) continue;
            if (on < 0)  on = off;
            if (off < 0) off = on;
            if (off < on) off = on;
            d->mask_on[d->n_pairs]  = on;
            d->mask_off[d->n_pairs] = off;
            d->n_pairs++;
        }
    }

    for (size_t m = 0; m < sizeof(STR_MAP) / sizeof(STR_MAP[0]); m++) {
        const str_map_t *mp = &STR_MAP[m];
        int i = imp_sig_find(e, mp->label);
        if (i < 0) continue;
        int16_t dig = str_dig_at(rec, &e->sigs[i], 0);
        if (dig == -1 || dig == INT16_MIN) continue;
        int64_t raw = (int64_t)dig * mp->den / mp->num;
        if (mp->sub == 0) {
            d->scalars[mp->field] = raw;
            d->has_scalar[mp->field] = true;
        } else {
            d->metrics[mp->field].v[mp->sub] = raw;
            d->metrics[mp->field].has[mp->sub] = true;
        }
    }
}

/* Encode str_day_t as a Summary protobuf day record into *b. */
static void encode_spool_day(pbuf_t *b, const str_day_t *d,
                             int64_t period_start_ms, int64_t period_end_ms)
{
    pbuf_field_varint(b, SF_PERIOD_START, period_start_ms);
    pbuf_field_varint(b, SF_PERIOD_END, period_end_ms);
    pbuf_field_varint(b, SF_DURATION_MIN, d->duration_min);

    /* Field 6 — SessionModeEntries: one LD field holding repeated wrapper
     * submessages {sub1: maskon_ts_ms, sub2: duration_min}.  ts stays in
     * the raw device clock domain (drift applied by consumers). */
    if (d->n_pairs > 0) {
        pbuf_t inner = {0};
        for (int k = 0; k < d->n_pairs; k++) {
            pbuf_t ent = {0};
            pbuf_field_varint(&ent, 1, period_start_ms + d->mask_on[k] * 60000);
            pbuf_field_varint(&ent, 2, d->mask_off[k] - d->mask_on[k]);
            pbuf_field_bytes(&inner, 1, ent.buf, ent.len);
            free(ent.buf);
        }
        pbuf_field_bytes(b, SF_SESSION_MODE, inner.buf, inner.len);
        free(inner.buf);
    }

    for (int f = 0; f < 64; f++) {
        if (d->has_scalar[f]) {
            if (f == SF_PERIOD_START || f == SF_PERIOD_END ||
                f == SF_DURATION_MIN) continue;
            pbuf_field_varint(b, f, d->scalars[f]);
        }
        bool any = false;
        for (int s = 1; s < 6; s++) if (d->metrics[f].has[s]) any = true;
        if (any) {
            pbuf_t m = {0};
            for (int s = 1; s < 6; s++)
                if (d->metrics[f].has[s])
                    pbuf_field_varint(&m, s, d->metrics[f].v[s]);
            pbuf_field_bytes(b, f, m.buf, m.len);
            free(m.buf);
        }
    }
    pbuf_field_varint(b, SF_SESSION_COUNT, d->n_pairs);
    pbuf_field_varint(b, SF_CLOCK_B, period_end_ms);
}

/* ── STR.edf import → summaries/<day>.spool (+ <day>.settings.json) ─── */

struct edf_import_ctx {
    cJSON  *ident;          /* resolved flat identification tree */
    cJSON  *settings;       /* resolved SettingProfiles-ish tree */
    char    src_family[8];  /* "AS10"/"AS11" for provenance */
    char    src_serial[40];
    bool    root_done;
    bool    root_retained;
    bool    cleaned;
    bool    sweep_done;
    struct { char day[9]; unsigned char kind; } skipped[IMP_MAX_SKIPPED_GROUPS];
    int     n_skipped;
    bool    skip_full;
    int     quiesce_s;      /* defer units modified within this window; 0 = off */
    char    future_unit[320];
    uint64_t future_signature;
    int64_t future_seen_us;
    bool    future_observed;
    imp_edf_t *scratch;     /* reusable header buffer */
};

/* Convert a source signal's physical unit to the canonical unit in our STR
 * header. Unknown units remain absent rather than being guessed. */
static bool as10_unit_factor(as10_setting_unit_t kind, const char *unit, double *factor)
{
    *factor = 1.0;
    switch (kind) {
    case AS10_UNIT_ENUM:
        return !unit[0] || !strcmp(unit, "1");
    case AS10_UNIT_PRESSURE:
        return !strcasecmp(unit, "cmH2O") || !strcasecmp(unit, "cmH20");
    case AS10_UNIT_SECONDS:
    case AS10_UNIT_MILLISECONDS:
        if (!strcasecmp(unit, "s") || !strcasecmp(unit, "sec") ||
            !strcasecmp(unit, "seconds")) {
            if (kind == AS10_UNIT_MILLISECONDS) *factor = 1000.0;
            return true;
        }
        if (!strcasecmp(unit, "ms") || !strcasecmp(unit, "msec")) {
            if (kind == AS10_UNIT_SECONDS) *factor = 0.001;
            return true;
        }
        return false;
    case AS10_UNIT_MINUTES:
        return !strcasecmp(unit, "min") || !strcasecmp(unit, "min.") ||
               !strcasecmp(unit, "minutes");
    case AS10_UNIT_CELSIUS:
        return !strcasecmp(unit, "C") || !strcasecmp(unit, "degC") ||
               !strcasecmp(unit, "deg C") || !strcasecmp(unit, "deg. C") ||
               !strcasecmp(unit, "Celsius") ||
               !strcasecmp(unit, "\xC2\xB0" "C") ||
               !strcasecmp(unit, "\xB0" "C");
    }
    return false;
}

static void note_bad_str_setting(char *first_bad, size_t cap,
                                 const char *label, const imp_sig_t *sig,
                                 int16_t dig)
{
    if (!first_bad || !cap || first_bad[0]) return;
    snprintf(first_bad, cap, "%s(unit='%s',dig=%d,d=%ld..%ld,spr=%d)",
             label ? label : "?", sig ? sig->unit : "?", (int)dig,
             sig ? (long)sig->dmin : 0L, sig ? (long)sig->dmax : 0L,
             sig ? sig->spr : 0);
}

/* Preserve physical values from the AS10 card's own EDF header and labels.
 * The exporter maps these into a family-specific header without interpreting
 * the raw device enum values. */
static cJSON *as10_str_settings(const imp_edf_t *e, const uint8_t *rec,
                                 int *unsupported, char *first_bad,
                                 size_t first_bad_cap)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *fields = root ? cJSON_AddObjectToObject(root, "_as10_edf_settings") : NULL;
    if (!fields) { cJSON_Delete(root); return NULL; }
    for (size_t i = 0; i < sizeof(g_as10_setting_fields) / sizeof(g_as10_setting_fields[0]); i++) {
        const as10_setting_field_t *field = &g_as10_setting_fields[i];
        const imp_sig_t *sig = NULL;
        for (int k = 0; k < e->n_sigs; k++) {
            if (strcmp(e->sigs[k].label, field->label) == 0) {
                sig = &e->sigs[k];
                break;
            }
        }
        if (!sig) continue;
        int16_t dig = str_dig_at(rec, sig, 0);
        double factor;
        if (dig == -1 || dig == INT16_MIN) continue;
        if (sig->spr != 1 || sig->dmax <= sig->dmin ||
            !isfinite(sig->pmin) || !isfinite(sig->pmax) || sig->pmax <= sig->pmin ||
            dig < sig->dmin || dig > sig->dmax ||
            !as10_unit_factor(field->unit, sig->unit, &factor)) {
            (*unsupported)++;
            note_bad_str_setting(first_bad, first_bad_cap, field->label, sig, dig);
            continue;
        }
        double physical = (sig->pmin + (dig - sig->dmin) *
                           (sig->pmax - sig->pmin) / (sig->dmax - sig->dmin)) * factor;
        if (!isfinite(physical)) {
            (*unsupported)++;
            note_bad_str_setting(first_bad, first_bad_cap, field->label, sig, dig);
            continue;
        }
        if (!cJSON_AddNumberToObject(fields, field->label, physical)) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    return root;
}

/* Preserve AS11 native settings in the destination signals' physical units.
 * This avoids assuming the source card uses our digital ranges. */
static cJSON *as11_str_settings(const imp_edf_t *e, const uint8_t *rec,
                                 int *unsupported, char *first_bad,
                                 size_t first_bad_cap)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *fields = root ? cJSON_AddObjectToObject(root, "_as11_edf_settings") : NULL;
    if (!fields) { cJSON_Delete(root); return NULL; }
    for (int i = 5; i <= 75; i++) {
        const edf_signal_def_t *target = &g_str_signals[i];
        int si = imp_sig_find(e, target->label);
        if (si < 0) continue;
        const imp_sig_t *sig = &e->sigs[si];
        int16_t dig = str_dig_at(rec, sig, 0);
        if (dig == -1 || dig == INT16_MIN) continue;
        double factor = 1.0;
        bool unit_ok;
        if (!strcmp(target->unit, "cmH2O"))
            unit_ok = as10_unit_factor(AS10_UNIT_PRESSURE, sig->unit, &factor);
        else if (!strcmp(target->unit, "seconds"))
            unit_ok = as10_unit_factor(AS10_UNIT_SECONDS, sig->unit, &factor);
        else if (!strcmp(target->unit, "msec"))
            unit_ok = as10_unit_factor(AS10_UNIT_MILLISECONDS, sig->unit, &factor);
        else if (!strcmp(target->unit, "min."))
            unit_ok = as10_unit_factor(AS10_UNIT_MINUTES, sig->unit, &factor);
        else if (!strcmp(target->unit, "Celsius"))
            unit_ok = as10_unit_factor(AS10_UNIT_CELSIUS, sig->unit, &factor);
        else if (!target->unit[0])
            unit_ok = as10_unit_factor(AS10_UNIT_ENUM, sig->unit, &factor);
        else
            unit_ok = !strcasecmp(target->unit, sig->unit);
        if (sig->spr != 1 || sig->dmax <= sig->dmin ||
            !isfinite(sig->pmin) || !isfinite(sig->pmax) || sig->pmax <= sig->pmin ||
            dig < sig->dmin || dig > sig->dmax || !unit_ok) {
            (*unsupported)++;
            note_bad_str_setting(first_bad, first_bad_cap, target->label, sig, dig);
            continue;
        }
        double value = (sig->pmin + (dig - sig->dmin) *
                        (sig->pmax - sig->pmin) / (sig->dmax - sig->dmin)) * factor;
        if (!isfinite(value)) {
            (*unsupported)++;
            note_bad_str_setting(first_bad, first_bad_cap, target->label, sig, dig);
            continue;
        }
        if (!cJSON_AddNumberToObject(fields, target->label, value)) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    return root;
}

static bool as10_known_extra_setting_label(const char *label)
{
    static const char *const k_extra[] = {
        "S.LeakAlert", "S.ExternalHum",
        "S.BL.BackupRate", "S.BL.RespRate", "S.Ti", "S.RampDownEnable",
        "S.BL.IBR", "S.BL.TgtRR",
        "S.i.StartPress", "S.i.EPAP", "S.i.EPAPAuto", "S.i.MaxPS", "S.i.MinPS",
        "S.i.MinEPAP", "S.i.MaxEPAP", "S.i.Height", "S.i.AlvMinVent", "S.i.RespRate",
    };
    for (size_t i = 0; i < sizeof(k_extra) / sizeof(k_extra[0]); i++) {
        if (!strcmp(label, k_extra[i])) return true;
    }
    return false;
}

static void warn_unsupported_setting_labels(const imp_edf_t *e, bool as10)
{
    int count = 0;
    char examples[112] = "";
    for (int i = 0; i < e->n_sigs; i++) {
        const char *label = e->sigs[i].label;
        if (strncmp(label, "S.", 2)) continue;
        bool known = false;
        if (as10) {
            for (size_t j = 0; j < sizeof(g_as10_setting_fields) / sizeof(g_as10_setting_fields[0]); j++)
                if (!strcmp(label, g_as10_setting_fields[j].label)) { known = true; break; }
            if (!known) known = as10_known_extra_setting_label(label);
        } else {
            for (int j = 5; j <= 75; j++)
                if (!strcmp(label, g_str_signals[j].label)) { known = true; break; }
        }
        if (known) continue;
        if (count < 3) {
            size_t used = strlen(examples);
            snprintf(examples + used, sizeof(examples) - used, "%s%s", count ? ", " : "", label);
        }
        count++;
    }
    if (count)
        ESP_LOGW(TAG, "import: %d unsupported STR settings label(s), e.g. %s; original retained",
                 count, examples);
}

static esp_err_t mark_native_dirty(void);

/* Write summaries/<day>.spool (atomic) for one decoded STR day. */
static esp_err_t write_spool_for_day(const str_day_t *d, bool overwrite,
                                     bool as10, bool *wrote)
{
    if (wrote) *wrote = false;
    /* Date is days since epoch → noon-day label = that civil date */
    if (d->day_number <= 0) return ESP_ERR_INVALID_ARG;
    int y, mo, dd;
    imp_civil_from_days(d->day_number, &y, &mo, &dd);
    char label[9];
    snprintf(label, sizeof(label), "%04d%02d%02d", y, mo, dd);

    char spool_path[330];
    snprintf(spool_path, sizeof(spool_path), "%s/%s.spool",
             SD_SUMMARIES_DIR, label);
    char backup[700];
    if (imp_recover_replace(spool_path, backup, sizeof(backup)) != 0)
        return ESP_FAIL;
    bool native_overlay = false;
    bool str_refresh = false;
    if (!overwrite) {
        struct stat st;
        if (stat(spool_path, &st) == 0) {
            if (!import_spool_is_synthetic(spool_path)) {
                /* A non-synthetic spool is either live (post_therapy —
                 * live always wins) or an earlier native STR import,
                 * which a refreshed STR record may legitimately update
                 * in place: the AS11 rewrites the day's record as
                 * sessions complete.  STR-sourced spools carry a marker;
                 * for AS10 sources no live pull exists at all, so a
                 * non-synthetic spool can only be ours. */
                if (!import_spool_is_native_str(spool_path) && !as10)
                    return ESP_OK;
                str_refresh = true;
            } else {
                snprintf(spool_path, sizeof(spool_path), "%s/%s.native.spool",
                         SD_SUMMARIES_DIR, label);
                native_overlay = true;
            }
        } else if (errno != ENOENT) return ESP_FAIL;
    }

    /* PeriodStart = local noon of the label, in the device domain */
    int64_t noon_ms = as11_time_local_noon_epoch(label) * 1000;
    if (noon_ms <= 0) noon_ms = d->day_number * 86400000LL + 43200000LL;
    pbuf_t b = {0};
    encode_spool_day(&b, d, noon_ms, noon_ms + 86400000LL);
    pbuf_put(&b, (const uint8_t *)IMPORT_SPOOL_NATSTR_MARKER,
             IMPORT_SPOOL_NATSTR_MARKER_LEN);
    esp_err_t ret = b.ovf ? ESP_ERR_NO_MEM : ESP_OK;
    if (ret == ESP_OK && (native_overlay || str_refresh)) {
        FILE *old = fopen(spool_path, "rb");
        if (old) {
            bool same = true;
            unsigned char chunk[512];
            size_t pos = 0;
            while (pos < b.len) {
                size_t n = b.len - pos < sizeof(chunk) ? b.len - pos : sizeof(chunk);
                if (fread(chunk, 1, n, old) != n || memcmp(chunk, b.buf + pos, n)) {
                    same = false;
                    break;
                }
                pos += n;
            }
            if (same && fgetc(old) == EOF && !ferror(old)) {
                fclose(old);
                free(b.buf);
                return ESP_OK;
            }
            fclose(old);
        } else if (errno != ENOENT) ret = ESP_FAIL;
        if (ret == ESP_OK && mark_native_dirty() != ESP_OK) ret = ESP_FAIL;
    }
    if (ret == ESP_OK) {
        mkdir(SD_SESSIONS_DIR, 0775);
        mkdir(SD_SUMMARIES_DIR, 0775);
        char tmp[340];
        snprintf(tmp, sizeof(tmp), "%s.part", spool_path);
        FILE *f = fopen(tmp, "wb");
        if (!f) ret = ESP_FAIL;
        else {
            if (fwrite(b.buf, 1, b.len, f) != b.len) ret = (fclose(f), ESP_FAIL);
            else ret = imp_flush_close(f, tmp);
            if (ret == ESP_OK && imp_rename_replace(tmp, spool_path) != 0)
                ret = ESP_FAIL;
            if (ret != ESP_OK) unlink(tmp);
        }
    }
    free(b.buf);
    if (ret == ESP_OK && wrote) *wrote = true;
    return ret;
}

typedef enum {
    STR_IMPORT_OK,
    STR_IMPORT_PARTIAL,   /* some days ambiguous; valid days imported, source kept */
    STR_IMPORT_RETAIN,
    STR_IMPORT_RETRY,
} str_import_result_t;

/* Keep the original accessible even after the staging file is consumed. */
static esp_err_t retain_native_str(const char *path)
{
    mkdir(SD_SESSIONS_DIR, 0775);
    if (!source_store_lock()) return ESP_FAIL;
    esp_err_t err = source_store_init(NULL);
    if (err != ESP_OK) goto done;
    source_store_put_result_t put;
    err = source_store_put_path("native_str_import", path, &put);
    if (err != ESP_OK) goto done;
    cJSON *observation = cJSON_CreateObject();
    if (!observation) { err = ESP_ERR_NO_MEM; goto done; }
    err = source_store_observe(put.id, "native-str", "native_str_import", observation);
    cJSON_Delete(observation);
done:
    source_store_unlock();
    return err;
}

static void mark_root_processed(const char *path, const char *id)
{
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (!source_store_lock()) return;
    source_store_put_result_t put;
    cJSON *observation = NULL;
    esp_err_t err = source_store_init(NULL);
    if (err == ESP_OK) err = source_store_put_path("processed_root", path, &put);
    if (err == ESP_OK) {
        observation = cJSON_CreateObject();
        err = observation ? source_store_observe(put.id, id, "processed_root", observation)
                          : ESP_ERR_NO_MEM;
    }
    cJSON_Delete(observation);
    source_store_unlock();
    if (err != ESP_OK) ESP_LOGW(TAG, "import: cannot record processed root source (error %d)", (int)err);
}

/* Record that a staged root file passed through the importer — distinct
 * from mark_root_processed's "consumed" marker.  The file stays in place
 * for re-resolution, but the sync layer may supersede it with fresher
 * content instead of deferring on unproven staged input forever. */
static void mark_root_evaluated(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (!source_store_lock()) return;
    source_store_put_result_t put;
    esp_err_t err = source_store_init(NULL);
    if (err == ESP_OK) err = source_store_put_path("native_str_import", path, &put);
    cJSON *observation = err == ESP_OK ? cJSON_CreateObject() : NULL;
    if (err == ESP_OK)
        err = observation ? source_store_observe(put.id, "root-evaluated",
                                                 "native_str_import", observation)
                          : ESP_ERR_NO_MEM;
    cJSON_Delete(observation);
    source_store_unlock();
    if (err != ESP_OK) ESP_LOGW(TAG, "import: cannot record evaluated root source (error %d)", (int)err);
}

static bool quarantine_source(const char *path);

static esp_err_t save_native_identity(const edf_import_ctx_t *ctx)
{
    const char *path = SD_SUMMARIES_DIR "/native.ident.json";
    const cJSON *serial = cJSON_GetObjectItemCaseSensitive(ctx->ident, "SerialNumber");
    int family = settings_provenance_family(ctx->ident);
    if (!cJSON_IsString(serial) || !serial->valuestring || !serial->valuestring[0] ||
        strcmp(serial->valuestring, ctx->src_serial) ||
        family == SETTINGS_FAMILY_UNKNOWN ||
        strcmp(settings_provenance_family_name(family), ctx->src_family))
        return ESP_ERR_INVALID_STATE;

    char backup[700];
    if (imp_recover_replace(path, backup, sizeof(backup)) != 0) return ESP_FAIL;
    struct stat st;
    cJSON *old = read_json_file(path);
    if (!old && (stat(path, &st) == 0 || errno != ENOENT)) return ESP_FAIL;
    if (old) {
        const cJSON *old_serial = cJSON_GetObjectItemCaseSensitive(old, "SerialNumber");
        const cJSON *source = cJSON_GetObjectItemCaseSensitive(old, "_somnotrace_native_source");
        bool same = cJSON_IsString(source) && source->valuestring &&
                    !strcmp(source->valuestring, "native_str") &&
                    cJSON_IsString(old_serial) && old_serial->valuestring &&
                    !strcmp(old_serial->valuestring, serial->valuestring) &&
                    settings_provenance_family(old) == family;
        cJSON_Delete(old);
        if (!same) return ESP_ERR_INVALID_STATE;
        return ESP_OK;
    }
    cJSON *root = cJSON_Duplicate(ctx->ident, true);
    if (!root || !cJSON_AddStringToObject(root, "_somnotrace_native_source", "native_str")) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    mkdir(SD_SESSIONS_DIR, 0775);
    mkdir(SD_SUMMARIES_DIR, 0775);
    esp_err_t err = write_json_atomic(path, root);
    cJSON_Delete(root);
    return err;
}

/* Retain complete native mask intervals as evidence for associating widely
 * separated DATALOG anchors. These remain in the source clock domain. */
static esp_err_t save_native_mask_intervals(const imp_edf_t *e, const uint8_t *rec,
                                            const edf_import_ctx_t *ctx,
                                            const char *day)
{
    char path[340];
    snprintf(path, sizeof(path), "%s/%s.native.mask-intervals.json",
             SD_SUMMARIES_DIR, day);
    char backup[700];
    if (imp_recover_replace(path, backup, sizeof(backup)) != 0) return ESP_FAIL;
    struct stat st;
    int present = stat(path, &st);
    if (present != 0 && errno != ENOENT) return ESP_FAIL;
    cJSON *old = present == 0 ? read_native_day_json(path) : NULL;
    bool corrupt = present == 0 && !old && S_ISREG(st.st_mode) &&
                   json_file_provably_corrupt(path);
    if (present == 0 && !old && !corrupt) return ESP_FAIL;
    if (old) {
        const cJSON *serial = cJSON_GetObjectItemCaseSensitive(old, "serial");
        const cJSON *family = cJSON_GetObjectItemCaseSensitive(old, "family");
        if (!cJSON_IsString(serial) || !serial->valuestring ||
            !cJSON_IsString(family) || !family->valuestring ||
            strcmp(serial->valuestring, ctx->src_serial) ||
            strcmp(family->valuestring, ctx->src_family)) {
            cJSON_Delete(old);
            return ESP_ERR_INVALID_STATE;
        }
    }
    cJSON *out = cJSON_CreateObject();
    if (!out || !cJSON_AddStringToObject(out, "day", day) ||
        !cJSON_AddStringToObject(out, "serial", ctx->src_serial) ||
        !cJSON_AddStringToObject(out, "family", ctx->src_family)) {
        cJSON_Delete(old);
        cJSON_Delete(out);
        return ESP_ERR_NO_MEM;
    }
    cJSON *pairs = cJSON_AddArrayToObject(out, "pairs");
    if (!pairs) { cJSON_Delete(old); cJSON_Delete(out); return ESP_ERR_NO_MEM; }
    int on_sig = imp_sig_find(e, "MaskOn"), off_sig = imp_sig_find(e, "MaskOff");
    bool complete = on_sig >= 0 && off_sig >= 0 &&
                    e->sigs[on_sig].spr == e->sigs[off_sig].spr &&
                    e->sigs[on_sig].spr <= 20;
    int last_off = -1, count = 0;
    if (complete) {
        for (int k = 0; k < e->sigs[on_sig].spr; k++) {
            int on = str_dig_at(rec, &e->sigs[on_sig], k);
            int off = str_dig_at(rec, &e->sigs[off_sig], k);
            bool on_missing = on == -1 || on == INT16_MIN;
            bool off_missing = off == -1 || off == INT16_MIN;
            if (on_missing && off_missing) continue;
            if (on_missing || off_missing || on < 0 || off < on ||
                off > 1440 || on < last_off) {
                complete = false;
                break;
            }
            if (on == off) continue;
            int values[] = {on, off};
            cJSON *pair = cJSON_CreateIntArray(values, 2);
            if (!pair || !cJSON_AddItemToArray(pairs, pair)) {
                cJSON_Delete(pair);
                cJSON_Delete(old);
                cJSON_Delete(out);
                return ESP_ERR_NO_MEM;
            }
            last_off = off;
            count++;
        }
    }
    complete = complete && count > 0;
    if (!complete && !old && !corrupt) {
        cJSON_Delete(out);
        return ESP_OK;
    }
    if (!cJSON_AddBoolToObject(out, "complete", complete)) {
        cJSON_Delete(old);
        cJSON_Delete(out);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = ESP_OK;
    if (!old || !cJSON_Compare(old, out, true)) {
        ret = !corrupt || quarantine_source(path)
              ? write_json_atomic(path, out) : ESP_FAIL;
        if (ret == ESP_OK) {
            cJSON *saved = read_native_day_json(path);
            if (!saved || !cJSON_Compare(saved, out, true)) ret = ESP_FAIL;
            cJSON_Delete(saved);
        }
    }
    cJSON_Delete(old);
    cJSON_Delete(out);
    return ret;
}

/* Set before changing any day, so a reset cannot lose the rebuild request. */
static esp_err_t mark_native_dirty(void)
{
    struct stat st;
    if (stat(IMP_NATIVE_DIRTY, &st) == 0) return ESP_OK;
    if (errno != ENOENT) return ESP_FAIL;
    cJSON *marker = cJSON_CreateObject();
    if (!marker) return ESP_ERR_NO_MEM;
    esp_err_t err = write_json_atomic(IMP_NATIVE_DIRTY, marker);
    cJSON_Delete(marker);
    return err;
}

/* Treat each explicitly imported AS11 STR record as the source for that day.
 * Absent fields remain unknown rather than inheriting CurrentSettings. */
static str_import_result_t import_str_edf(const char *path, edf_import_ctx_t *ctx,
                                          edf_import_unit_t *u)
{
    imp_edf_t *e = imp_psram_malloc(sizeof(imp_edf_t));
    if (!e) return STR_IMPORT_RETRY;
    esp_err_t opened = imp_edf_open(e, path);
    if (opened != ESP_OK) {
        free(e);
        return opened == ESP_ERR_NO_MEM || opened == ESP_ERR_NOT_FOUND || opened == ESP_FAIL
               ? STR_IMPORT_RETRY : STR_IMPORT_RETAIN;
    }
    int date_sig = imp_sig_find(e, "Date");
    if (e->incomplete || e->n_records > IMP_MAX_STR_REC ||
        date_sig < 0 || e->sigs[date_sig].spr != 1 || e->header_day <= 0 ||
        fabs(e->rdur_s - 86400.0) > 0.001 ||
        (imp_sig_find(e, "Duration") < 0 && imp_sig_find(e, "Mode") < 0 &&
         imp_sig_find(e, "MaskOn") < 0) ||
        (e->n_declared < 0 && e->n_records == 0)) {
        free(e);
        return STR_IMPORT_RETAIN;
    }

    /* Platform family: Identification.* wins when resolved; else the
     * STR's own recording_id carries SRN=/MID=/VID= (MID < 40 → AS10,
     * which also selects 0-indexed enum decoding for S.* channels). */
    cJSON *rid = ident_from_rec_id(e->rec_id);
    if (rid) {
        const cJSON *mid = cJSON_GetObjectItem(rid, "PlatformIdentifier");
        const cJSON *sn = cJSON_GetObjectItem(rid, "SerialNumber");
        const char *family = cJSON_IsNumber(mid)
                             ? (mid->valueint >= 40 ? "AS11" : "AS10") : "";
        if ((ctx->src_family[0] && family[0] && strcmp(ctx->src_family, family) != 0) ||
            (ctx->src_serial[0] && cJSON_IsString(sn) && sn->valuestring &&
             sn->valuestring[0] && strcmp(ctx->src_serial, sn->valuestring) != 0)) {
            ESP_LOGE(TAG, "import: STR and identification refer to different machines");
            cJSON_Delete(rid);
            free(e);
            return STR_IMPORT_RETAIN;
        }
        if (!ctx->src_family[0] && family[0])
            snprintf(ctx->src_family, sizeof(ctx->src_family), "%s", family);
        if (!ctx->src_serial[0] && cJSON_IsString(sn) && sn->valuestring)
            snprintf(ctx->src_serial, sizeof(ctx->src_serial), "%s", sn->valuestring);
        if (!ctx->ident) ctx->ident = rid;
        else cJSON_Delete(rid);
    }
    bool as10 = !strcmp(ctx->src_family, "AS10");
    warn_unsupported_setting_labels(e, as10);
    FILE *f = fopen(path, "rb");
    if (!f) { free(e); return STR_IMPORT_RETRY; }
    uint8_t *rec = imp_psram_malloc((size_t)e->rec_stride);
    str_day_t *d = imp_psram_calloc(1, sizeof(*d));
    if (!rec || !d) { free(rec); free(d); fclose(f); free(e); return STR_IMPORT_RETRY; }

    int written = 0, settings_written = 0, conflicting_days = 0, unsupported = 0;
    char first_conflict_day[9] = "";
    char first_bad[128] = "";
    bool retry = false, retain = false, ambiguous_any = false, identity_saved = false;
    for (int64_t r = 0; r < e->n_records; r++) {
        if (!imp_edf_read_rec(e, f, r, rec)) { retry = true; break; }
        if (!imp_edf_rec_crc_ok(e, rec)) { retain = true; continue; }
        decode_str_record(e, rec, d);
        if (d->day_number <= 0) { retain = true; continue; }
        if (d->day_number != e->header_day + r) {
            ESP_LOGW(TAG, "import: STR record %lld disagrees with its header date",
                     (long long)r);
            retain = true;
            continue;
        }
        if (!identity_saved) {
            esp_err_t identity = save_native_identity(ctx);
            if (identity != ESP_OK) {
                ESP_LOGW(TAG, "import: STR identity unknown or conflicting (error %d)", (int)identity);
                if (identity == ESP_ERR_INVALID_STATE) retain = true;
                else retry = true;
                break;
            }
            identity_saved = true;
        }
        int y, mo, dd;
        imp_civil_from_days(d->day_number, &y, &mo, &dd);
        char day[9], spath[340];
        snprintf(day, sizeof(day), "%04d%02d%02d", y, mo, dd);
        bool ambiguous = false;

        if (ctx->src_serial[0] &&
            (!strcmp(ctx->src_family, "AS11") || as10)) {
            cJSON *native = as10 ? as10_str_settings(e, rec, &unsupported, first_bad, sizeof(first_bad))
                                 : as11_str_settings(e, rec, &unsupported, first_bad, sizeof(first_bad));
            snprintf(spath, sizeof(spath), "%s/%s.native.settings.json",
                     SD_SUMMARIES_DIR, day);
            char backup[700];
            if (imp_recover_replace(spath, backup, sizeof(backup)) != 0) {
                cJSON_Delete(native);
                retry = true;
                break;
            }
            cJSON *old = read_native_day_json(spath);
            struct stat existing;
            int stat_result = stat(spath, &existing);
            bool unreadable = (stat_result == 0 && !old) ||
                              (stat_result != 0 && errno != ENOENT);
            bool corrupt = unreadable && stat_result == 0 &&
                           S_ISREG(existing.st_mode) &&
                           json_file_provably_corrupt(spath);
            if (unreadable && !corrupt) {
                ESP_LOGE(TAG, "import: cannot safely read existing daily settings");
                retry = true;
            } else if (!native) {
                retry = true;
            } else {
                const char *old_serial = settings_provenance_serial(old);
                if (old && (!settings_provenance_is(old, SETTINGS_SOURCE_NATIVE_DAY, day, NULL) ||
                            !old_serial || strcmp(old_serial, ctx->src_serial) != 0 ||
                            !settings_provenance_is_family(old, as10 ? SETTINGS_FAMILY_AS10 : SETTINGS_FAMILY_AS11))) {
                    ESP_LOGE(TAG, "import: daily settings for %s belong to another or unknown machine",
                             day);
                    if (!first_conflict_day[0])
                        snprintf(first_conflict_day, sizeof(first_conflict_day), "%s", day);
                    ambiguous_any = ambiguous = true;
                } else if (!settings_provenance_set(native, SETTINGS_SOURCE_NATIVE_DAY, day, NULL) ||
                           !settings_provenance_set_serial(native, ctx->src_serial) ||
                           !settings_provenance_set_family(native, as10 ? SETTINGS_FAMILY_AS10 : SETTINGS_FAMILY_AS11)) {
                    retry = true;
                } else if (!old || !cJSON_Compare(old, native, true)) {
                    mkdir(SD_SESSIONS_DIR, 0775);
                    mkdir(SD_SUMMARIES_DIR, 0775);
                    if (mark_native_dirty() == ESP_OK &&
                        (!corrupt || quarantine_source(spath)) &&
                        write_json_atomic(spath, native) == ESP_OK) {
                        cJSON *written = read_native_day_json(spath);
                        if (written && cJSON_Compare(written, native, true))
                            settings_written++;
                        else
                            retry = true;
                        cJSON_Delete(written);
                    } else retry = true;
                    if (corrupt && !retry)
                        ESP_LOGW(TAG, "import: recovered corrupt native settings for %s; original quarantined", day);
                }
            }
            cJSON_Delete(old);
            cJSON_Delete(native);
        }
        if (!retry && settings_provenance_day_conflicts(
                day, ctx->src_serial, as10 ? SETTINGS_FAMILY_AS10 : SETTINGS_FAMILY_AS11)) {
            conflicting_days++;
            if (!first_conflict_day[0])
                snprintf(first_conflict_day, sizeof(first_conflict_day), "%s", day);
            ambiguous_any = ambiguous = true;
        }
        if (!retry && !ambiguous) {
            esp_err_t masks = save_native_mask_intervals(e, rec, ctx, day);
            if (masks == ESP_ERR_INVALID_STATE) {
                conflicting_days++;
                if (!first_conflict_day[0])
                    snprintf(first_conflict_day, sizeof(first_conflict_day), "%s", day);
                ambiguous_any = ambiguous = true;
            } else if (masks != ESP_OK) {
                retry = true;
            }
        }
        if (!retry && !ambiguous) {
            bool spool_new = false;
            char spool_path[330];
            struct stat spool_st;
            snprintf(spool_path, sizeof(spool_path), "%s/%s.spool", SD_SUMMARIES_DIR, day);
            int spool_status = stat(spool_path, &spool_st);
            if ((spool_status != 0 && (errno != ENOENT || mark_native_dirty() != ESP_OK)) ||
                write_spool_for_day(d, false, as10, &spool_new) != ESP_OK) retry = true;
            else if (spool_new) written++;
        }
        if (retry) break;
    }
    free(d);
    free(rec);
    fclose(f);
    free(e);
    u->spools_written += written;
    u->settings_written += settings_written;
    /* The STR is re-evaluated hourly while retained — only warn when the
     * conflicting-day count actually changes. */
    static int s_last_conflicting_days = -1;
    if (conflicting_days != s_last_conflicting_days) {
        s_last_conflicting_days = conflicting_days;
        if (conflicting_days)
            ESP_LOGW(TAG, "import: %d day(s) have conflicting or unreadable session identity (first: %s)",
                     conflicting_days, first_conflict_day[0] ? first_conflict_day : "?");
    }
    if (unsupported)
        ESP_LOGW(TAG, "import: %d native settings samples have unsupported units or ranges "
                 "(e.g. %s); the original STR is retained",
                 unsupported, first_bad[0] ? first_bad : "?");
    /* A single ambiguous day must not discard the whole source or the
     * root identity needed by independent days (WP3). */
    return retry ? STR_IMPORT_RETRY : retain ? STR_IMPORT_RETAIN :
           ambiguous_any ? STR_IMPORT_PARTIAL : STR_IMPORT_OK;
}

/* Refresh device_metadata.json when the root pass resolved ident or
 * settings — mirrors save_device_metadata_snapshot's {"serial","ident",
 * "settings"} merge semantics (old settings carry over only for the same
 * machine serial). */
typedef enum {
    METADATA_SAVED,
    METADATA_RETAIN,
    METADATA_RETRY,
} metadata_result_t;

static metadata_result_t write_device_metadata(const edf_import_ctx_t *ctx)
{
    /* Settings without a source identity must not be paired with the cache. */
    if (!ctx->ident || !ctx->src_serial[0] ||
        settings_provenance_family(ctx->ident) == SETTINGS_FAMILY_UNKNOWN)
        return METADATA_RETAIN;
    char backup[700];
    if (imp_recover_replace(SD_DEVICE_METADATA_PATH, backup, sizeof(backup)) != 0)
        return METADATA_RETRY;
    cJSON *existing = read_json_file(SD_DEVICE_METADATA_PATH);
    struct stat st;
    int status = stat(SD_DEVICE_METADATA_PATH, &st);
    if ((!existing && status == 0) || (status != 0 && errno != ENOENT) ||
        (existing && !cJSON_IsObject(existing))) {
        cJSON_Delete(existing);
        return METADATA_RETRY;
    }
    const cJSON *old_ident = existing ? cJSON_GetObjectItem(existing, "ident") : NULL;
    const cJSON *old_settings = existing ? cJSON_GetObjectItem(existing, "settings") : NULL;
    if (!cJSON_IsObject(old_ident)) old_ident = NULL;
    if (!cJSON_IsObject(old_settings)) old_settings = NULL;

    const cJSON *use_ident = ctx->ident;
    const cJSON *sn = cJSON_GetObjectItem(use_ident, "SerialNumber");
    const char *serial = (sn && cJSON_IsString(sn) && sn->valuestring)
                         ? sn->valuestring : "";
    if (!serial[0] || strcmp(serial, ctx->src_serial) != 0) {
        cJSON_Delete(existing);
        return METADATA_RETAIN;
    }
    const char *old_serial = "";
    if (old_ident) {
        const cJSON *os = cJSON_GetObjectItem(old_ident, "SerialNumber");
        if (os && cJSON_IsString(os) && os->valuestring)
            old_serial = os->valuestring;
    }
    int old_family = settings_provenance_family(old_ident);
    int new_family = settings_provenance_family(ctx->ident);
    if (existing && (!old_ident || !old_serial[0] ||
        strcmp(serial, old_serial) != 0 || old_family == SETTINGS_FAMILY_UNKNOWN ||
        old_family != new_family)) {
        ESP_LOGW(TAG, "import: preserving existing metadata for a different or unknown machine");
        cJSON_Delete(existing);
        return METADATA_RETAIN;
    }
    const cJSON *use_settings = ctx->settings;
    if (!use_settings && old_settings && !strcmp(serial, old_serial))
        use_settings = old_settings;

    cJSON *snap = cJSON_CreateObject();
    cJSON *ident_copy = cJSON_Duplicate(use_ident, true);
    cJSON *settings_copy = use_settings ? cJSON_Duplicate(use_settings, true) : NULL;
    bool ok = snap && ident_copy && (!use_settings || settings_copy) &&
              cJSON_AddStringToObject(snap, "serial", serial);
    if (ok && cJSON_AddItemToObject(snap, "ident", ident_copy)) {
        ident_copy = NULL;
    } else {
        ok = false;
    }
    if (ok && settings_copy) {
        if (cJSON_AddItemToObject(snap, "settings", settings_copy)) settings_copy = NULL;
        else ok = false;
    }
    cJSON_Delete(ident_copy);
    cJSON_Delete(settings_copy);
    mkdir(SD_SESSIONS_DIR, 0775);
    esp_err_t result = ok ? write_json_atomic(SD_DEVICE_METADATA_PATH, snap) : ESP_ERR_NO_MEM;
    cJSON_Delete(snap);
    cJSON_Delete(existing);
    return result == ESP_OK ? METADATA_SAVED : METADATA_RETRY;
}

/* ── SomnoBridge drift sidecar (<day>/_bridge_drift.json) ───────────── */

typedef struct {
    int64_t  drift_ms;          /* effective drift actually applied (0 when !usable) */
    int64_t  half_ms;           /* accuracy bound of the chosen record, -1 absent */
    int64_t  measured_at_ms;    /* reference_at_ms from the sidecar, 0 when absent */
    bool     valid, usable;
    /* Sidecar is a transport-failure placeholder: the bridge evidence is
     * owed but not yet arrived — importing now would bake drift=0 into
     * every session manifest. */
    bool     pending_transport;
    char     source[48];     /* clock_drift_source / import provenance */
    /* Source-device fixed zone: civil times inside the EDFs are the
     * device's own local civil — when the bridge confirms a fixed-offset
     * rule it wins over the ESP's own zone for device-domain parsing.
     * INT32_MIN = no confirmed rule (ESP-local interpretation kept). */
    int32_t  dev_tz_off_s;
    char     dev_tz_rule[40];
    cJSON   *raw;            /* full sidecar JSON, embedded in the manifest */
} imp_drift_t;

/* SomnoBridge serialises 64-bit values as decimal strings; accept strings
 * or plain numbers. */
static bool json_i64(const cJSON *o, const char *key, int64_t *out)
{
    const cJSON *v = o ? cJSON_GetObjectItem(o, key) : NULL;
    if (!v) return false;
    if (cJSON_IsNumber(v)) { *out = (int64_t)v->valuedouble; return true; }
    if (cJSON_IsString(v) && v->valuestring) {
        *out = (int64_t)strtoll(v->valuestring, NULL, 10);
        return true;
    }
    return false;
}

static bool json_bool(const cJSON *o, const char *key, bool dflt)
{
    const cJSON *v = o ? cJSON_GetObjectItem(o, key) : NULL;
    return (v && cJSON_IsBool(v)) ? cJSON_IsTrue(v) : dflt;
}

/* A CPAP clock can plausibly be wrong by at most ~a timezone plus drift;
 * |drift| beyond 24 h is an epoch-conversion bug, not a measurement. */
#define IMP_DRIFT_MAX_MS     (24LL * 3600 * 1000)
#define IMP_DRIFT_USABLE_HALF 5000

/* schema-5 selection record (source_of_truth / best_available_offset):
 * drift = clock_drift_ms or the midpoint of interval_ms;
 * half = accuracy_half_ms (legacy half_ms accepted). */
static bool drift_sel_parse(const cJSON *r, int64_t *drift, int64_t *half,
                            int64_t *measured_at, const char **quality,
                            const char **view)
{
    int64_t v;
    if (!json_i64(r, "clock_drift_ms", &v)) {
        const cJSON *iv = cJSON_GetObjectItem(r, "interval_ms");
        const cJSON *lo = iv ? cJSON_GetArrayItem(iv, 0) : NULL;
        const cJSON *hi = iv ? cJSON_GetArrayItem(iv, 1) : NULL;
        if (!cJSON_IsNumber(lo) || !cJSON_IsNumber(hi)) return false;
        v = ((int64_t)lo->valuedouble + (int64_t)hi->valuedouble) / 2;
    }
    int64_t h = -1;
    if (!json_i64(r, "accuracy_half_ms", &h)) json_i64(r, "half_ms", &h);
    int64_t at = 0;
    if (!json_i64(r, "reference_at_ms", &at))
        json_i64(r, "computed_at_ms", &at);
    const cJSON *q = cJSON_GetObjectItem(r, "quality");
    const cJSON *vw = cJSON_GetObjectItem(r, "selected_view");
    if (!(vw && cJSON_IsString(vw)))
        vw = cJSON_GetObjectItem(r, "origin");
    *drift = v;
    *half = h;
    *measured_at = at;
    *quality = (q && cJSON_IsString(q)) ? q->valuestring : NULL;
    *view = (vw && cJSON_IsString(vw)) ? vw->valuestring : NULL;
    return true;
}

static bool estimate_state_ok(const cJSON *est)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(est,
                                                           "estimate_state"));
    return s && (!strcmp(s, "provisional") || !strcmp(s, "validated"));
}

/* Inverse of imp_civil_from_days (public-domain algorithm). */
static int64_t imp_days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int)doe - 719468;
}

/* The ESP local-time UTC offset (s) at an epoch instant — computed without
 * the non-portable tm_gmtoff, so the host test build sees the same math. */
static int64_t imp_esp_off_at(int64_t epoch_ms)
{
    time_t t = (time_t)(epoch_ms / 1000);
    struct tm lt;
    if (!localtime_r(&t, &lt)) return 0;
    int64_t naive = imp_days_from_civil(lt.tm_year + 1900, lt.tm_mon + 1,
                                        lt.tm_mday) * 86400
                  + (int64_t)lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
    return naive - (int64_t)t;
}

/* Noon-day label using the ESP's local timezone at that instant.
 * Exact inverse of imp_civil_to_dev_ms() — immune to DST poisoning from
 * as11_time_offset_from_period_start() scanning spools from another season. */
static void imp_noon_day_local(int64_t dev_epoch_ms, char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    time_t t = (time_t)(dev_epoch_ms >= 0
                        ? dev_epoch_ms / 1000
                        : -((-dev_epoch_ms + 999) / 1000));
    struct tm lt;
    if (!localtime_r(&t, &lt)) {
        as11_time_noon_day(dev_epoch_ms, out, out_len);
        return;
    }
    int64_t days = imp_days_from_civil(lt.tm_year + 1900, lt.tm_mon + 1,
                                       lt.tm_mday);
    if (lt.tm_hour < 12) days--;
    int y, m, d;
    imp_civil_from_days(days, &y, &m, &d);
    snprintf(out, out_len, "%04d%02d%02d", y, m, d);
}

/* Parse a fixed-offset zone rule ("UTC0", "GMT0", "UTC-10", "AEST-10",
 * "UTC+5:30") into seconds EAST of UTC (local = utc + off).  POSIX sign is
 * west-positive: "UTC-10" means UTC+10, i.e. +36000.  Returns false for
 * non-fixed or unparseable rules (a DST tail means the rule isn't fixed). */
static bool imp_parse_tz_offset(const char *rule, int32_t *off_s)
{
    if (!rule || !off_s) return false;
    if (!strcmp(rule, "UTC0") || !strcmp(rule, "GMT0")) {
        *off_s = 0;
        return true;
    }
    const char *sign = NULL;
    for (const char *p = rule; *p; p++)
        if (*p == '+' || *p == '-') sign = p;
    if (!sign) return false;
    const char *q = sign + 1;
    int parts[3] = {0, 0, 0};
    int np = 0;
    while (np < 3 && *q >= '0' && *q <= '9') {
        char *end = NULL;
        long v = strtol(q, &end, 10);
        if (end == q) return false;
        parts[np++] = (int)v;
        q = (*end == ':') ? end + 1 : end;
        if (*end != ':') break;
    }
    if (*q != '\0' && *q != ',') return false;
    int64_t off = (int64_t)parts[0] * 3600 + parts[1] * 60 + parts[2];
    if (off > 14 * 3600) return false;
    *off_s = (int32_t)(*sign == '-' ? off : -off);
    return true;
}

/* Total shift applied at a device-domain instant: the measured drift plus
 * the zone delta between the source device's confirmed fixed rule and the
 * ESP's own zone — source civil times are device-local, and mktime()
 * reinterpreted them under the ESP zone, so the difference between the
 * two interpretations is the correction. */
static int64_t imp_shift_at(const imp_drift_t *d, int64_t t_dev_ms)
{
    int64_t s = d->drift_ms;
    if (d->dev_tz_off_s != INT32_MIN)
        s += (imp_esp_off_at(t_dev_ms) - (int64_t)d->dev_tz_off_s) * 1000;
    return s;
}

/* Selection order (schema-5 shapes; legacy field names accepted):
 *   1. source_of_truth            → fresh live qualified → valid+usable
 *   2. best_available_offset      → current or previous-session selection
 *   3. completed_session_fallback → eligible persisted record
 *   4. estimate                   → valid=false, usable iff half ≤ 5000
 *   5. none                       → drift 0, everything false
 * Every tier is bounded by |drift| ≤ 24 h — an epoch-conversion bug
 * produces values orders of magnitude beyond a real clock offset.
 * The whole sidecar is kept verbatim under "somnobridge_drift". */
static void parse_drift_sidecar(const char *path, imp_drift_t *d)
{
    memset(d, 0, sizeof(*d));
    d->dev_tz_off_s = INT32_MIN;
    d->half_ms = -1;
    snprintf(d->source, sizeof(d->source), "file_import");
    if (!path || !path[0]) return;

    d->raw = read_json_file(path);
    if (!d->raw) {
        ESP_LOGW(TAG, "import: %s unreadable — file_import drift", path);
        return;
    }

    /* A pending placeholder is not evidence: "metadata_unavailable" is a
     * settled bridge answer (drift 0 is honest); "transport_error" means
     * the sync side still owes this day its real record — the caller
     * defers the group instead of committing zero drift. */
    if (json_bool(d->raw, "pending", false)) {
        const char *reason = cJSON_GetStringValue(
            cJSON_GetObjectItem(d->raw, "reason"));
        if (reason && !strcmp(reason, "transport_error")) {
            d->pending_transport = true;
            snprintf(d->source, sizeof(d->source), "somnobridge_pending");
            return;
        }
    }

    const cJSON *est = cJSON_GetObjectItem(d->raw, "estimate");
    /* Device-zone rule applies independently of drift usability. */
    const char *rule = cJSON_GetStringValue(cJSON_GetObjectItem(est,
                                                              "timezone_rule"));
    if (rule && json_bool(est, "timezone_confirmed", false) &&
        imp_parse_tz_offset(rule, &d->dev_tz_off_s)) {
        snprintf(d->dev_tz_rule, sizeof(d->dev_tz_rule), "%s", rule);
    } else {
        d->dev_tz_off_s = INT32_MIN;
    }

    const cJSON *sot  = cJSON_GetObjectItem(d->raw, "source_of_truth");
    const cJSON *best = cJSON_GetObjectItem(d->raw, "best_available_offset");
    const cJSON *fb   = cJSON_GetObjectItem(d->raw,
                                          "completed_session_fallback");

    int64_t drift = 0, half = -1, at = 0, v = 0, h = -1;
    const char *src = NULL, *q = NULL, *view = NULL;
    bool valid = false, usable = false;

    if (cJSON_IsObject(sot) &&
        drift_sel_parse(sot, &v, &h, &at, &q, &view) &&
        (!q || strcmp(q, "none"))) {
        if (llabs(v) <= IMP_DRIFT_MAX_MS) {
            drift = v; half = h;
            valid = true; usable = (h < 0 || h <= IMP_DRIFT_USABLE_HALF);
            src = (q && q[0]) ? q : "sot";
        } else {
            ESP_LOGW(TAG, "import: %s sot drift %lld ms implausible",
                     path, (long long)v);
        }
    }
    if (!src && cJSON_IsObject(best) && json_bool(best, "valid", true) &&
        drift_sel_parse(best, &v, &h, &at, &q, &view) &&
        (!q || strcmp(q, "none"))) {
        if (llabs(v) <= IMP_DRIFT_MAX_MS) {
            int64_t est_ref = 0, meas_h = -1, age_ms = -1;
            if (view && !strcmp(view, "previous_session_fallback") &&
                cJSON_IsObject(est) && at > 0 &&
                json_i64(est, "reference_at_ms", &est_ref) && est_ref == at &&
                json_i64(best, "measurement_half_ms", &meas_h) && meas_h >= 0 &&
                json_i64(best, "measurement_reference_age_ms", &age_ms) &&
                age_ms >= 0 && age_ms <= 900000) {
                int64_t adj_h = meas_h + (age_ms * 100 + 999999) / 1000000;
                if (adj_h < h || h < 0) h = adj_h;
            }
            drift = v; half = h;
            valid = true; usable = (h < 0 || h <= IMP_DRIFT_USABLE_HALF);
            src = (view && !strcmp(view, "previous_session_fallback"))
                ? "fallback"
                : (view && !strcmp(view, "current_session_estimate"))
                ? "current" : (q && q[0]) ? q : "best";
        } else {
            ESP_LOGW(TAG, "import: %s best drift %lld ms implausible",
                     path, (long long)v);
        }
    }
    if (!src && cJSON_IsObject(fb) &&
        json_bool(fb, "fallback_eligible", false)) {
        const cJSON *rec = cJSON_GetObjectItem(fb, "record");
        if (cJSON_IsObject(rec) && json_i64(rec, "clock_drift_ms", &v)) {
            if (llabs(v) <= IMP_DRIFT_MAX_MS) {
                if (!json_i64(fb, "adjusted_half_ms", &h))
                    json_i64(rec, "accuracy_half_ms", &h);
                if (!json_i64(rec, "reference_at_ms", &at))
                    json_i64(rec, "computed_at_ms", &at);
                drift = v; half = h;
                valid = true;
                usable = (h < 0 || h <= IMP_DRIFT_USABLE_HALF);
                src = "fallback";
            } else {
                ESP_LOGW(TAG, "import: %s fallback drift %lld ms implausible",
                         path, (long long)v);
            }
        }
    }
    if (!src && cJSON_IsObject(est) &&
        (json_bool(est, "has_drift", false) || estimate_state_ok(est)) &&
        json_i64(est, "clock_drift_ms", &v)) {
        if (llabs(v) <= IMP_DRIFT_MAX_MS) {
            if (!json_i64(est, "accuracy_half_ms", &h))
                json_i64(est, "half_ms", &h);
            if (!json_i64(est, "reference_at_ms", &at))
                json_i64(est, "computed_at_ms", &at);
            drift = v; half = h;
            valid = false;
            usable = (h >= 0 && h <= IMP_DRIFT_USABLE_HALF);
            src = "estimate";
        } else {
            ESP_LOGW(TAG, "import: %s estimate drift %lld ms implausible",
                     path, (long long)v);
        }
    }

    if (!src) {
        snprintf(d->source, sizeof(d->source), "somnobridge_none");
        return;
    }
    d->valid  = valid;
    d->usable = usable;
    d->half_ms = half;
    d->measured_at_ms = at;
    /* Only a usable drift may shift session timestamps (spec §4.2).  The
     * raw record stays inside somnobridge_drift for diagnostics. */
    d->drift_ms = d->usable ? drift : 0;
    snprintf(d->source, sizeof(d->source), "somnobridge_%s", src);
    ESP_LOGI(TAG, "import: %s drift=%lld ms, applied=%lld ms "
             "(%s, valid=%d usable=%d, half=%lld, tz=%s)",
             path, (long long)drift, (long long)d->drift_ms,
             d->source, (int)d->valid, (int)d->usable, (long long)half,
             d->dev_tz_off_s != INT32_MIN ? d->dev_tz_rule : "esp");
}

/* ── Session clustering ─────────────────────────────────────────────── */

typedef struct {
    const imp_file_t *brp, *pld, *sa2;
    const imp_file_t *eve, *csl;
    int64_t wav_ts;      /* waveform-cluster anchor (MaskOn domain), -1 none */
    int64_t eve_ts;      /* annotation-cluster anchor (TherapyStart), -1 none */
} imp_cluster_t;

static int file_ts_cmp(const void *a, const void *b)
{
    const imp_file_t *x = a, *y = b;
    if (x->ts_dev_ms != y->ts_dev_ms)
        return x->ts_dev_ms < y->ts_dev_ms ? -1 : 1;
    return strcmp(x->path, y->path);
}

static bool is_wave(imp_kind_t k) { return k == K_BRP || k == K_PLD || k == K_SA2; }
static bool is_ann(imp_kind_t k) { return k == K_EVE || k == K_CSL; }

static const imp_file_t **cluster_slot_mut(imp_cluster_t *cl, imp_kind_t k)
{
    switch (k) {
    case K_BRP: return &cl->brp;
    case K_PLD: return &cl->pld;
    case K_SA2: return &cl->sa2;
    case K_EVE: return &cl->eve;
    case K_CSL: return &cl->csl;
    default:    return NULL;
    }
}

static const imp_file_t *cluster_slot_get(const imp_cluster_t *cl, imp_kind_t k)
{
    switch (k) {
    case K_BRP: return cl->brp;
    case K_PLD: return cl->pld;
    case K_SA2: return cl->sa2;
    case K_EVE: return cl->eve;
    case K_CSL: return cl->csl;
    default:    return NULL;
    }
}

static bool stem_collides_cluster(const imp_file_t *files, int n_files,
                                  int idx, const imp_cluster_t *cl)
{
    int64_t ts = files[idx].ts_dev_ms;
    bool wave = is_wave(files[idx].kind);
    for (int k = idx - 1; k >= 0 && files[k].ts_dev_ms == ts; k--) {
        if (is_wave(files[k].kind) != wave) continue;
        const imp_file_t *occ = cluster_slot_get(cl, files[k].kind);
        if (occ && occ->ts_dev_ms != ts) return true;
    }
    for (int k = idx + 1; k < n_files && files[k].ts_dev_ms == ts; k++) {
        if (is_wave(files[k].kind) != wave) continue;
        const imp_file_t *occ = cluster_slot_get(cl, files[k].kind);
        if (occ && occ->ts_dev_ms != ts) return true;
    }
    return false;
}

/* Collect intra-domain candidates within IMP_CLUSTER_MS without assigning
 * annotation ownership across domains.  `files` is sorted in place and must
 * outlive the returned clusters.
 *
 * Two passes preserve AS10 +1..2 s split stems (BRP vs PLD/SAD, EVE vs CSL)
 * while preventing an earlier incomplete session at `t` (e.g. EVE without CSL)
 * from stealing a fuzzy <=2 s file from a newer session at `t + 2 s` that has
 * its own exact-stem sibling (`002550_CSL` sorted before `002550_EVE`). */
static int cluster_files(imp_file_t *files, int n_files,
                         imp_cluster_t *out, int max_out)
{
    if (n_files > IMP_MAX_FILES) return -1;
    qsort(files, n_files, sizeof(imp_file_t), file_ts_cmp);
    int n_out = 0;
    for (int i = 0; i < n_files; i++) {
        const imp_file_t *f = &files[i];
        if (!is_wave(f->kind) && !is_ann(f->kind)) continue;
        const imp_file_t **slot = NULL;
        /* Pass 1: exact stem match takes precedence over fuzzy <=2 s grouping. */
        for (int c = 0; c < n_out; c++) {
            int64_t anchor = is_wave(f->kind) ? out[c].wav_ts : out[c].eve_ts;
            if (anchor != f->ts_dev_ms) continue;
            const imp_file_t **existing = cluster_slot_mut(&out[c], f->kind);
            if (!existing || *existing) return -1; /* SA2/SAD aliases or duplicate kinds at same stem must fail */
            slot = existing;
            break;
        }
        /* Pass 2: AS10 fuzzy <= IMP_CLUSTER_MS split fallback when no exact-stem
         * sibling in out[c] already owns this domain's slot. */
        if (!slot) {
            for (int c = 0; c < n_out; c++) {
                int64_t anchor = is_wave(f->kind) ? out[c].wav_ts : out[c].eve_ts;
                if (anchor < 0) continue;
                const imp_file_t **existing = cluster_slot_mut(&out[c], f->kind);
                if (!existing) return -1;
                if (!*existing && f->ts_dev_ms - anchor >= 0 &&
                    f->ts_dev_ms - anchor <= IMP_CLUSTER_MS &&
                    !stem_collides_cluster(files, n_files, i, &out[c])) {
                    slot = existing;
                    break;
                }
            }
        }
        if (!slot) {
            if (n_out >= max_out) return -1;
            memset(&out[n_out], 0, sizeof(out[n_out]));
            out[n_out].wav_ts = is_wave(f->kind) ? f->ts_dev_ms : -1;
            out[n_out].eve_ts = is_ann(f->kind) ? f->ts_dev_ms : -1;
            slot = cluster_slot_mut(&out[n_out], f->kind);
            if (!slot) return -1;
            n_out++;
        }
        *slot = f;
    }
    return n_out;
}

/* ── Commit protocol ────────────────────────────────────────────────── */

/* The versioned marker claims a new cohort, not an older session's files. */
#define IMP_V2_MARKER "SomnoTrace import grouping v2\n"
static esp_err_t write_import_marker(const char *dir, const char *id)
{
    char p[448];
    snprintf(p, sizeof(p), "%s/%s_session.json.importing", dir, id);
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0664);
    if (fd < 0) return ESP_FAIL;
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(p);
        return ESP_FAIL;
    }
    if (fputs(IMP_V2_MARKER, f) < 0) {
        fclose(f);
        unlink(p);
        return ESP_FAIL;
    }
    return imp_flush_close(f, p);
}

static bool is_v2_import_marker(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char text[sizeof(IMP_V2_MARKER)];
    size_t n = fread(text, 1, sizeof(text), f);
    bool valid = n == sizeof(IMP_V2_MARKER) - 1 &&
                 !memcmp(text, IMP_V2_MARKER, n) && !ferror(f);
    fclose(f);
    return valid;
}

static void delete_import_marker(const char *dir, const char *id)
{
    char p[448];
    snprintf(p, sizeof(p), "%s/%s_session.json.importing", dir, id);
    unlink(p);
}

/* Rename every staged "<id>_*.part" in the streams dir to its final name. */
static esp_err_t publish_parts(const char *dir, const char *id)
{
    DIR *d = opendir(dir);
    if (!d) return ESP_FAIL;
    char stem[48];
    snprintf(stem, sizeof(stem), "%s_", id);
    size_t stem_len = strlen(stem);
    esp_err_t ret = ESP_OK;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && ret == ESP_OK) {
        const char *nm = ent->d_name;
        size_t nl = strlen(nm);
        if (nl <= stem_len + 5 || strncmp(nm, stem, stem_len) != 0) continue;
        if (strcmp(nm + nl - 5, ".part") != 0) continue;
        char from[640], to[640];
        snprintf(from, sizeof(from), "%s/%s", dir, nm);
        snprintf(to, sizeof(to), "%s/%.*s", dir, (int)(nl - 5), nm);
        if (imp_rename_replace(from, to) != 0) {
            ESP_LOGE(TAG, "import: publish %s: %s", nm, strerror(errno));
            ret = ESP_FAIL;
        }
    }
    closedir(d);
    return ret;
}

/* Boot/scan cleanup owns only explicit v2 import markers and their artifacts.
 * Legacy, malformed and unrelated .part files are not ours to remove. */
void edf_import_cleanup_residue(void)
{
    DIR *days = opendir(SD_STREAMS_DIR);
    if (!days) return;
    struct dirent *de;
    while ((de = readdir(days)) != NULL) {
        if (strlen(de->d_name) != 8) continue;
        char dpath[300];
        snprintf(dpath, sizeof(dpath), "%s/%.*s", SD_STREAMS_DIR, 8,
                 de->d_name);
        struct stat dst;
        if (stat(dpath, &dst) != 0 || !S_ISDIR(dst.st_mode)) continue;
        DIR *dd = opendir(dpath);
        if (!dd) continue;
        char dead[24][40];      /* ids whose .importing has no manifest */
        int n_dead = 0;
        struct dirent *fe;
        while ((fe = readdir(dd)) != NULL) {
            const char *nm = fe->d_name;
            size_t nl = strlen(nm);
            const char *mfx = "_session.json.importing";
            size_t ml = strlen(mfx);
            if (nl <= ml || strcmp(nm + nl - ml, mfx) != 0) continue;
            char id[40], mp[600], marker[600];
            size_t idl = nl - ml;
            if (idl >= sizeof(id)) continue;
            memcpy(id, nm, idl); id[idl] = '\0';
            snprintf(marker, sizeof(marker), "%s/%s", dpath, nm);
            if (!is_v2_import_marker(marker)) continue;
            snprintf(mp, sizeof(mp), "%s/%s_session.json", dpath, id);
            struct stat st;
            if (stat(mp, &st) == 0) {
                cJSON *m = read_json_file(mp);
                const cJSON *version = cJSON_GetObjectItemCaseSensitive(m, "import_grouping_version");
                const cJSON *state = cJSON_GetObjectItemCaseSensitive(m, "state");
                if (cJSON_IsNumber(version) && version->valuedouble == 2.0 &&
                    cJSON_IsString(state) && state->valuestring &&
                    !strcmp(state->valuestring, "completed"))
                    unlink(marker);
                cJSON_Delete(m);
            } else if (errno == ENOENT && n_dead < 24) {
                memcpy(dead[n_dead++], id, idl + 1);
            }
        }
        closedir(dd);
        if (!n_dead) continue;
        dd = opendir(dpath);
        if (!dd) continue;
        while ((fe = readdir(dd)) != NULL) {
            for (int i = 0; i < n_dead; i++) {
                size_t l = strlen(dead[i]);
                /* "<id>_<ext>" belongs to this import; "<id>_<N>_..." is a
                 * collision-suffixed different session — don't touch it. */
                if (strncmp(fe->d_name, dead[i], l) == 0 &&
                    fe->d_name[l] == '_' &&
                    !(fe->d_name[l + 1] >= '0' && fe->d_name[l + 1] <= '9')) {
                    char p[600];
                    snprintf(p, sizeof(p), "%s/%s", dpath, fe->d_name);
                    unlink(p);
                    break;
                }
            }
        }
        closedir(dd);
    }
    closedir(days);
}

/* ── Session conversion + commit ────────────────────────────────────── */

typedef struct {
    const imp_cluster_t *cl;
    const imp_drift_t   *drift;
    const cJSON         *ident;
    const cJSON         *settings;
    const char          *import_src;   /* "file_import" | "somnobridge" */
    const char          *src_family;   /* "AS10" | "AS11" | "" */
    const char          *src_serial;
    bool                 src_identity_verified;
    bool                 retain_raw;  /* cross-stem association retains source evidence */
    bool                 frozen;      /* matched a pre-cohort/future manifest */
    char                 src_hash[5][65]; /* source-byte fingerprints */
    uint64_t             src_size[5];
    uint8_t              src_record_count[5][8];
    char                 day[9];       /* streams noon-day label */
    char                 id[40];
    /* Bitmask over the cluster's source slots {brp,pld,sa2,eve,csl}
     * marking which sources the commit/augment path consumed (merged or
     * verified duplicate).  Sources whose bit is clear must NOT be
     * deleted — their coverage could not be verified. */
    uint8_t              src_consumed;
    uint32_t             n_flow, n_press, n_mm, n_sa2, n_pld, n_events;
} imp_work_t;

static const char *const imp_source_keys[] = { "brp", "pld", "sa2", "eve", "csl" };

static const imp_file_t *cluster_source(const imp_cluster_t *cl, int i)
{
    const imp_file_t *files[] = { cl->brp, cl->pld, cl->sa2, cl->eve, cl->csl };
    return files[i];
}

/* Hash an EDF or a prefix without loading it into RAM. For a growing EDF,
 * substitute the original record-count field before comparing its prefix.
 * The host hash is deterministic test identity only; firmware uses SHA-256. */
static esp_err_t hash_source(const char *path, uint64_t limit,
                             const uint8_t *old_count, char hex[65],
                             uint64_t *size_out, uint8_t *count_out)
{
    uint8_t *buf = imp_psram_malloc(8192);
    if (!buf) return ESP_ERR_NO_MEM;
    FILE *f = fopen(path, "rb");
    if (!f) { free(buf); return ESP_FAIL; }
    esp_err_t ret = ESP_OK;
    struct stat before, after;
    if (fstat(fileno(f), &before) != 0 || !S_ISREG(before.st_mode) ||
        before.st_size < 256 || (limit && limit > (uint64_t)before.st_size)) {
        fclose(f);
        free(buf);
        return ESP_FAIL;
    }
    uint64_t target = limit ? limit : (uint64_t)before.st_size;
    if (target < 256) { fclose(f); free(buf); return ESP_FAIL; }
    uint8_t digest[32];
#ifdef EDF_IMPORT_HOST
    uint64_t lanes[4];
    for (int lane = 0; lane < 4; lane++)
        lanes[lane] = 0xcbf29ce484222325ULL +
                      (uint64_t)lane * 0x9e3779b97f4a7c15ULL;
#else
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    if (mbedtls_sha256_starts(&hash, 0) != 0) ret = ESP_FAIL;
#endif
    uint64_t pos = 0;
    while (ret == ESP_OK && pos < target) {
        size_t want = target - pos < 8192 ? (size_t)(target - pos) : 8192;
        size_t n = fread(buf, 1, want, f);
        if (n != want) { ret = ESP_FAIL; break; }
        if (pos == 0) {
            if (count_out) memcpy(count_out, buf + 236, 8);
            if (old_count) memcpy(buf + 236, old_count, 8);
        }
#ifdef EDF_IMPORT_HOST
        for (size_t b = 0; b < n; b++)
            for (int lane = 0; lane < 4; lane++) {
                lanes[lane] ^= buf[b];
                lanes[lane] *= 0x100000001b3ULL;
            }
#else
        if (mbedtls_sha256_update(&hash, buf, n) != 0) ret = ESP_FAIL;
#endif
        pos += n;
    }
    if (ferror(f) || fstat(fileno(f), &after) != 0 ||
        before.st_size != after.st_size || before.st_mtime != after.st_mtime)
        ret = ESP_FAIL;
#ifdef EDF_IMPORT_HOST
    for (int lane = 0; lane < 4; lane++)
        for (int b = 0; b < 8; b++)
            digest[lane * 8 + b] = (uint8_t)(lanes[lane] >> (8 * b));
#else
    if (ret == ESP_OK && mbedtls_sha256_finish(&hash, digest) != 0)
        ret = ESP_FAIL;
    mbedtls_sha256_free(&hash);
#endif
    if (fclose(f) != 0) ret = ESP_FAIL;
    free(buf);
    if (ret == ESP_OK) {
        static const char chars[] = "0123456789abcdef";
        for (int b = 0; b < 32; b++) {
            hex[2 * b] = chars[digest[b] >> 4];
            hex[2 * b + 1] = chars[digest[b] & 15];
        }
        hex[64] = '\0';
        if (size_out) *size_out = (uint64_t)before.st_size;
    }
    return ret;
}

static esp_err_t hash_cluster_sources(imp_work_t *w, bool verify)
{
    for (int i = 0; i < 5; i++) {
        const imp_file_t *src = cluster_source(w->cl, i);
        if (!src) continue;
        char hash[65];
        uint64_t size;
        uint8_t count[8];
        esp_err_t err = hash_source(src->path, 0, NULL, hash, &size, count);
        if (err != ESP_OK) return err;
        if (verify && (strcmp(hash, w->src_hash[i]) || size != w->src_size[i]))
            return ESP_FAIL;
        if (!verify) {
            memcpy(w->src_hash[i], hash, sizeof(hash));
            w->src_size[i] = size;
            memcpy(w->src_record_count[i], count, sizeof(count));
        }
    }
    return ESP_OK;
}

static bool source_hash_metadata(const cJSON *entry, const char **hash,
                                 uint64_t *size, uint8_t count[8])
{
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(entry, "hash");
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(entry, "size");
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(entry, "records");
    if (!cJSON_IsString(h) || !h->valuestring || strlen(h->valuestring) != 64 ||
        !cJSON_IsNumber(s) || s->valuedouble < 256 ||
        s->valuedouble > 9007199254740991.0 || floor(s->valuedouble) != s->valuedouble ||
        !cJSON_IsString(r) || !r->valuestring || strlen(r->valuestring) != 16)
        return false;
    for (int i = 0; i < 8; i++) {
        char a = r->valuestring[2 * i], b = r->valuestring[2 * i + 1];
        int x = a >= '0' && a <= '9' ? a - '0' :
                a >= 'a' && a <= 'f' ? a - 'a' + 10 : -1;
        int y = b >= '0' && b <= '9' ? b - '0' :
                b >= 'a' && b <= 'f' ? b - 'a' + 10 : -1;
        if (x < 0 || y < 0) return false;
        count[i] = (uint8_t)((x << 4) | y);
    }
    *hash = h->valuestring;
    *size = (uint64_t)s->valuedouble;
    return true;
}

/* Only manifests created with these source anchors participate in the new
 * reconciliation path. Older imports and live recordings are not migrated. */
static bool manifest_record_sources(cJSON *manifest, const imp_cluster_t *cl,
                                    uint8_t consumed, const imp_work_t *w)
{
    cJSON *sources = cJSON_GetObjectItem(manifest, "import_sources");
    if (!sources) sources = cJSON_AddObjectToObject(manifest, "import_sources");
    if (!cJSON_IsObject(sources)) return false;
    cJSON *hashes = cJSON_GetObjectItemCaseSensitive(manifest, "import_sha256");
    if (w->src_identity_verified && !hashes)
        hashes = cJSON_AddObjectToObject(manifest, "import_sha256");
    if (w->src_identity_verified && !cJSON_IsObject(hashes)) return false;
    for (int i = 0; i < 5; i++) {
        const imp_file_t *file = cluster_source(cl, i);
        if (!file || !(consumed & (1u << i))) continue;
        cJSON *old = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]);
        if (old) {
            if (!cJSON_IsString(old) || !old->valuestring ||
                strcmp(old->valuestring, file->prefix)) return false;
        } else if (!cJSON_AddStringToObject(sources, imp_source_keys[i], file->prefix)) {
            return false;
        }
        if (w->src_identity_verified) {
            if (!w->src_hash[i][0] || w->src_size[i] > 9007199254740991ULL)
                return false;
            char count_hex[17];
            static const char chars[] = "0123456789abcdef";
            for (int b = 0; b < 8; b++) {
                count_hex[2 * b] = chars[w->src_record_count[i][b] >> 4];
                count_hex[2 * b + 1] = chars[w->src_record_count[i][b] & 15];
            }
            count_hex[16] = '\0';
            cJSON *next = cJSON_CreateObject();
            if (!next ||
                !cJSON_AddStringToObject(next, "hash", w->src_hash[i]) ||
                !cJSON_AddNumberToObject(next, "size", (double)w->src_size[i]) ||
                !cJSON_AddStringToObject(next, "records", count_hex)) {
                cJSON_Delete(next);
                return false;
            }
            cJSON *prev = cJSON_GetObjectItemCaseSensitive(hashes, imp_source_keys[i]);
            if (prev) {
                if (!cJSON_ReplaceItemInObjectCaseSensitive(hashes,
                                                           imp_source_keys[i], next)) {
                    cJSON_Delete(next);
                    return false;
                }
            } else if (!cJSON_AddItemToObject(hashes, imp_source_keys[i], next)) {
                cJSON_Delete(next);
                return false;
            }
        }
    }
    return true;
}

static int64_t source_anchor(const cJSON *sources, int first, int last)
{
    int64_t anchor = -1;
    for (int i = first; i < last; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]);
        int64_t t = cJSON_IsString(v) && v->valuestring
                  ? imp_parse_prefix_ms(v->valuestring) : -1;
        if (t >= 0 && (anchor < 0 || t < anchor)) anchor = t;
    }
    return anchor;
}

/* Without machine identity, a possible match is grounds to defer, never to
 * augment. A different source of the same kind proves it is not an exact
 * duplicate, but cannot override an exact match in another offered kind. */
static bool unattested_source_may_match(const cJSON *sources, const imp_cluster_t *cl)
{
    bool exact = false, different = false;
    for (int i = 0; i < 5; i++) {
        const imp_file_t *f = cluster_source(cl, i);
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]);
        if (!f || !v) continue;
        if (cJSON_IsString(v) && v->valuestring && !strcmp(v->valuestring, f->prefix))
            exact = true;
        else
            different = true;
    }
    if (exact) return true;
    if (different) return false;
    int64_t wave = source_anchor(sources, 0, 3);
    int64_t ann = source_anchor(sources, 3, 5);
    if (wave >= 0 && cl->wav_ts >= 0 &&
        llabs(wave - cl->wav_ts) <= IMP_CLUSTER_MS) return true;
    if (ann >= 0 && cl->eve_ts >= 0 &&
        llabs(ann - cl->eve_ts) <= IMP_CLUSTER_MS) return true;
    if (ann >= 0 && wave < 0 && cl->wav_ts >= 0 &&
        cl->wav_ts - ann >= -IMP_CLUSTER_MS &&
        cl->wav_ts - ann <= IMP_UNCERTAIN_MS) return true;
    if (ann < 0 && wave >= 0 && cl->eve_ts >= 0 &&
        wave - cl->eve_ts >= -IMP_CLUSTER_MS &&
        wave - cl->eve_ts <= IMP_UNCERTAIN_MS) return true;
    return false;
}

/* Returns 1 for the same native mask interval, 0 for different intervals,
 * or -1 when the STR cannot decide. Endpoints are used only for matching. */
static int native_mask_relation(const imp_work_t *w, int64_t ann, int64_t wave)
{
    if (ann < 0 || wave < ann || !w->day[0]) return -1;
    char path[340];
    snprintf(path, sizeof(path), "%s/%s.native.mask-intervals.json",
             SD_SUMMARIES_DIR, w->day);
    cJSON *m = read_native_day_json(path);
    const cJSON *serial = cJSON_GetObjectItemCaseSensitive(m, "serial");
    const cJSON *family = cJSON_GetObjectItemCaseSensitive(m, "family");
    const cJSON *day = cJSON_GetObjectItemCaseSensitive(m, "day");
    const cJSON *pairs = cJSON_GetObjectItemCaseSensitive(m, "pairs");
    bool valid = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "complete")) &&
                 cJSON_IsString(serial) && serial->valuestring &&
                 cJSON_IsString(family) && family->valuestring &&
                 cJSON_IsString(day) && day->valuestring &&
                 !strcmp(serial->valuestring, w->src_serial) &&
                 !strcmp(family->valuestring, w->src_family) &&
                 !strcmp(day->valuestring, w->day) && cJSON_IsArray(pairs) &&
                 cJSON_GetArraySize(pairs) > 0 && cJSON_GetArraySize(pairs) <= 20;
    int64_t noon = as11_time_local_noon_epoch(w->day) * 1000;
    int last_off = -1, index = 0, ann_index = -1, wave_index = -1, ann_off = -1;
    const cJSON *pair;
    cJSON_ArrayForEach(pair, pairs) {
        const cJSON *on_j = cJSON_GetArrayItem(pair, 0);
        const cJSON *off_j = cJSON_GetArrayItem(pair, 1);
        if (!valid || !cJSON_IsArray(pair) || cJSON_GetArraySize(pair) != 2 ||
            !cJSON_IsNumber(on_j) || !cJSON_IsNumber(off_j) ||
            on_j->valuedouble != on_j->valueint ||
            off_j->valuedouble != off_j->valueint ||
            on_j->valueint < 0 || on_j->valueint < last_off ||
            off_j->valueint <= on_j->valueint || off_j->valueint > 1440) {
            valid = false;
            break;
        }
        int on = on_j->valueint, off = off_j->valueint;
        int64_t on_ms = noon + (int64_t)on * 60000;
        int64_t off_ms = noon + (int64_t)off * 60000;
        if (ann >= on_ms && ann < on_ms + 60000) {
            ann_index = index;
            ann_off = off;
        }
        if (wave >= on_ms && wave < off_ms) wave_index = index;
        last_off = off;
        index++;
    }
    cJSON_Delete(m);
    if (valid && noon > 0 && ann_index >= 0 && wave_index < 0 &&
        ann_off >= 0 && ann_off < 1440 && wave >= noon + (int64_t)ann_off * 60000)
        return 0;
    if (!valid || noon <= 0 || ann_index < 0 || wave_index < 0) return -1;
    return ann_index == wave_index ? 1 : 0;
}

typedef enum {
    IMP_ASSOC_INDEPENDENT = 0,
    IMP_ASSOC_SAME_SOURCE,
    IMP_ASSOC_NATIVE_INTERVAL,
    IMP_ASSOC_HEURISTIC,
    IMP_ASSOC_DEFER_UNKNOWN,
    IMP_ASSOC_DEFER_CONFLICT
} imp_assoc_t;

/* A nearby timestamp is a reason to consider a claim, never positive proof. */
static imp_assoc_t association_policy(bool same_machine, bool same_stem,
                                      int mask_relation, bool competing)
{
    if (competing || (same_stem && mask_relation == 0))
        return IMP_ASSOC_DEFER_CONFLICT;
    if (mask_relation == 0) return IMP_ASSOC_INDEPENDENT;
    if (!same_machine) return IMP_ASSOC_DEFER_UNKNOWN;
    if (same_stem) return IMP_ASSOC_SAME_SOURCE;
    if (mask_relation == 1) return IMP_ASSOC_NATIVE_INTERVAL;
    return IMP_ASSOC_DEFER_UNKNOWN;
}

/* Old/live manifests have no import anchors. Compare their recorded device
 * time window when possible; unknown or malformed timing cannot disprove a
 * match, so it must not authorize a second publication. */
static bool frozen_manifest_may_match(const cJSON *m, const imp_cluster_t *cl,
                                      int64_t incoming_end_dev)
{
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(m, "start_epoch_ms");
    const cJSON *end = cJSON_GetObjectItemCaseSensitive(m, "end_epoch_ms");
    const cJSON *drift = cJSON_GetObjectItemCaseSensitive(m, "clock_drift_ms");
    if (!cJSON_IsNumber(start) || !cJSON_IsNumber(end) || !cJSON_IsNumber(drift) ||
        !isfinite(start->valuedouble) || !isfinite(end->valuedouble) ||
        !isfinite(drift->valuedouble) ||
        floor(start->valuedouble) != start->valuedouble ||
        floor(end->valuedouble) != end->valuedouble ||
        floor(drift->valuedouble) != drift->valuedouble ||
        start->valuedouble <= 0 || end->valuedouble < start->valuedouble ||
        end->valuedouble > 253402300799999.0 ||
        fabs(drift->valuedouble) > IMP_DRIFT_MAX_MS)
        return true;
    /* clock_drift_ms is the complete applied shift, including any zone delta. */
    int64_t shift = (int64_t)drift->valuedouble;
    int64_t old_start = (int64_t)start->valuedouble - shift;
    int64_t old_end = (int64_t)end->valuedouble - shift;
    int64_t incoming_start = cl->eve_ts >= 0 ? cl->eve_ts : cl->wav_ts;
    if (cl->wav_ts >= 0 && cl->wav_ts < incoming_start) incoming_start = cl->wav_ts;
    if (incoming_start < 0 || incoming_end_dev < incoming_start) return true;
    bool usable = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "clock_drift_valid")) ||
                  cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "clock_drift_usable"));
    int64_t uncertainty = usable ? IMP_CLUSTER_MS : IMP_DRIFT_MAX_MS;
    return incoming_start <= old_end + uncertainty &&
           incoming_end_dev >= old_start - uncertainty;
}

/* Match only a verified machine and unambiguous source anchors. The raw
 * source clock, not the current drift estimate, identifies a session. */
static esp_err_t find_import_match(const char *dir, imp_work_t *w,
                                   const imp_cluster_t *cl,
                                   int64_t incoming_end_dev,
                                   char *out_id, size_t out_len)
{
    bool incoming_verified = w->src_identity_verified && w->src_serial && w->src_family;
    DIR *d = opendir(dir);
    if (!d) return ESP_FAIL;
    int matches = 0;
    bool conflict = false;
    struct dirent *ent;
    const char *suffix = "_session.json";
    const size_t suffix_len = strlen(suffix);
    for (;;) {
        errno = 0;
        ent = readdir(d);
        if (!ent) {
            if (errno != 0) { closedir(d); return ESP_FAIL; }
            break;
        }
        size_t n = strlen(ent->d_name);
        if (n <= suffix_len || strcmp(ent->d_name + n - suffix_len, suffix))
            continue;
        size_t id_len = n - suffix_len;
        if (id_len >= out_len) { closedir(d); return ESP_ERR_INVALID_SIZE; }
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        cJSON *m = read_json_file(path);
        if (!cJSON_IsObject(m)) { cJSON_Delete(m); closedir(d); return ESP_FAIL; }
        const cJSON *sources = cJSON_GetObjectItemCaseSensitive(m, "import_sources");
        const cJSON *serial = cJSON_GetObjectItemCaseSensitive(m, "source_serial");
        const cJSON *family = cJSON_GetObjectItemCaseSensitive(m, "source_device_family");
        const cJSON *verified = cJSON_GetObjectItemCaseSensitive(m, "source_identity_verified");
        bool previous_verified = cJSON_IsTrue(verified) &&
                                 cJSON_IsString(serial) && serial->valuestring &&
                                 cJSON_IsString(family) && family->valuestring;
        if (!cJSON_IsObject(sources) || cJSON_GetArraySize(sources) == 0) {
            if (frozen_manifest_may_match(m, cl, incoming_end_dev)) {
                conflict = true;
                w->frozen = true;
            }
            cJSON_Delete(m);
            continue;
        }
        if (!incoming_verified || !previous_verified) {
            if (unattested_source_may_match(sources, cl)) conflict = true;
            cJSON_Delete(m);
            continue;
        }
        if (strcmp(serial->valuestring, w->src_serial) ||
            strcmp(family->valuestring, w->src_family)) {
            cJSON_Delete(m);
            continue;
        }
        bool exact = false, different = false, same_stem = false;
        for (int i = 0; i < 5; i++) {
            const imp_file_t *f = cluster_source(cl, i);
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]);
            if (!f) continue;
            if (v) {
                if (cJSON_IsString(v) && v->valuestring &&
                    !strcmp(v->valuestring, f->prefix))
                    exact = true;
                else
                    different = true;
            }
            for (int k = 0; k < 5; k++) {
                const cJSON *old = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[k]);
                if (cJSON_IsString(old) && old->valuestring &&
                    !strcmp(old->valuestring, f->prefix))
                    same_stem = true;
            }
        }
        int64_t old_wave = source_anchor(sources, 0, 3);
        int64_t old_ann = source_anchor(sources, 3, 5);
        int mask_pair = old_ann >= 0 && cl->wav_ts >= 0
                        ? native_mask_relation(w, old_ann, cl->wav_ts) : -1;
        int mask_reverse = old_wave >= 0 && cl->eve_ts >= 0
                           ? native_mask_relation(w, cl->eve_ts, old_wave) : -1;
        int mask = (mask_pair == 0 || mask_reverse == 0) ? 0 :
                   (mask_pair == 1 || mask_reverse == 1) ? 1 : -1;
        bool near = (old_wave >= 0 && cl->wav_ts >= 0 &&
                     llabs(old_wave - cl->wav_ts) <= IMP_CLUSTER_MS) ||
                    (old_ann >= 0 && cl->eve_ts >= 0 &&
                     llabs(old_ann - cl->eve_ts) <= IMP_CLUSTER_MS) ||
                    (old_ann >= 0 && cl->wav_ts >= 0 &&
                     llabs(old_ann - cl->wav_ts) <= IMP_MATCH_MS) ||
                    (old_wave >= 0 && cl->eve_ts >= 0 &&
                     llabs(old_wave - cl->eve_ts) <= IMP_MATCH_MS);
        int64_t prior_end = 0, prior_shift = 0;
        if (old_ann >= 0 && old_wave < 0 && cl->wav_ts >= old_ann &&
            (cl->wav_ts - old_ann <= IMP_UNCERTAIN_MS ||
             (json_i64(m, "end_epoch_ms", &prior_end) &&
              json_i64(m, "clock_drift_ms", &prior_shift) &&
              cl->wav_ts <= prior_end - prior_shift)))
            near = true;
        if (old_wave >= 0 && old_ann < 0 && cl->eve_ts >= 0 &&
            old_wave >= cl->eve_ts &&
            (old_wave - cl->eve_ts <= IMP_UNCERTAIN_MS ||
             incoming_end_dev >= old_wave))
            near = true;
        if (different && !exact && !same_stem) {
            /* Do not treat a previously committed empty annotation-only stub
             * (Recording starts only, zero events) as contesting a later
             * full TherapyStart + MaskOn session on the same machine:
             * 1. Requires import_ann_empty, so event-bearing annotation
             *    sessions still contest (preserving arrival safety).
             * 2. Requires incoming cl->eve_ts > old_ann && <= cl->wav_ts,
             *    so a bare late waveform for a real 0-AHI session still defers.
             * 3. Requires overlapping annotation kind so a >2 s split AS10
             *    {EVE} + {CSL} pair cannot supersede itself. */
            bool old_has_eve = cJSON_GetObjectItemCaseSensitive(sources, "eve") != NULL;
            bool old_has_csl = cJSON_GetObjectItemCaseSensitive(sources, "csl") != NULL;
            bool superseded_empty_stub =
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "import_ann_empty")) &&
                cl->eve_ts >= 0 && old_ann >= 0 &&
                old_ann < cl->eve_ts && cl->eve_ts <= cl->wav_ts &&
                ((old_has_eve && cl->eve != NULL) || (old_has_csl && cl->csl != NULL));
            /* Not the same cohort — but a stored annotation-only session
             * may still contest a wave grafted onto another annotation.
             * Mirror the wave-alone rule so a bundled source cannot bypass
             * a pending claim: a proven shared mask interval contests
             * outright, STR silence contests inside the unproven window,
             * and a proven different interval exonerates. */
            if (!superseded_empty_stub &&
                old_ann >= 0 && old_wave < 0 && cl->wav_ts >= old_ann &&
                (mask_pair == 1 ||
                 (mask_pair != 0 &&
                  (cl->wav_ts - old_ann <= IMP_UNCERTAIN_MS ||
                   (json_i64(m, "end_epoch_ms", &prior_end) &&
                    json_i64(m, "clock_drift_ms", &prior_shift) &&
                    cl->wav_ts <= prior_end - prior_shift)))))
                conflict = true;
            cJSON_Delete(m);
            continue;
        }
        bool same_wave_cohort = !different && old_wave >= 0 && cl->wav_ts >= 0 &&
                                llabs(old_wave - cl->wav_ts) <= IMP_CLUSTER_MS &&
                                (old_ann < 0 || cl->eve_ts < 0 ||
                                 llabs(old_ann - cl->eve_ts) <= IMP_CLUSTER_MS);
        bool same_ann_cohort = !different && old_ann >= 0 && cl->eve_ts >= 0 &&
                               llabs(old_ann - cl->eve_ts) <= IMP_CLUSTER_MS &&
                               (old_wave < 0 || cl->wav_ts < 0 ||
                                llabs(old_wave - cl->wav_ts) <= IMP_CLUSTER_MS);
        imp_assoc_t decision = association_policy(true,
                                                    same_stem || same_wave_cohort || same_ann_cohort,
                                                    mask, exact && different);
        if (decision == IMP_ASSOC_DEFER_CONFLICT ||
            (decision == IMP_ASSOC_DEFER_UNKNOWN && near)) {
            conflict = true;
        } else if (decision == IMP_ASSOC_SAME_SOURCE ||
                   decision == IMP_ASSOC_NATIVE_INTERVAL) {
            matches++;
            if (matches == 1) {
                memcpy(out_id, ent->d_name, id_len);
                out_id[id_len] = '\0';
            }
        }
        cJSON_Delete(m);
    }
    closedir(d);
    if (conflict || matches > 1) return ESP_ERR_NOT_SUPPORTED;
    return matches == 1 ? ESP_ERR_INVALID_STATE : ESP_OK;
}

/* A session already stored across a noon boundary cannot safely be moved
 * between day folders here. Retain a possible late complement for review
 * rather than silently creating a second session in the adjacent folder. */
static esp_err_t guard_adjacent_noon(imp_work_t *w, const imp_cluster_t *cl,
                                     int64_t end_dev)
{
    int day_number = as11_time_day_number(w->day);
    if (day_number < 0) return ESP_FAIL;
    for (int sign = -1; sign <= 1; sign += 2) {
        char day[9], dir[300], id[40];
        int year, month, day_of_month;
        imp_civil_from_days((int64_t)day_number + sign, &year, &month, &day_of_month);
        if (year < 0 || year > 9999 || month < 1 || month > 12 ||
            day_of_month < 1 || day_of_month > 31) return ESP_FAIL;
        snprintf(day, sizeof(day), "%04d%02d%02d", year, month, day_of_month);
        snprintf(dir, sizeof(dir), "%s/%s", SD_STREAMS_DIR, day);
        struct stat st;
        if (stat(dir, &st) != 0) {
            if (errno == ENOENT) continue;
            return ESP_FAIL;
        }
        if (!S_ISDIR(st.st_mode)) return ESP_FAIL;
        esp_err_t match = find_import_match(dir, w, cl, end_dev, id, sizeof(id));
        if (match == ESP_ERR_INVALID_STATE || match == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "import: possible cross-noon match; sources kept");
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (match != ESP_OK) return match;
    }
    return ESP_OK;
}

/* An absent manifest does not prove an id is unused: a live or historical
 * session can still have raw files or an unfamiliar recovery marker. */
static int session_id_has_artifacts(const char *dir, const char *id)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    int found = 0;
    size_t len = strlen(id);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (strncmp(name, id, len) == 0 && name[len] == '_' &&
            !(name[len + 1] >= '0' && name[len + 1] <= '9')) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

/* Find a free id without changing an existing live or legacy session. */
static esp_err_t pick_session_id(const char *dir, int64_t start_ntp,
                                 char *out_id, size_t out_len)
{
    char base[20];
    as11_time_format_session_prefix(start_ntp, base, sizeof(base));
    for (int sfx = 0; sfx < 100; sfx++) {
        char id[40];
        if (sfx == 0) snprintf(id, sizeof(id), "%s", base);
        else          snprintf(id, sizeof(id), "%s_%d", base, sfx + 1);
        char mp[448];
        snprintf(mp, sizeof(mp), "%s/%s_session.json", dir, id);
        struct stat st;
        if (stat(mp, &st) != 0) {
            if (errno != ENOENT) return ESP_FAIL;
            int artifacts = session_id_has_artifacts(dir, id);
            if (artifacts < 0) return ESP_FAIL;
            if (artifacts) return ESP_ERR_NOT_SUPPORTED;
            snprintf(out_id, out_len, "%s", id);
            return ESP_OK;
        }
        /* Do not rewrite a live or legacy session without source evidence. */
        cJSON *mj = read_json_file(mp);
        int64_t stt = 0;
        if (!mj || !json_i64(mj, "start_epoch_ms", &stt)) {
            cJSON_Delete(mj);
            return ESP_ERR_NOT_SUPPORTED;
        }
        cJSON_Delete(mj);
        if (stt && llabs(stt - start_ntp) <= (int64_t)IMP_SESS_DUP_MS) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        /* different session sharing the same second → next suffix */
    }
    return ESP_ERR_INVALID_SIZE;
}

/* ── Drift sidecar placement ────────────────────────────────────────────
 * <id>_session.json is read by pre-existing consumers that silently SKIP a
 * manifest above a fixed size: session_graph.c and the net_provision.c
 * "recreate" path at 4096 B (a skipped session vanishes from the web graph
 * and from recreate), time_sync.c at 8192 B, edf_gen's day rebuild and
 * session_writer_recover() at 16384 B (the latter then treats the session
 * as interrupted).  A SomnoBridge GET_DRIFT record can be up to 8 KiB, so
 * the sidecar is embedded verbatim only while it is small.  Larger ones put
 * a compact scalar projection in the manifest and keep the verbatim record
 * next to it as <id>_bridge_drift.json. */
#define IMP_DRIFT_EMBED_MAX   2048        /* embed verbatim up to this many bytes */
#define IMP_DRIFT_FILE_MAX    (64 * 1024) /* relocated verbatim copy cap */
#define IMP_MANIFEST_MAX      3584        /* hard cap, under the 4096 B reader limit */

static bool imp_json_scalar(const cJSON *j)
{
    return cJSON_IsNumber(j) || cJSON_IsString(j) || cJSON_IsBool(j) ||
           cJSON_IsNull(j);
}

/* Scalar members of the sidecar and of each tier record (one level down);
 * arrays and deeper objects are dropped. */
static cJSON *drift_compact(const cJSON *raw)
{
    cJSON *out = cJSON_CreateObject();
    if (!out) return NULL;
    for (const cJSON *m = raw->child; m; m = m->next) {
        if (!m->string) continue;
        if (imp_json_scalar(m)) {
            cJSON_AddItemToObject(out, m->string, cJSON_Duplicate(m, false));
        } else if (cJSON_IsObject(m)) {
            cJSON *o = cJSON_AddObjectToObject(out, m->string);
            if (!o) continue;
            for (const cJSON *c = m->child; c; c = c->next)
                if (c->string && imp_json_scalar(c))
                    cJSON_AddItemToObject(o, c->string, cJSON_Duplicate(c, false));
        }
    }
    return out;
}

/* Stage the verbatim sidecar as <id>_bridge_drift.json.part; publish_parts()
 * renames it with the rest of the session, residue cleanup removes it on
 * failure. */
static esp_err_t stage_drift_copy(const char *dir, const char *id, const char *txt)
{
    char p[448];
    snprintf(p, sizeof(p), "%s/%s_bridge_drift.json.part", dir, id);
    FILE *f = fopen(p, "w");
    if (!f) return ESP_FAIL;
    if (fputs(txt, f) < 0 || fputc('\n', f) != '\n') {
        fclose(f);
        unlink(p);
        return ESP_FAIL;
    }
    esp_err_t r = imp_flush_close(f, p);
    if (r != ESP_OK) unlink(p);
    return r;
}

/* Add the sidecar to the manifest: verbatim when small, else the compact
 * projection (+ pointer to the relocated copy when one was staged). */
static void manifest_add_drift(cJSON *r, const imp_drift_t *d, bool big,
                               const char *id, bool filed)
{
    if (!d->raw) return;
    if (!big) {
        cJSON_AddItemToObject(r, "somnobridge_drift", cJSON_Duplicate(d->raw, true));
        return;
    }
    cJSON *c = drift_compact(d->raw);
    if (c) cJSON_AddItemToObject(r, "somnobridge_drift", c);
    cJSON_AddBoolToObject(r, "somnobridge_drift_truncated", true);
    if (filed) {
        char nm[64];
        snprintf(nm, sizeof(nm), "%s_bridge_drift.json", id);
        cJSON_AddStringToObject(r, "somnobridge_drift_file", nm);
    }
}

/* Last line of defence: even a compact projection can blow the budget (e.g.
 * a huge scalar string) — drop the embed rather than the session. */
static void manifest_enforce_cap(cJSON *r)
{
    char *txt = cJSON_PrintUnformatted(r);
    bool over = txt && strlen(txt) + 1 > IMP_MANIFEST_MAX;
    free(txt);
    cJSON *drift = cJSON_GetObjectItemCaseSensitive(r, "somnobridge_drift");
    if (!over || !drift) return;

    /* If verbatim drift fits once compacted, downgrade in place rather than
     * dropping the summary fields altogether (verbatim copy is already staged
     * or preserved in <id>_bridge_drift.json). */
    if (cJSON_IsObject(drift) &&
        !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "somnobridge_drift_truncated"))) {
        cJSON *compact = drift_compact(drift);
        if (compact) {
            cJSON_ReplaceItemInObjectCaseSensitive(r, "somnobridge_drift", compact);
            if (!cJSON_GetObjectItemCaseSensitive(r, "somnobridge_drift_truncated"))
                cJSON_AddBoolToObject(r, "somnobridge_drift_truncated", true);
            txt = cJSON_PrintUnformatted(r);
            over = txt && strlen(txt) + 1 > IMP_MANIFEST_MAX;
            free(txt);
            if (!over) return;
        }
    }

    ESP_LOGW(TAG, "import: manifest over %d B — dropping embedded drift record",
             IMP_MANIFEST_MAX);
    cJSON_DeleteItemFromObject(r, "somnobridge_drift");
    if (!cJSON_GetObjectItem(r, "somnobridge_drift_truncated"))
        cJSON_AddBoolToObject(r, "somnobridge_drift_truncated", true);
}

static bool manifest_fits_reader_limit(const cJSON *manifest)
{
    char *text = cJSON_PrintUnformatted(manifest);
    bool fits = text && strlen(text) + 1 <= IMP_MANIFEST_MAX;
    free(text);
    return fits;
}

/* Growing provenance can push a formerly embedded drift document over the
 * reader limit. Preserve the original before dropping the embed. */
static esp_err_t preserve_overflowing_drift(const char *dir, const char *id,
                                           cJSON *manifest)
{
    cJSON *drift = cJSON_GetObjectItemCaseSensitive(manifest, "somnobridge_drift");
    if (manifest_fits_reader_limit(manifest) || !cJSON_IsObject(drift) ||
        cJSON_GetObjectItemCaseSensitive(manifest, "somnobridge_drift_file") ||
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(manifest, "somnobridge_drift_truncated")))
        return ESP_OK;
    char path[448], name[64];
    snprintf(name, sizeof(name), "%s_bridge_drift.json", id);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    struct stat st;
    if (stat(path, &st) == 0) {
        cJSON *existing = read_native_day_json(path);
        bool same = existing && cJSON_Compare(existing, drift, true);
        cJSON_Delete(existing);
        if (!same) return ESP_FAIL;
    } else if (errno != ENOENT || write_json_atomic(path, drift) != ESP_OK) {
        return ESP_FAIL;
    }
    if (!cJSON_AddStringToObject(manifest, "somnobridge_drift_file", name))
        return ESP_FAIL;
    return ESP_OK;
}

static uint32_t manifest_u32(const cJSON *m, const char *key)
{
    const cJSON *j = cJSON_GetObjectItem((cJSON *)m, key);
    return (cJSON_IsNumber(j) && j->valuedouble > 0)
               ? (uint32_t)j->valuedouble : 0;
}

static bool manifest_has_kind(const cJSON *kinds, const char *k)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, kinds)
        if (cJSON_IsString(it) && it->valuestring &&
            !strcmp(it->valuestring, k))
            return true;
    return false;
}

static void manifest_add_kind(cJSON *mj, const char *k)
{
    cJSON *kinds = cJSON_GetObjectItem(mj, "src_kinds");
    if (!cJSON_IsArray(kinds)) kinds = cJSON_AddArrayToObject(mj, "src_kinds");
    if (!kinds || manifest_has_kind(kinds, k)) return;
    cJSON_AddItemToArray(kinds, cJSON_CreateString(k));
}

static void manifest_set_num(cJSON *mj, const char *key, double v)
{
    cJSON *j = cJSON_GetObjectItem(mj, key);
    if (cJSON_IsNumber(j)) cJSON_SetNumberValue(j, v);
    else cJSON_AddNumberToObject(mj, key, v);
}

static void stream_type_for_suffix(const char *suffix, char *out, size_t cap,
                                   uint8_t *n_ch, uint16_t *stream_id)
{
    if (!strcmp(suffix, "flow"))         { snprintf(out, cap, "cpap.flow");    *n_ch = 1;  *stream_id = 1; }
    else if (!strcmp(suffix, "press"))   { snprintf(out, cap, "cpap.press");   *n_ch = 1;  *stream_id = 1; }
    else if (!strcmp(suffix, "flow_mm")) { snprintf(out, cap, "cpap.flow_mm"); *n_ch = 2;  *stream_id = 1; }
    else if (!strcmp(suffix, "pld"))     { snprintf(out, cap, "cpap.pld");     *n_ch = 12; *stream_id = 2; }
    else                                 { snprintf(out, cap, "cpap.sa2");     *n_ch = 2;  *stream_id = 3; }
}

typedef struct {
    bool           is_v4;
    snt4_reader_t *r4;
    FILE          *f2;
    char           want_type[24];
    int            n_ch;
    int16_t       *buf;     /* planar for v4 (n_ch * cap), interleaved for v2 */
    uint32_t       cap;
    uint32_t       len;
    uint32_t       pos;
    uint32_t       expected;
    uint32_t       total;
    bool           eof;
    bool           err;
} imp_cmp_cur_t;

static void imp_cmp_cur_close(imp_cmp_cur_t *c)
{
    if (c->r4) { snt4_reader_close(c->r4); c->r4 = NULL; }
    if (c->f2) { fclose(c->f2); c->f2 = NULL; }
    free(c->buf);
    c->buf = NULL;
}

static bool imp_cmp_cur_open(imp_cmp_cur_t *c, const char *path,
                             const char *want_type, int want_ch)
{
    memset(c, 0, sizeof(*c));
    c->n_ch = want_ch;
    snprintf(c->want_type, sizeof(c->want_type), "%s", want_type);

    if (snt4_file_is_gzip(path)) {
        c->is_v4 = true;
        c->r4 = snt4_reader_open(path);
        if (!c->r4) return false;
        c->cap = 512;
        c->buf = imp_malloc((size_t)want_ch * c->cap * sizeof(int16_t));
        if (!c->buf) { imp_cmp_cur_close(c); return false; }
        return true;
    }

    c->f2 = fopen(path, "rb");
    if (!c->f2) return false;
    snt_header_t h;
    struct stat st;
    if (snt_read_header(c->f2, &h) || fstat(fileno(c->f2), &st) ||
        st.st_size < 0 || h.n_channels != want_ch || h.sample_bytes != 2 ||
        (uint64_t)st.st_size != sizeof(h) + (uint64_t)h.n_channels * 2u * h.sample_count) {
        imp_cmp_cur_close(c);
        return false;
    }
    c->expected = h.sample_count;
    c->cap = 256;
    c->buf = imp_malloc((size_t)want_ch * c->cap * sizeof(int16_t));
    if (!c->buf) { imp_cmp_cur_close(c); return false; }
    return true;
}

static bool imp_cmp_cur_next(imp_cmp_cur_t *c, int16_t *out_fr)
{
    while (c->pos >= c->len && !c->eof && !c->err) {
        c->pos = c->len = 0;
        if (c->is_v4) {
            snt4_record_t rec;
            snt4_iter_status_t st = snt4_reader_next(c->r4, &rec);
            if (st == SNT4_ITER_EOF) {
                if (snt4_reader_had_error(c->r4)) c->err = true;
                else c->eof = true;
                break;
            }
            if (st < 0) { c->err = true; break; }
            if (st != SNT4_ITER_DATA_BLOCK || !rec.stream ||
                strcmp(rec.stream->stream_type, c->want_type) != 0)
                continue;
            if (rec.block.n_samples == 0) continue;
            if (rec.stream->n_channels != c->n_ch) { c->err = true; break; }
            if (rec.block.n_samples > c->cap) {
                int16_t *nb = imp_realloc(c->buf, (size_t)c->n_ch * rec.block.n_samples * sizeof(int16_t));
                if (!nb) { c->err = true; break; }
                c->buf = nb;
                c->cap = rec.block.n_samples;
            }
            void *ptrs[12];
            for (int i = 0; i < c->n_ch; i++)
                ptrs[i] = c->buf + (size_t)i * c->cap;
            if (snt4_reader_decode_all(&rec, ptrs, c->n_ch) != 0) {
                c->err = true;
                break;
            }
            c->len = rec.block.n_samples;
        } else {
            uint32_t rem = c->expected - c->total;
            if (rem == 0) { c->eof = true; break; }
            uint32_t want = rem < c->cap ? rem : c->cap;
            size_t got = fread(c->buf, (size_t)c->n_ch * 2u, want, c->f2);
            if (got != want) { c->err = true; break; }
            c->len = (uint32_t)got;
        }
    }
    if (c->pos >= c->len) return false;
    if (c->is_v4) {
        for (int i = 0; i < c->n_ch; i++)
            out_fr[i] = c->buf[(size_t)i * c->cap + c->pos];
    } else {
        memcpy(out_fr, c->buf + (size_t)c->pos * c->n_ch, (size_t)c->n_ch * sizeof(int16_t));
    }
    c->pos++;
    c->total++;
    return true;
}

/* Compare converted samples rather than trusting a filename or sample count.
 * Both old and new streams must decode cleanly and the shorter must be an
 * exact prefix.  Returns 1 for growth, 2 for shorter, 0 for equal, -1 for conflict. */
static int staged_stream_relation(const char *dir, const char *id, const char *suffix)
{
    bool is_raw = (!strcmp(suffix, "flow") || !strcmp(suffix, "press"));
    char stype[24];
    uint8_t n_ch = 0;
    uint16_t sid = 0;
    stream_type_for_suffix(suffix, stype, sizeof(stype), &n_ch, &sid);

    char old_path[448], new_path[456];
    if (is_raw) {
        snprintf(old_path, sizeof(old_path), "%s/%s_%s.snt", dir, id, suffix);
        snprintf(new_path, sizeof(new_path), "%s.part", old_path);
    } else {
        snprintf(old_path, sizeof(old_path), "%s/%s_overview.snt", dir, id);
        struct stat st;
        if (stat(old_path, &st) != 0)
            snprintf(old_path, sizeof(old_path), "%s/%s_%s.snt", dir, id, suffix);
        snprintf(new_path, sizeof(new_path), "%s/%s_%s.snt.stg", dir, id, suffix);
    }

    imp_cmp_cur_t old_c, new_c;
    if (!imp_cmp_cur_open(&old_c, old_path, stype, n_ch)) return -1;
    if (!imp_cmp_cur_open(&new_c, new_path, stype, n_ch)) {
        imp_cmp_cur_close(&old_c);
        return -1;
    }

    int result = -1;
    int16_t fa[12], fb[12];
    for (;;) {
        bool ha = imp_cmp_cur_next(&old_c, fa);
        bool hb = imp_cmp_cur_next(&new_c, fb);
        if (!ha && !hb) break;
        if (ha && hb) {
            if (memcmp(fa, fb, (size_t)n_ch * sizeof(int16_t)) != 0) goto done;
        } else if (ha) {
            while (imp_cmp_cur_next(&old_c, fa)) {}
            break;
        } else {
            while (imp_cmp_cur_next(&new_c, fb)) {}
            break;
        }
    }
    if (old_c.err || new_c.err) goto done;
    result = new_c.total > old_c.total ? 1 : (new_c.total < old_c.total ? 2 : 0);

done:
    imp_cmp_cur_close(&old_c);
    imp_cmp_cur_close(&new_c);
    return result;
}

static void remove_staged_stream(const char *dir, const char *id, const char *suffix)
{
    char path[456];
    snprintf(path, sizeof(path), "%s/%s_%s.snt.part", dir, id, suffix);
    unlink(path);
    snprintf(path, sizeof(path), "%s/%s_%s.snt.stg", dir, id, suffix);
    unlink(path);
}

static bool extract_legacy_event_line(const char *raw, char *out, size_t cap)
{
    size_t len = strlen(raw);
    while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r')) len--;
    if (len == 0) return false;
    cJSON *root = cJSON_Parse(raw);
    if (!root) return false;
    bool ok = false;
    cJSON *params = cJSON_GetObjectItem(root, "params");
    cJSON *did = params ? cJSON_GetObjectItem(params, "dataId") : NULL;
    cJSON *events = params ? cJSON_GetObjectItem(params, "events") : NULL;
    cJSON *ev = (events && cJSON_IsArray(events)) ? cJSON_GetArrayItem(events, 0) : NULL;
    cJSON *evt = ev ? cJSON_GetObjectItem(ev, "event") : NULL;
    cJSON *rt = ev ? cJSON_GetObjectItem(ev, "reportTime") : NULL;
    if (cJSON_IsString(evt) && cJSON_IsString(rt)) {
        cJSON *dur = cJSON_GetObjectItem(ev, "durationSeconds");
        cJSON *bd = cJSON_GetObjectItem(ev, "backdateSeconds");
        int64_t ms = as11_time_parse_iso8601_ms(rt->valuestring);
        int dur_s = cJSON_IsNumber(dur) ? (int)dur->valuedouble : 0;
        int bd_s = cJSON_IsNumber(bd) ? (int)bd->valuedouble : 0;
        int n = fmt_event_line(out, cap,
                               cJSON_IsString(did) ? did->valuestring : "Event",
                               evt->valuestring, ms > 0 ? ms : 0, dur_s, bd_s, 0);
        ok = (n > 0);
    }
    cJSON_Delete(root);
    return ok;
}

static esp_err_t read_old_overview_events(const char *dir, const char *id,
                                          imp_line_set_t *S, bool *is_v4_old)
{
    char ov_path[448];
    snprintf(ov_path, sizeof(ov_path), "%s/%s_overview.snt", dir, id);
    *is_v4_old = snt4_file_is_gzip(ov_path);
    if (*is_v4_old) {
        snt4_reader_t *r = snt4_reader_open(ov_path);
        if (!r) return ESP_FAIL;
        snt4_record_t rec;
        esp_err_t ret = ESP_OK;
        while (snt4_reader_next(r, &rec) > 0 && ret == ESP_OK) {
            if (rec.type != SNT4_REC_EVENT_BLOCK || !rec.payload || rec.payload_len == 0)
                continue;
            const char *p = (const char *)rec.payload;
            const char *end = p + rec.payload_len;
            while (p < end && ret == ESP_OK) {
                const char *nl = memchr(p, '\n', (size_t)(end - p));
                size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
                if (llen > 0) {
                    char *dup = imp_malloc(llen + 2u);
                    if (!dup) { ret = ESP_FAIL; break; }
                    memcpy(dup, p, llen);
                    dup[llen] = '\n';
                    dup[llen + 1] = '\0';
                    if (S->n >= S->cap) {
                        int ncap = S->cap ? S->cap * 2 : 64;
                        char **t = imp_realloc(S->v, (size_t)ncap * sizeof(char *));
                        if (!t) { free(dup); ret = ESP_FAIL; break; }
                        S->v = t; S->cap = ncap;
                    }
                    S->v[S->n++] = dup;
                }
                p = nl ? (nl + 1) : end;
            }
        }
        if (snt4_reader_had_error(r)) ret = ESP_FAIL;
        snt4_reader_close(r);
        return ret;
    }

    char ev_path[448];
    snprintf(ev_path, sizeof(ev_path), "%s/%s_events.snt", dir, id);
    FILE *old = fopen(ev_path, "r");
    if (!old) return ESP_FAIL;
    char *line = imp_malloc(640);
    if (!line) { fclose(old); return ESP_FAIL; }
    esp_err_t ret = ESP_OK;
    while (fgets(line, 640, old)) {
        if (!strchr(line, '\n')) { ret = ESP_FAIL; break; }
        char conv[640];
        const char *use = extract_legacy_event_line(line, conv, sizeof(conv)) ? conv : line;
        size_t ul = strlen(use);
        char *dup = imp_malloc(ul + 1u);
        if (!dup) { ret = ESP_FAIL; break; }
        memcpy(dup, use, ul + 1u);
        if (S->n >= S->cap) {
            int ncap = S->cap ? S->cap * 2 : 64;
            char **t = imp_realloc(S->v, (size_t)ncap * sizeof(char *));
            if (!t) { free(dup); ret = ESP_FAIL; break; }
            S->v = t; S->cap = ncap;
        }
        S->v[S->n++] = dup;
    }
    if (ferror(old)) ret = ESP_FAIL;
    free(line);
    fclose(old);
    return ret;
}

static bool write_v4_overview_schemas(snt4_writer_t *w)
{
    static const char *const s_mm =
        "{\"stream_type\":\"cpap.flow_mm\",\"source\":\"edf_import\",\"kind\":\"periodic\","
        "\"period_us\":[1000000,1],\"default_encoding\":1,\"channels\":["
        "{\"name\":\"flow_min\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.6,\"missing\":-32768},"
        "{\"name\":\"flow_max\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.6,\"missing\":-32768}]}";
    static const char *const s_pld =
        "{\"stream_type\":\"cpap.pld\",\"source\":\"edf_import\",\"kind\":\"periodic\","
        "\"period_us\":[2000000,1],\"default_encoding\":1,\"channels\":["
        "{\"name\":\"mask_press\",\"unit\":\"cmH2O\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"therapy_press\",\"unit\":\"cmH2O\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"epr_press\",\"unit\":\"cmH2O\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"leak\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.6,\"missing\":-32768},"
        "{\"name\":\"resp_rate\",\"unit\":\"bpm\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"tid_vol\",\"unit\":\"L\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"min_vent\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"tgt_vent\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"ie_ratio\",\"unit\":\"%\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"snore\",\"unit\":\"index\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"flow_lim\",\"unit\":\"index\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"insp_time\",\"unit\":\"s\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768}]}";
    static const char *const s_sa2 =
        "{\"stream_type\":\"cpap.sa2\",\"source\":\"edf_import\",\"kind\":\"periodic\","
        "\"period_us\":[1000000,1],\"default_encoding\":1,\"channels\":["
        "{\"name\":\"pulse\",\"unit\":\"bpm\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"spo2\",\"unit\":\"%\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768}]}";
    return snt4_writer_write_schema(w, 1u, 0u, s_mm) == 0 &&
           snt4_writer_write_schema(w, 2u, 0u, s_pld) == 0 &&
           snt4_writer_write_schema(w, 3u, 0u, s_sa2) == 0;
}

static esp_err_t copy_stream_into_overview(const char *src_path, const char *want_type,
                                           uint16_t dst_stream_id, const char *const *ch_names,
                                           int n_ch, uint32_t period_us,
                                           snt4_writer_t *dst_w)
{
    if (!src_path) return ESP_OK;
    struct stat st;
    if (stat(src_path, &st) != 0) return ESP_OK;

    snt4_channel_desc_t descs[12];
    for (int i = 0; i < n_ch; i++) {
        memset(&descs[i], 0, sizeof(descs[i]));
        snprintf(descs[i].name, sizeof(descs[i].name), "%s", ch_names[i]);
        descs[i].dtype = SNT4_DTYPE_I16;
        descs[i].encoding_override = -1;
    }

    if (snt4_file_is_gzip(src_path)) {
        snt4_reader_t *r = snt4_reader_open(src_path);
        if (!r) return ESP_FAIL;
        uint32_t cap = 512;
        int16_t *buf = imp_malloc((size_t)n_ch * cap * sizeof(int16_t));
        if (!buf) { snt4_reader_close(r); return ESP_ERR_NO_MEM; }
        esp_err_t ret = ESP_OK;
        snt4_record_t rec;
        while (snt4_reader_next(r, &rec) > 0) {
            if (rec.type != SNT4_REC_DATA_BLOCK || !rec.stream ||
                strcmp(rec.stream->stream_type, want_type) != 0)
                continue;
            if (rec.block.n_samples == 0) continue;
            if (rec.block.n_samples > cap) {
                int16_t *nb = imp_realloc(buf, (size_t)n_ch * rec.block.n_samples * sizeof(int16_t));
                if (!nb) { ret = ESP_ERR_NO_MEM; break; }
                buf = nb;
                cap = rec.block.n_samples;
            }
            void *ptrs[12];
            for (int i = 0; i < n_ch; i++) ptrs[i] = buf + (size_t)i * cap;
            if (snt4_reader_decode_channels(&rec, ch_names, ptrs, n_ch) != 0 ||
                snt4_writer_write_block(dst_w, dst_stream_id, rec.block.start_epoch_us,
                                        rec.block.duration_us, rec.block.n_samples,
                                        rec.block.block_flags, rec.block.encoding,
                                        descs, (const void *const *)ptrs, n_ch) != 0) {
                ret = ESP_FAIL;
                break;
            }
        }
        if (snt4_reader_had_error(r)) ret = ESP_FAIL;
        free(buf);
        snt4_reader_close(r);
        return ret;
    }

    FILE *f = fopen(src_path, "rb");
    if (!f) return ESP_FAIL;
    snt_header_t h;
    if (snt_read_header(f, &h) || h.n_channels != (uint8_t)n_ch || h.sample_bytes != 2) {
        fclose(f);
        return ESP_FAIL;
    }
    const uint32_t batch = IMP_SNT4_BATCH;
    int16_t *planar = imp_malloc((size_t)n_ch * batch * sizeof(int16_t));
    int16_t *inter = imp_malloc((size_t)n_ch * batch * sizeof(int16_t));
    if (!planar || !inter) {
        free(planar); free(inter); fclose(f);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = ESP_OK;
    int64_t next_us = h.start_epoch_ms * 1000LL;
    uint32_t rem = h.sample_count;
    while (rem > 0 && ret == ESP_OK) {
        uint32_t n = rem < batch ? rem : batch;
        if (fread(inter, (size_t)n_ch * 2u, n, f) != n) { ret = ESP_FAIL; break; }
        void *ptrs[12];
        for (int c = 0; c < n_ch; c++) ptrs[c] = planar + (size_t)c * batch;
        for (uint32_t i = 0; i < n; i++)
            for (int c = 0; c < n_ch; c++)
                planar[(size_t)c * batch + i] = inter[(size_t)i * n_ch + c];
        uint64_t dur_us = (uint64_t)n * (uint64_t)period_us;
        if (snt4_writer_write_block(dst_w, dst_stream_id, next_us, dur_us, n,
                                    0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                    descs, (const void *const *)ptrs, n_ch) != 0)
            ret = ESP_FAIL;
        next_us += (int64_t)dur_us;
        rem -= n;
    }
    free(planar);
    free(inter);
    fclose(f);
    return ret;
}

static esp_err_t assemble_overview_snt4(const char *dir, const char *id,
                                        const char *old_ov, int64_t start_ntp_ms,
                                        int64_t end_ntp_ms, int64_t shift_ms,
                                        bool use_mm_stg, bool use_pld_stg,
                                        bool use_sa2_stg, bool use_ev_stg)
{
    static const char *const k_mm_n[2]  = { "flow_min", "flow_max" };
    static const char *const k_sa2_n[2] = { "pulse", "spo2" };

    char part_path[448], mm_path[448], pld_path[448], sa2_path[448], ev_path[448];
    snprintf(part_path, sizeof(part_path), "%s/%s_overview.snt.part", dir, id);
    snprintf(mm_path, sizeof(mm_path), "%s/%s_flow_mm.snt.stg", dir, id);
    snprintf(pld_path, sizeof(pld_path), "%s/%s_pld.snt.stg", dir, id);
    snprintf(sa2_path, sizeof(sa2_path), "%s/%s_sa2.snt.stg", dir, id);
    snprintf(ev_path, sizeof(ev_path), "%s/%s_events.snt.stg", dir, id);

    char leg_mm[448], leg_pld[448], leg_sa2[448];
    snprintf(leg_mm, sizeof(leg_mm), "%s/%s_flow_mm.snt", dir, id);
    snprintf(leg_pld, sizeof(leg_pld), "%s/%s_pld.snt", dir, id);
    snprintf(leg_sa2, sizeof(leg_sa2), "%s/%s_sa2.snt", dir, id);

    snt4_writer_t *ov = snt4_writer_open(part_path, false);
    if (!ov) return ESP_FAIL;

    esp_err_t ret = ESP_OK;
    if (!write_v4_overview_schemas(ov)) ret = ESP_FAIL;

    const char *mm_src  = use_mm_stg  ? mm_path  : (old_ov ? old_ov : leg_mm);
    const char *pld_src = use_pld_stg ? pld_path : (old_ov ? old_ov : leg_pld);
    const char *sa2_src = use_sa2_stg ? sa2_path : (old_ov ? old_ov : leg_sa2);

    if (ret == ESP_OK) ret = copy_stream_into_overview(mm_src,  "cpap.flow_mm", 1u, k_mm_n,        2,  1000000u, ov);
    if (ret == ESP_OK) ret = copy_stream_into_overview(pld_src, "cpap.pld",     2u, IMP_PLD_NAMES, 12, 2000000u, ov);
    if (ret == ESP_OK) ret = copy_stream_into_overview(sa2_src, "cpap.sa2",     3u, k_sa2_n,       2,  1000000u, ov);

    if (ret == ESP_OK) {
        if (use_ev_stg) {
            FILE *ef = fopen(ev_path, "r");
            if (ef) {
                char *chunk = imp_malloc(8192);
                char *line = imp_malloc(640);
                size_t clen = 0;
                if (!chunk || !line) { ret = ESP_ERR_NO_MEM; }
                while (ret == ESP_OK && fgets(line, 640, ef)) {
                    size_t ll = strlen(line);
                    if (clen + ll > 8192 && clen > 0) {
                        if (snt4_writer_write_events(ov, 4u, chunk, clen) != 0) ret = ESP_FAIL;
                        clen = 0;
                    }
                    if (ll > 8192) { ret = ESP_FAIL; break; }
                    memcpy(chunk + clen, line, ll);
                    clen += ll;
                }
                if (ret == ESP_OK && clen > 0) {
                    if (snt4_writer_write_events(ov, 4u, chunk, clen) != 0) ret = ESP_FAIL;
                }
                free(chunk);
                free(line);
                fclose(ef);
            }
        } else {
            imp_line_set_t prev_ev = {0};
            bool unused_v4 = false;
            if (read_old_overview_events(dir, id, &prev_ev, &unused_v4) == ESP_OK && prev_ev.n > 0) {
                char *chunk = imp_malloc(8192);
                size_t clen = 0;
                if (!chunk) ret = ESP_ERR_NO_MEM;
                for (int i = 0; i < prev_ev.n && ret == ESP_OK; i++) {
                    size_t ll = strlen(prev_ev.v[i]);
                    if (clen + ll > 8192 && clen > 0) {
                        if (snt4_writer_write_events(ov, 4u, chunk, clen) != 0) ret = ESP_FAIL;
                        clen = 0;
                    }
                    memcpy(chunk + clen, prev_ev.v[i], ll);
                    clen += ll;
                }
                if (ret == ESP_OK && clen > 0) {
                    if (snt4_writer_write_events(ov, 4u, chunk, clen) != 0) ret = ESP_FAIL;
                }
                free(chunk);
            }
            line_set_free(&prev_ev);
        }
    }

    if (ret == ESP_OK) {
        char meta[256];
        snprintf(meta, sizeof(meta),
                 "{\"fmt\":4,\"source\":\"edf_import\",\"start_epoch_ms\":%lld,"
                 "\"end_epoch_ms\":%lld,\"clock_drift_ms\":%lld,\"clean_close\":true}",
                 (long long)start_ntp_ms, (long long)end_ntp_ms, (long long)shift_ms);
        if (snt4_writer_write_meta(ov, meta) != 0) ret = ESP_FAIL;
    }

    if (snt4_writer_close(ov) != 0) ret = ESP_FAIL;
    unlink(mm_path);
    unlink(pld_path);
    unlink(sa2_path);
    unlink(ev_path);
    if (ret != ESP_OK) unlink(part_path);
    return ret;
}

/* Keep previously imported respiratory events when only one annotation
 * file arrives.  Reads old events from _overview.snt (or legacy _events.snt)
 * and stages merged SNTv4 JSONL lines into _events.snt.stg. */
static esp_err_t stage_merged_events(const char *dir, const char *id,
                                     const imp_cluster_t *cl,
                                     int64_t eve_dev, int64_t wav_dev,
                                     int64_t end_dev, int64_t shift_ms,
                                     bool *changed, uint8_t *new_kinds)
{
    imp_line_set_t cand = {0}, old_lines = {0}, out_lines = {0};
    *new_kinds = 0;
    *changed = false;
    uint32_t n_events = 0;
    if (collect_ann_lines(cl->eve, cl->csl, shift_ms, &cand, &n_events) != ESP_OK) {
        line_set_free(&cand);
        return ESP_FAIL;
    }
    bool *seen = imp_calloc(cand.n ? (size_t)cand.n : 1, sizeof(bool));
    bool is_v4_old = false;
    esp_err_t ret = ESP_FAIL;
    if (!seen || read_old_overview_events(dir, id, &old_lines, &is_v4_old) != ESP_OK)
        goto done;

    uint32_t ignored = 0;
    if (events_render(NULL, NULL, eve_dev, wav_dev, end_dev, shift_ms,
                      emit_to_set, &out_lines, &ignored) != ESP_OK) goto done;

    for (int j = 0; j < old_lines.n; j++) {
        const char *line = old_lines.v[j];
        if (strstr(line, "\"dataId\":\"UsageEvents-TherapyStatusEvents\""))
            continue;
        size_t ll = strlen(line);
        char *dup = imp_malloc(ll + 1u);
        if (!dup) goto done;
        memcpy(dup, line, ll + 1u);
        if (out_lines.n >= out_lines.cap) {
            int ncap = out_lines.cap ? out_lines.cap * 2 : 64;
            char **t = imp_realloc(out_lines.v, (size_t)ncap * sizeof(char *));
            if (!t) { free(dup); goto done; }
            out_lines.v = t; out_lines.cap = ncap;
        }
        out_lines.v[out_lines.n++] = dup;

        bool found = false;
        for (int i = 0; i < cand.n; i++) {
            if (!seen[i] && !strcmp(line, cand.v[i])) {
                seen[i] = true;
                found = true;
                break;
            }
        }
        bool respiratory = strstr(line, "\"dataId\":\"TherapyEvents-RespiratoryEvents\"") != NULL;
        bool csl_event = strstr(line, "\"event\":\"CsrStart\"") ||
                         strstr(line, "\"event\":\"CsrEnd\"");
        if (respiratory && (csl_event ? cl->csl != NULL : cl->eve != NULL) && !found) {
            ret = ESP_ERR_NOT_SUPPORTED;
            goto done;
        }
    }
    for (int i = 0; i < cand.n; i++) {
        if (seen[i]) continue;
        size_t ll = strlen(cand.v[i]);
        char *dup = imp_malloc(ll + 1u);
        if (!dup) goto done;
        memcpy(dup, cand.v[i], ll + 1u);
        if (out_lines.n >= out_lines.cap) {
            int ncap = out_lines.cap ? out_lines.cap * 2 : 64;
            char **t = imp_realloc(out_lines.v, (size_t)ncap * sizeof(char *));
            if (!t) { free(dup); goto done; }
            out_lines.v = t; out_lines.cap = ncap;
        }
        out_lines.v[out_lines.n++] = dup;
        bool csl = strstr(cand.v[i], "\"event\":\"CsrStart\"") ||
                   strstr(cand.v[i], "\"event\":\"CsrEnd\"");
        *new_kinds |= (uint8_t)(1u << (csl ? 4 : 3));
    }

    *changed = (out_lines.n != old_lines.n);
    for (int i = 0; !*changed && i < out_lines.n; i++) {
        if (strcmp(out_lines.v[i], old_lines.v[i]) != 0) *changed = true;
    }

    char stg_path[456];
    snprintf(stg_path, sizeof(stg_path), "%s/%s_events.snt.stg", dir, id);
    FILE *out = fopen(stg_path, "w");
    if (!out) goto done;
    bool wok = true;
    for (int i = 0; i < out_lines.n && wok; i++) {
        if (fputs(out_lines.v[i], out) < 0) wok = false;
    }
    if (wok) ret = imp_flush_close(out, stg_path);
    else { fclose(out); unlink(stg_path); ret = ESP_FAIL; }
    if (ret == ESP_OK && !*changed) unlink(stg_path);

done:
    free(seen);
    line_set_free(&cand);
    line_set_free(&old_lines);
    line_set_free(&out_lines);
    return ret;
}

/* Legacy/future cohorts are immutable. Only consume a byte-identical replay
 * when its identity, complete fingerprint and published artifacts all exist. */
static bool frozen_exact_duplicate(const char *dir, const char *id,
                                   const cJSON *manifest, const imp_work_t *w,
                                   const imp_cluster_t *cl, uint8_t *consumed)
{
    *consumed = 0;
    if (!w->src_identity_verified) return false;
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(manifest, "state");
    const cJSON *sources = cJSON_GetObjectItemCaseSensitive(manifest, "import_sources");
    const cJSON *hashes = cJSON_GetObjectItemCaseSensitive(manifest, "import_sha256");
    if (!cJSON_IsString(state) || !state->valuestring ||
        strcmp(state->valuestring, "completed") || !cJSON_IsObject(sources) ||
        !cJSON_IsObject(hashes)) return false;
    char path[448];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s_session.json.importing", dir, id);
    if (stat(path, &st) == 0 || errno != ENOENT) return false;
    snprintf(path, sizeof(path), "%s/%s_augment.pending", dir, id);
    if (stat(path, &st) == 0 || errno != ENOENT) return false;
    char ov_path[448];
    snprintf(ov_path, sizeof(ov_path), "%s/%s_overview.snt", dir, id);
    const cJSON *fmt_j = cJSON_GetObjectItemCaseSensitive(manifest, "fmt");
    bool is_v4 = (cJSON_IsNumber(fmt_j) && fmt_j->valuedouble == 4.0) ||
                 (stat(ov_path, &st) == 0);
    static const char *const artifacts_v2[] = {
        "_flow.snt", "_pld.snt", "_sa2.snt", "_events.snt", "_events.snt"
    };
    static const char *const artifacts_v4[] = {
        "_flow.snt", "_overview.snt", "_overview.snt", "_overview.snt", "_overview.snt"
    };
    const char *const *artifacts = is_v4 ? artifacts_v4 : artifacts_v2;
    uint8_t offered = 0;
    for (int i = 0; i < 5; i++) {
        const imp_file_t *file = cluster_source(cl, i);
        if (!file) continue;
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]);
        const cJSON *entry = cJSON_GetObjectItemCaseSensitive(hashes, imp_source_keys[i]);
        const char *hash;
        uint64_t size;
        uint8_t records[8];
        if (!cJSON_IsString(name) || !name->valuestring ||
            strcmp(name->valuestring, file->prefix) ||
            !source_hash_metadata(entry, &hash, &size, records) ||
            strcmp(hash, w->src_hash[i]) || size != w->src_size[i] ||
            memcmp(records, w->src_record_count[i], sizeof(records)))
            return false;
        snprintf(path, sizeof(path), "%s/%s%s", dir, id, artifacts[i]);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
            return false;
        offered |= (uint8_t)(1u << i);
    }
    *consumed = offered;
    return offered != 0;
}

/* New imports carry source anchors, allowing updates to be checked against
 * their own converted streams without touching older or live sessions. */
static esp_err_t augment_sourced_session(const char *dir, const char *id,
                                         imp_work_t *w, const imp_cluster_t *cl,
                                         int64_t end_dev)
{
    char mp[448];
    snprintf(mp, sizeof(mp), "%s/%s_session.json", dir, id);
    cJSON *mj = read_json_file(mp);
    cJSON *sources = cJSON_GetObjectItemCaseSensitive(mj, "import_sources");
    if (!cJSON_IsObject(sources)) { cJSON_Delete(mj); return ESP_ERR_NOT_SUPPORTED; }
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(mj, "import_grouping_version");
    if (!cJSON_IsNumber(version) || version->valuedouble != 2.0) {
        bool duplicate = frozen_exact_duplicate(dir, id, mj, w, cl, &w->src_consumed);
        if (!duplicate) w->frozen = true;
        cJSON_Delete(mj);
        return duplicate ? ESP_ERR_INVALID_STATE : ESP_ERR_NOT_SUPPORTED;
    }
    for (int i = 0; i < 5; i++) {
        const imp_file_t *file = cluster_source(cl, i);
        if (!file) continue;
        bool same_stem = false;
        for (int k = 0; k < 5; k++) {
            const cJSON *old = cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[k]);
            if (cJSON_IsString(old) && old->valuestring &&
                !strcmp(old->valuestring, file->prefix)) same_stem = true;
        }
        if (!same_stem) w->retain_raw = true;
    }

    char pending_path[448];
    snprintf(pending_path, sizeof(pending_path), "%s/%s_augment.pending", dir, id);
    struct stat pending_stat;
    bool pending = stat(pending_path, &pending_stat) == 0;
    if ((pending && !S_ISREG(pending_stat.st_mode)) ||
        (!pending && errno != ENOENT)) {
        cJSON_Delete(mj);
        return ESP_FAIL;
    }
    int64_t old_start = 0, old_end = 0, shift = 0, old_off = 0;
    if (!json_i64(mj, "start_epoch_ms", &old_start) ||
        !json_i64(mj, "end_epoch_ms", &old_end) ||
        !json_i64(mj, "clock_drift_ms", &shift)) {
        cJSON_Delete(mj);
        return ESP_ERR_NOT_SUPPORTED;
    }
    json_i64(mj, "waveform_offset_ms", &old_off);
    int64_t old_wave = -1;
    json_i64(mj, "import_wave_dev_ms", &old_wave);
    int64_t old_ann = source_anchor(sources, 3, 5);
    int64_t eve_dev = old_ann >= 0 ? old_ann : cl->eve_ts;
    int64_t wav_dev = old_wave >= 0 ? old_wave : cl->wav_ts;
    int64_t start_dev = eve_dev >= 0 ? eve_dev : wav_dev;
    if (start_dev < 0) { cJSON_Delete(mj); return ESP_ERR_NOT_SUPPORTED; }
    if (imp_shift_at(w->drift, start_dev) != shift)
        ESP_LOGI(TAG, "import: %s retains its original clock correction for late files", id);
    if (wav_dev < 0) wav_dev = start_dev;
    int64_t wav_ntp = old_wave >= 0 ? old_start + old_off : wav_dev + shift;
    int64_t start_ntp = start_dev + shift;
    int64_t end_ntp = end_dev + shift;
    if (end_ntp < old_end) { end_ntp = old_end; end_dev = old_end - shift; }
    const uint32_t m_flow = manifest_u32(mj, "brp_samples");
    const uint32_t m_press = manifest_u32(mj, "press_samples");
    const uint32_t m_mm = manifest_u32(mj, "brp_mm_samples");
    const uint32_t m_sa2 = manifest_u32(mj, "sa2_samples");
    const uint32_t m_pld = manifest_u32(mj, "pld_samples");
    uint32_t nf = 0, np = 0, nm = 0, ns = 0, nl = 0;
    bool change_brp = false, change_sa2 = false, change_pld = false;
    bool metadata_changed = false, events_changed = false;
    uint8_t new_event_kinds = 0;
    esp_err_t ret = ESP_FAIL;
    uint8_t offered = 0;
    for (int i = 0; i < 5; i++) {
        if (!cluster_source(cl, i)) continue;
        offered |= (uint8_t)(1u << i);
        if (!cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]))
            metadata_changed = true;
    }

    if (cl->brp) {
        imp_edf_t *e = imp_malloc(sizeof(*e));
        esp_err_t r = e ? imp_edf_open(e, cl->brp->path) : ESP_ERR_NO_MEM;
        if (r == ESP_OK) r = conv_brp(e, dir, id, wav_ntp, &nf, &np, &nm);
        free(e);
        if (r != ESP_OK) goto done;
        bool recorded = cJSON_GetObjectItemCaseSensitive(sources, "brp") != NULL;
        int flow = recorded && m_flow ? staged_stream_relation(dir, id, "flow") : 1;
        int mm = recorded && m_mm ? staged_stream_relation(dir, id, "flow_mm") : 1;
        int press = recorded && m_press ? staged_stream_relation(dir, id, "press") : (np ? 1 : 0);
        if (flow < 0 || mm < 0 || press < 0 ||
            ((flow == 1 || mm == 1 || press == 1) &&
             (flow == 2 || mm == 2 || press == 2)) ||
            (pending && (flow == 2 || mm == 2 || press == 2))) goto conflict;
        change_brp = pending || flow == 1 || mm == 1 || press == 1;
        if (!change_brp) {
            remove_staged_stream(dir, id, "flow");
            remove_staged_stream(dir, id, "flow_mm");
            remove_staged_stream(dir, id, "press");
        }
    }
    if (cl->sa2) {
        imp_edf_t *e = imp_malloc(sizeof(*e));
        esp_err_t r = e ? imp_edf_open(e, cl->sa2->path) : ESP_ERR_NO_MEM;
        if (r == ESP_OK) r = conv_sa2(e, dir, id, wav_ntp, &ns);
        free(e);
        if (r != ESP_OK) goto done;
        bool recorded = cJSON_GetObjectItemCaseSensitive(sources, "sa2") != NULL;
        int rel = recorded && m_sa2 ? staged_stream_relation(dir, id, "sa2") : 1;
        if (rel < 0 || (pending && rel == 2)) goto conflict;
        change_sa2 = pending || rel == 1;
        if (!change_sa2) remove_staged_stream(dir, id, "sa2");
    }
    if (cl->pld) {
        imp_edf_t *e = imp_malloc(sizeof(*e));
        esp_err_t r = e ? imp_edf_open(e, cl->pld->path) : ESP_ERR_NO_MEM;
        if (r == ESP_OK) r = conv_pld(e, dir, id, wav_ntp, &nl);
        free(e);
        if (r != ESP_OK) goto done;
        bool recorded = cJSON_GetObjectItemCaseSensitive(sources, "pld") != NULL;
        int rel = recorded && m_pld ? staged_stream_relation(dir, id, "pld") : 1;
        if (rel < 0 || (pending && rel == 2)) goto conflict;
        change_pld = pending || rel == 1;
        if (!change_pld) remove_staged_stream(dir, id, "pld");
    }
    esp_err_t event_result = stage_merged_events(dir, id, cl, eve_dev, wav_dev,
                                                 end_dev, shift, &events_changed,
                                                 &new_event_kinds);
    if (event_result == ESP_ERR_NOT_SUPPORTED) goto conflict;
    if (event_result != ESP_OK) goto done;
    if (w->src_identity_verified) {
        const cJSON *hashes = cJSON_GetObjectItemCaseSensitive(mj, "import_sha256");
        bool represented[] = {change_brp, change_pld, change_sa2,
                              (new_event_kinds & (1u << 3)) != 0,
                              (new_event_kinds & (1u << 4)) != 0};
        for (int i = 0; i < 5; i++) {
            if (!(offered & (1u << i)) ||
                !cJSON_GetObjectItemCaseSensitive(sources, imp_source_keys[i]))
                continue;
            const cJSON *old = cJSON_GetObjectItemCaseSensitive(hashes, imp_source_keys[i]);
            const char *old_hash;
            uint64_t old_size;
            uint8_t old_count[8];
            if (!source_hash_metadata(old, &old_hash, &old_size, old_count))
                goto conflict;
            if (strcmp(old_hash, w->src_hash[i])) {
                if ((!represented[i] && !pending) || w->src_size[i] <= old_size)
                    goto conflict;
                char prefix_hash[65];
                esp_err_t h = hash_source(cluster_source(cl, i)->path, old_size,
                                          old_count, prefix_hash, NULL, NULL);
                if (h != ESP_OK) goto done;
                if (strcmp(prefix_hash, old_hash)) goto conflict;
            }
        }
        if (hash_cluster_sources(w, true) != ESP_OK) goto done;
    }
    if (!manifest_record_sources(mj, cl, offered, w)) goto conflict;

    bool changed = change_brp || change_sa2 || change_pld || metadata_changed ||
                   events_changed || pending || start_ntp != old_start || end_ntp != old_end;
    if (changed) {
        if (change_brp) {
            manifest_set_num(mj, "brp_samples", nf);
            manifest_set_num(mj, "press_samples", np);
            manifest_set_num(mj, "brp_mm_samples", nm);
            manifest_add_kind(mj, "brp");
        }
        if (change_sa2) { manifest_set_num(mj, "sa2_samples", ns); manifest_add_kind(mj, "sa2"); }
        if (change_pld) { manifest_set_num(mj, "pld_samples", nl); manifest_add_kind(mj, "pld"); }
        if (cl->eve) manifest_add_kind(mj, "eve");
        if (cl->csl) manifest_add_kind(mj, "csl");
        if (old_wave < 0 && cl->wav_ts >= 0)
            manifest_set_num(mj, "import_wave_dev_ms", (double)cl->wav_ts);
        if (cl->wav_ts >= 0 || events_changed)
            cJSON_DeleteItemFromObjectCaseSensitive(mj, "import_ann_empty");
        manifest_set_num(mj, "start_epoch_ms", (double)start_ntp);
        manifest_set_num(mj, "end_epoch_ms", (double)end_ntp);
        manifest_set_num(mj, "waveform_offset_ms", (double)(wav_ntp - start_ntp));
        char iso[32];
        imp_epoch_to_local_iso(start_ntp, iso, sizeof(iso));
        cJSON_ReplaceItemInObject(mj, "start_iso", cJSON_CreateString(iso));
        imp_epoch_to_local_iso(end_ntp, iso, sizeof(iso));
        cJSON_ReplaceItemInObject(mj, "end_iso", cJSON_CreateString(iso));
        if (preserve_overflowing_drift(dir, id, mj) != ESP_OK) goto done;
        manifest_enforce_cap(mj);
        if (!manifest_fits_reader_limit(mj)) goto done;
        if (change_brp || change_sa2 || change_pld || events_changed) {
            char old_ov[448];
            snprintf(old_ov, sizeof(old_ov), "%s/%s_overview.snt", dir, id);
            struct stat ov_st;
            const char *use_old_ov = (stat(old_ov, &ov_st) == 0) ? old_ov : NULL;
            if (assemble_overview_snt4(dir, id, use_old_ov, start_ntp, end_ntp, shift,
                                       change_brp, change_pld, change_sa2,
                                       events_changed) != ESP_OK) goto done;
            manifest_set_num(mj, "fmt", 4);
        }
        /* A manifest is published last. If power or a write fails after
         * replacing any stream, a retry must republish the offered sources
         * and refresh the manifest/export even when the bytes now match. */
        if (!pending) {
            FILE *mark = fopen(pending_path, "w");
            if (!mark || imp_flush_close(mark, pending_path) != ESP_OK) goto done;
        }
        if (publish_parts(dir, id) != ESP_OK || write_json_atomic(mp, mj) != ESP_OK)
            goto done;
        if (unlink(pending_path) != 0 && errno != ENOENT) goto done;
    }
    w->src_consumed = offered;
    ret = changed ? ESP_OK : ESP_ERR_INVALID_STATE;
    goto done;

conflict:
    ESP_LOGW(TAG, "import: %s changed source conflicts with recorded samples; kept", id);
    ret = ESP_ERR_NOT_SUPPORTED;
done:
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        remove_staged_stream(dir, id, "flow");
        remove_staged_stream(dir, id, "flow_mm");
        remove_staged_stream(dir, id, "press");
        remove_staged_stream(dir, id, "sa2");
        remove_staged_stream(dir, id, "pld");
        remove_staged_stream(dir, id, "overview");
        remove_staged_stream(dir, id, "events");
    }
    cJSON_Delete(mj);
    return ret;
}

static esp_err_t commit_session(imp_work_t *w, const imp_cluster_t *cl,
                                const imp_drift_t *drift)
{
    /* Session anchors (device domain).  The applied shift is the measured
     * drift plus, when the sidecar confirms a fixed zone for the source
     * device, the delta to the ESP's own zone — evaluated per anchor so
     * a session straddling an ESP DST boundary still lands exactly. */
    int64_t anchor_dev = (cl->eve_ts >= 0) ? cl->eve_ts : cl->wav_ts;
    int64_t wav_off_ms = (cl->eve_ts >= 0 && cl->wav_ts >= 0)
                         ? cl->wav_ts - cl->eve_ts : 0;
    int64_t wav_dev = (cl->wav_ts >= 0) ? cl->wav_ts : anchor_dev;
    const int64_t shift = imp_shift_at(drift, anchor_dev);
    int64_t start_ntp = anchor_dev + shift;
    int64_t wav_ntp   = wav_dev + imp_shift_at(drift, wav_dev);
    int64_t end_dev   = anchor_dev;

    /* Longest member file span ends the session */
    const imp_file_t *memb[] = { cl->brp, cl->pld, cl->sa2, cl->eve, cl->csl };
    const bool ann_only = !cl->brp && !cl->pld && !cl->sa2;
    for (int i = 0; i < 5; i++) {
        if (!memb[i]) continue;
        imp_edf_t *e = imp_malloc(sizeof(imp_edf_t));
        if (!e) return ESP_ERR_NO_MEM;
        esp_err_t opened = imp_edf_open(e, memb[i]->path);
        if (opened == ESP_OK) {
            int64_t span = (int64_t)(e->rdur_s * 1000.0) * e->n_records;
            /* Annotation files declare 0 s records, so a mask-less session's
             * span is its last annotation's end instead.  With waveforms the
             * waveform files alone define the end. */
            if (ann_only && e->is_ann) {
                int64_t a = 0;
                esp_err_t span_err = imp_ann_span_ms(memb[i]->path, i == 4, &a);
                if (span_err != ESP_OK) {
                    free(e);
                    return span_err;
                }
                if (a > span) span = a;
            }
            int64_t fend = e->ts_dev_ms >= 0 ? e->ts_dev_ms + span
                                             : memb[i]->ts_dev_ms;
            if (fend > end_dev) end_dev = fend;
        }
        free(e);
        if (opened != ESP_OK) return opened;
    }
    /* A mask-less session still needs end > start: the day spool and
     * SessionModeEntries ignore zero-length windows, and the AS11 itself
     * records MaskOff = MaskOn for 0-duration sessions. */
    if (ann_only && end_dev <= anchor_dev)
        end_dev = anchor_dev + 1000;
    int64_t end_ntp = end_dev + imp_shift_at(drift, end_dev);

    /* Noon-day stream folder — raw device time, never drifted.  Create the
     * full parent chain defensively: a fresh card whose first content is an
     * IMPORT/ drop may not have the app tree yet. */
    imp_noon_day_local(anchor_dev, w->day, sizeof(w->day));
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/%s", SD_STREAMS_DIR, w->day);
    mkdir(SD_APP_DIR, 0775);
    mkdir(SD_SESSIONS_DIR, 0775);
    mkdir(SD_STREAMS_DIR, 0775);
    mkdir(dir, 0775);

    esp_err_t sel = guard_adjacent_noon(w, cl, end_dev);
    if (sel != ESP_OK) return sel;
    sel = find_import_match(dir, w, cl, end_dev, w->id, sizeof(w->id));
    if (sel == ESP_ERR_INVALID_STATE) {
        /* The session already exists — merge whatever this cluster can
         * still offer instead of deleting a late-recovered file as a
         * duplicate (augment returns INVALID_STATE for a true dup). */
        return augment_sourced_session(dir, w->id, w, cl, end_dev);
    }
    if (sel != ESP_OK) return sel;
    sel = pick_session_id(dir, start_ntp, w->id, sizeof(w->id));
    if (sel != ESP_OK) return sel;

    ESP_LOGI(TAG, "import: session %s (day %s, wav+%lld ms, %s)",
             w->id, w->day, (long long)wav_off_ms, drift->source);

    if (write_import_marker(dir, w->id) != ESP_OK) return ESP_FAIL;
    esp_err_t ret = ESP_FAIL;
    const char *fail_step = "init";
    uint32_t n_flow = 0, n_press = 0, n_mm = 0, n_sa2 = 0, n_pld = 0, n_ev = 0;
    bool drift_big = false, drift_filed = false;

    /* ── Waveforms → staged .part ──
     * A source file that opens but carries none of its expected signals
     * (NOT_FOUND) degrades to the "absent" equivalent instead of failing
     * the session. */
    bool have_brp = false, have_sa2 = false, have_pld = false;
    if (cl->brp) {
        fail_step = "conv_brp";
        imp_edf_t *e = imp_malloc(sizeof(imp_edf_t));
        esp_err_t r = e ? imp_edf_open(e, cl->brp->path) : ESP_ERR_NO_MEM;
        if (r == ESP_OK) {
            r = conv_brp(e, dir, w->id, wav_ntp, &n_flow, &n_press, &n_mm);
            if (r == ESP_ERR_NOT_FOUND) r = ESP_OK;   /* no Flow → absent */
        }
        free(e);
        if (r != ESP_OK) goto out;
        have_brp = (n_flow > 0);
    }
    if (cl->sa2) {
        fail_step = "conv_sa2";
        imp_edf_t *e = imp_malloc(sizeof(imp_edf_t));
        esp_err_t r = e ? imp_edf_open(e, cl->sa2->path) : ESP_ERR_NO_MEM;
        if (r == ESP_OK) {
            r = conv_sa2(e, dir, w->id, wav_ntp, &n_sa2);
            if (r == ESP_ERR_NOT_FOUND) r = ESP_OK;
        }
        free(e);
        if (r != ESP_OK) goto out;
        have_sa2 = (n_sa2 > 0);
    }
    if (cl->pld) {
        fail_step = "conv_pld";
        imp_edf_t *e = imp_malloc(sizeof(imp_edf_t));
        esp_err_t r = e ? imp_edf_open(e, cl->pld->path) : ESP_ERR_NO_MEM;
        if (r == ESP_OK) {
            r = conv_pld(e, dir, w->id, wav_ntp, &n_pld);
            if (r == ESP_ERR_NOT_FOUND) r = ESP_OK;
        }
        free(e);
        if (r != ESP_OK) goto out;
        have_pld = (n_pld > 0);
    }
    /* No oximeter stream on the source card → write an all-missing sa2.snt
     * for the session duration (spec §3.3) so SomnoStage sees explicit
     * absent data instead of a missing file. */
    if (cl->brp && !have_sa2) {
        fail_step = "write_missing_sa2";
        int64_t wav_secs = (end_dev - wav_dev) / 1000;
        if (wav_secs < 0) wav_secs = 0;
        if (wav_secs > 24 * 3600) wav_secs = 24 * 3600;
        if (write_missing_sa2(dir, w->id, wav_ntp, (uint32_t)wav_secs,
                              &n_sa2) != ESP_OK) goto out;
    }
    /* Empty streams for kinds the source didn't carry → header/schema-only
     * EDFs on re-export (matches sub-60 s session behaviour). */
    if (!have_brp) {
        fail_step = "empty_brp";
        static const char *const k_f_n[1] = { "flow" };
        static const char *const k_f_u[1] = { "L/min" };
        static const char *const k_f_s[1] = { "0.6" };
        static const char *const k_p_n[1] = { "press" };
        static const char *const k_p_u[1] = { "cmH2O" };
        static const char *const k_p_s[1] = { "0.01" };
        char p[400];
        imp_snt4_w_t t;
        snprintf(p, sizeof(p), "%s/%s_flow.snt", dir, w->id);
        if (imp_snt4_open(&t, p, ".part", "cpap.flow", 40000u, 1, k_f_n, k_f_u, k_f_s, wav_ntp) != ESP_OK ||
            imp_snt4_finish(&t) != ESP_OK) goto out;
        snprintf(p, sizeof(p), "%s/%s_press.snt", dir, w->id);
        if (imp_snt4_open(&t, p, ".part", "cpap.press", 40000u, 1, k_p_n, k_p_u, k_p_s, wav_ntp) != ESP_OK ||
            imp_snt4_finish(&t) != ESP_OK) goto out;
    }

    /* ── Events → staged .stg ── */
    fail_step = "write_events_snt";
    if (write_events_snt(dir, w->id, cl->eve, cl->csl,
                         cl->eve_ts, wav_dev, end_dev, shift, &n_ev) != ESP_OK)
        goto out;

    /* Assemble consolidated <id>_overview.snt.part from staged streams + events */
    fail_step = "assemble_overview_snt4";
    if (assemble_overview_snt4(dir, w->id, NULL, start_ntp, end_ntp, shift,
                               have_brp, have_pld, (n_sa2 > 0), true) != ESP_OK)
        goto out;

    /* ── Drift sidecar: embed verbatim, or project + relocate (see above) ── */
    if (drift->raw) {
        char *dtxt = cJSON_PrintUnformatted(drift->raw);
        if (dtxt) {
            size_t dl = strlen(dtxt);
            drift_big = dl > IMP_DRIFT_EMBED_MAX;
            if (drift_big && dl <= IMP_DRIFT_FILE_MAX)
                drift_filed = (stage_drift_copy(dir, w->id, dtxt) == ESP_OK);
            free(dtxt);
        }
    }

    fail_step = "hash_cluster_sources";
    if (w->src_identity_verified && hash_cluster_sources(w, true) != ESP_OK)
        goto out;
    /* Publish sidecars before the manifest, so a committed session does not
     * lose its source identity/settings if an auxiliary write fails. */
    fail_step = "publish_parts";
    if (publish_parts(dir, w->id) != ESP_OK) goto out;
    if (w->ident) {
        fail_step = "write_ident";
        char p[448];
        snprintf(p, sizeof(p), "%s/%s_ident.json", dir, w->id);
        if (write_json_atomic(p, w->ident) != ESP_OK) goto out;
    }
    if (w->settings) {
        fail_step = "write_settings";
        char p[448];
        snprintf(p, sizeof(p), "%s/%s_settings.json", dir, w->id);
        if (write_json_atomic(p, w->settings) != ESP_OK) goto out;
    }
    /* The manifest remains the commit point for all published files. */
    {
        fail_step = "manifest_alloc";
        cJSON *r = cJSON_CreateObject();
        if (!r || !cJSON_AddNumberToObject(r, "import_grouping_version", 2)) {
            cJSON_Delete(r);
            goto out;
        }
        char iso[32];
        imp_epoch_to_local_iso(start_ntp, iso, sizeof(iso));
        cJSON_AddStringToObject(r, "id", w->id);
        cJSON_AddNumberToObject(r, "start_epoch_ms", (double)start_ntp);
        cJSON_AddNumberToObject(r, "end_epoch_ms", (double)end_ntp);
        cJSON_AddStringToObject(r, "start_iso", iso);
        imp_epoch_to_local_iso(end_ntp, iso, sizeof(iso));
        cJSON_AddStringToObject(r, "end_iso", iso);
        cJSON_AddStringToObject(r, "state", "completed");
        cJSON_AddNumberToObject(r, "fmt", 4);
        cJSON_AddBoolToObject(r, "pre_gated", true);
        cJSON_AddNumberToObject(r, "waveform_offset_ms", (double)wav_off_ms);
        cJSON_AddNumberToObject(r, "brp_samples", (double)n_flow);
        cJSON_AddNumberToObject(r, "brp_mm_samples", (double)n_mm);
        cJSON_AddNumberToObject(r, "press_samples", (double)n_press);
        cJSON_AddNumberToObject(r, "sa2_samples", (double)n_sa2);
        cJSON_AddNumberToObject(r, "pld_samples", (double)n_pld);
        /* Which source kinds were offered at commit: the augment path
         * relies on it to merge a late-recovered file without ever
         * discarding verifiable content. */
        cJSON *kinds = cJSON_AddArrayToObject(r, "src_kinds");
        if (kinds) {
            if (cl->brp) cJSON_AddItemToArray(kinds, cJSON_CreateString("brp"));
            if (cl->pld) cJSON_AddItemToArray(kinds, cJSON_CreateString("pld"));
            if (cl->sa2) cJSON_AddItemToArray(kinds, cJSON_CreateString("sa2"));
            if (cl->eve) cJSON_AddItemToArray(kinds, cJSON_CreateString("eve"));
            if (cl->csl) cJSON_AddItemToArray(kinds, cJSON_CreateString("csl"));
        }
        fail_step = "manifest_sources";
        if (!manifest_record_sources(r, cl, 0x1f, w)) {
            cJSON_Delete(r);
            goto out;
        }
        if (cl->wav_ts >= 0)
            cJSON_AddNumberToObject(r, "import_wave_dev_ms", (double)cl->wav_ts);
        /* Tag zero-event annotation-only stubs (aborted TherapyStart with no
         * MaskOn) so find_import_match() does not mistake them for a contest
         * against an immediately following TherapyStart + MaskOn session. */
        if (ann_only && n_ev == 0)
            cJSON_AddBoolToObject(r, "import_ann_empty", true);
        cJSON_AddNumberToObject(r, "stream_notifications", 0);
        cJSON_AddNumberToObject(r, "gap_events", 0);
        cJSON_AddNumberToObject(r, "gap_missing", 0);
        /* The applied session shift: measured drift + device-zone delta
         * at the session anchor.  Downstream readers reconstruct device
         * time as start_epoch_ms - clock_drift_ms, so the total applied
         * shift is what must be recorded here; the decomposition stays
         * visible in device_tz_* and somnobridge_drift. */
        cJSON_AddNumberToObject(r, "clock_drift_ms", (double)shift);
        cJSON_AddBoolToObject(r, "clock_drift_valid", drift->valid);
        cJSON_AddBoolToObject(r, "clock_drift_usable", drift->usable);
        cJSON_AddStringToObject(r, "clock_drift_source", drift->source);
        if (drift->measured_at_ms > 0)
            cJSON_AddNumberToObject(r, "clock_drift_measured_at_ms",
                                    (double)drift->measured_at_ms);
        if (drift->half_ms >= 0)
            cJSON_AddNumberToObject(r, "clock_drift_half_ms",
                                    (double)drift->half_ms);
        if (drift->dev_tz_off_s != INT32_MIN) {
            bool as10_local_utc0 = w->src_family && !strcmp(w->src_family, "AS10") &&
                                   (!strcmp(drift->dev_tz_rule, "UTC0") ||
                                    !strcmp(drift->dev_tz_rule, "GMT0"));
            cJSON_AddNumberToObject(r, "device_tz_offset_s",
                                    (double)drift->dev_tz_off_s);
            cJSON_AddNumberToObject(r, "device_tz_delta_ms",
                                    as10_local_utc0 ? 0.0 : (double)(shift - drift->drift_ms));
            if (drift->dev_tz_rule[0])
                cJSON_AddStringToObject(r, "device_tz_rule",
                                        drift->dev_tz_rule);
        }
        cJSON_AddStringToObject(r, "time_source",
                                drift->valid ? "ntp" : "file_import");
        cJSON_AddStringToObject(r, "import_source", w->import_src);
        cJSON_AddNumberToObject(r, "imported_at_ms", (double)time(NULL) * 1000);
        if (w->src_family && w->src_family[0])
            cJSON_AddStringToObject(r, "source_device_family", w->src_family);
        if (w->src_serial && w->src_serial[0])
            cJSON_AddStringToObject(r, "source_serial", w->src_serial);
        if (w->src_identity_verified)
            cJSON_AddBoolToObject(r, "source_identity_verified", true);
        manifest_add_drift(r, drift, drift_big, w->id, drift_filed);
        fail_step = "preserve_drift";
        if (preserve_overflowing_drift(dir, w->id, r) != ESP_OK) {
            cJSON_Delete(r);
            goto out;
        }
        manifest_enforce_cap(r);
        fail_step = "manifest_limit";
        if (!manifest_fits_reader_limit(r)) {
            cJSON_Delete(r);
            goto out;
        }
        fail_step = "write_manifest";
        char mp[448];
        snprintf(mp, sizeof(mp), "%s/%s_session.json", dir, w->id);
        esp_err_t wr = write_json_atomic(mp, r);
        cJSON_Delete(r);
        if (wr != ESP_OK) goto out;
#ifndef EDF_IMPORT_HOST
        session_graph_invalidate_day(w->day);
#endif
    }
    delete_import_marker(dir, w->id);

    w->n_flow = n_flow; w->n_press = n_press; w->n_mm = n_mm;
    w->n_sa2 = n_sa2; w->n_pld = n_pld; w->n_events = n_ev;
    ret = ESP_OK;
out:
    if (ret != ESP_OK) {
        /* leave the marker — next scan's residue cleanup removes all
         * <id>* files (manifest absent ⇒ incomplete) */
        (void)fail_step;
        ESP_LOGE(TAG, "import: session %s failed at %s", w->id, fail_step);
    }
    return ret;
}

/* ── Group discovery ────────────────────────────────────────────────── */

#define IMP_IMPORT_DIR   SD_IMPORT_DIR
#define IMP_DATALOG_DIR  SD_IMPORT_DIR "/DATALOG"
#define IMP_MAX_DAYS     64

typedef struct {
    char        src_dir[300];       /* import-side dir holding the files */
    char        key[9];             /* sort key — always an 8-char day label */
    bool        is_flat;            /* files lived directly under IMPORT/ */
    bool        has_part;           /* .part/.tmp present → still transferring */
    bool        future_part;        /* future timestamp needs monotonic observation */
    uint64_t    future_part_signature;
    bool        capacity_exceeded;  /* all candidates must be visible together */
    char        drift_path[320];    /* _bridge_drift.json, "" when absent */
    time_t      dir_mtime;          /* src_dir mtime at scan — pre-commit re-check */
    int         n_files;
    imp_file_t  files[IMP_MAX_FILES];
} imp_group_t;

static unsigned char group_kind(const imp_group_t *g)
{
    if (g->is_flat) return 2;
    return strncmp(g->src_dir, IMP_DATALOG_DIR, strlen(IMP_DATALOG_DIR)) == 0 ? 1 : 0;
}

static bool group_skipped(const edf_import_ctx_t *ctx, const char *day, unsigned char kind)
{
    for (int i = 0; i < ctx->n_skipped; i++)
        if (ctx->skipped[i].kind == kind && !strcmp(ctx->skipped[i].day, day))
            return true;
    return false;
}

static void skip_group(edf_import_ctx_t *ctx, const imp_group_t *g)
{
    unsigned char kind = group_kind(g);
    if (group_skipped(ctx, g->key, kind)) return;
    if (ctx->n_skipped == IMP_MAX_SKIPPED_GROUPS) {
        ctx->skip_full = true;
        return;
    }
    memcpy(ctx->skipped[ctx->n_skipped].day, g->key, sizeof(g->key));
    ctx->skipped[ctx->n_skipped++].kind = kind;
}

/* ── Persistent no-change markers ─────────────────────────────────────
 * A group whose evaluation leaves only staged/rejected sources gets a
 * .import_state file recording a signature of the surviving file set and
 * the evidence epoch it was evaluated under.  While neither changes the
 * group is skipped entirely — staged sources keep waiting for evidence
 * instead of being re-clustered and re-evaluated on every pass.
 *
 * The evidence epoch is a counter in IMPORT/.import_epoch bumped whenever
 * an import unit commits durable progress (sessions imported, sources
 * consumed, settings or spools written): association outcomes consult
 * committed manifests and STR mask intervals across days, so any durable
 * change invalidates every marker once — then groups go quiet again. */

static uint32_t s_import_epoch;
static bool     s_epoch_loaded;

static uint32_t import_epoch(void)
{
    if (!s_epoch_loaded) {
        s_epoch_loaded = true;
        cJSON *j = read_json_file(IMP_IMPORT_DIR "/.import_epoch");
        const cJSON *e = j ? cJSON_GetObjectItemCaseSensitive(j, "epoch") : NULL;
        if (cJSON_IsNumber(e) && e->valuedouble > 0 &&
            e->valuedouble < 4294967295.0)
            s_import_epoch = (uint32_t)e->valuedouble;
        cJSON_Delete(j);
        if (!s_import_epoch) s_import_epoch = 1;
    }
    return s_import_epoch;
}

static void import_epoch_bump(void)
{
    s_import_epoch = import_epoch() + 1;
    if (!s_import_epoch) s_import_epoch = 1;
    FILE *f = fopen(IMP_IMPORT_DIR "/.import_epoch", "w");
    if (f) {
        fprintf(f, "{\"epoch\":%lu}", (unsigned long)s_import_epoch);
        fclose(f);
    }
}

/* Order-independent signature over a group's surviving sources: each
 * present file contributes a hash of name|size|mtime, so renames,
 * rewrites, arrivals and deletions all change the sum.  Sources deleted
 * after a commit drop out on their own via the stat failure. */
static uint64_t group_signature(const imp_group_t *g)
{
    uint64_t sig = 0;
    for (int i = 0; i < g->n_files; i++) {
        struct stat st;
        if (stat(g->files[i].path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        const char *base = strrchr(g->files[i].path, '/');
        base = base ? base + 1 : g->files[i].path;
        char rec[360];
        int n = snprintf(rec, sizeof(rec), "%s|%lld|%lld|%lld", base,
                         (long long)st.st_size, (long long)st.st_mtime,
                         (long long)st.st_ctime);
        if (n <= 0) continue;
        if (n >= (int)sizeof(rec)) n = (int)sizeof(rec) - 1;
        uint64_t h = 1469598103934665603ULL;   /* FNV-1a 64 */
        for (int j = 0; j < n; j++) {
            h ^= (uint8_t)rec[j];
            h *= 1099511628211ULL;
        }
        sig += h;
    }
    if (g->drift_path[0]) {
        struct stat st;
        if (stat(g->drift_path, &st) == 0 && S_ISREG(st.st_mode))
            sig += 0x9e3779b97f4a7c15ULL ^ (uint64_t)st.st_size ^
                   ((uint64_t)st.st_mtime << 20);
    }
    return sig;
}

static void group_state_path(const imp_group_t *g, char *out, size_t cap)
{
    /* Flat groups share IMPORT/ — give each noon-day key its own file. */
    if (g->is_flat)
        snprintf(out, cap, "%s/.import_state_%s", g->src_dir, g->key);
    else
        snprintf(out, cap, "%s/.import_state", g->src_dir);
}

typedef enum {
    GROUP_STATE_NEW,        /* no marker, or files/evidence changed */
    GROUP_STATE_CONFIRM,    /* same set seen once — evaluate once more */
    GROUP_STATE_SKIP,       /* unchanged across a confirmed evaluation */
} group_state_t;

/* A marker only earns the skip after the same file set was already
 * evaluated twice with the same outcome: augmentation is iterative —
 * a second pass over an unchanged set can legally merge what the first
 * staged (e.g. a corrected-prefix append).  One confirmation pass bounds
 * the extra work while never freezing a mid-resolution state. */
static group_state_t group_state_check(const imp_group_t *g, uint64_t sig,
                                       int *seen_out, int *skipped_out)
{
    char path[340];
    group_state_path(g, path, sizeof(path));
    *seen_out = 0;
    *skipped_out = 0;
    cJSON *j = read_json_file(path);
    if (!j) return GROUP_STATE_NEW;
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(j, "sig");
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "epoch");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, "seen");
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(j, "skipped");
    const cJSON *mv = cJSON_GetObjectItemCaseSensitive(j, "v");
    group_state_t st = GROUP_STATE_NEW;
    /* v5: v4 cached groups wedged by multi-wave AS10 sessions in one STR
     * interval, false cross-noon wave matches, or Air10 °C units —
     * re-evaluate surviving groups once. */
    if (cJSON_IsNumber(mv) && mv->valuedouble == 5.0 &&
        cJSON_IsString(s) && s->valuestring && cJSON_IsNumber(e) &&
        cJSON_IsNumber(v) && v->valueint >= 0 &&
        (uint64_t)e->valuedouble == (uint64_t)import_epoch() &&
        strtoull(s->valuestring, NULL, 16) == sig) {
        *seen_out = v->valueint;
        if (cJSON_IsNumber(k) && k->valueint > 0)
            *skipped_out = k->valueint;
        st = v->valueint >= 2 ? GROUP_STATE_SKIP : GROUP_STATE_CONFIRM;
    }
    cJSON_Delete(j);
    return st;
}

static void group_state_write(const imp_group_t *g, int seen, int skipped)
{
    char path[340];
    group_state_path(g, path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "{\"v\":5,\"sig\":\"%llx\",\"epoch\":%lu,\"seen\":%d,\"skipped\":%d}",
            (unsigned long long)group_signature(g),
            (unsigned long)import_epoch(), seen, skipped);
    fclose(f);
}

/* Staged-outcome warnings repeat verbatim on every re-evaluation while
 * neither the surviving file set nor the evidence epoch has changed —
 * report them once per (signature, epoch) instead of once per pass.
 * Entries live for the process lifetime, the same horizon as the log
 * volume they exist to limit; a change in bytes, membership or evidence
 * re-arms the warnings immediately. */
#define IMP_WARN_MARK_MAX 8

typedef struct {
    char     key[9];
    uint64_t sig;
    uint32_t epoch;
} imp_warn_mark_t;

static imp_warn_mark_t s_warn_mark[IMP_WARN_MARK_MAX];
static int s_warn_mark_n, s_warn_mark_next;

static bool imp_staged_warn_fresh(const imp_group_t *g, uint64_t sig)
{
    uint32_t epoch = import_epoch();
    for (int i = 0; i < s_warn_mark_n; i++) {
        if (!strcmp(s_warn_mark[i].key, g->key)) {
            bool fresh = s_warn_mark[i].sig != sig ||
                         s_warn_mark[i].epoch != epoch;
            s_warn_mark[i].sig = sig;
            s_warn_mark[i].epoch = epoch;
            return fresh;
        }
    }
    int slot = s_warn_mark_n < IMP_WARN_MARK_MAX
               ? s_warn_mark_n++ : s_warn_mark_next++ % IMP_WARN_MARK_MAX;
    memcpy(s_warn_mark[slot].key, g->key, sizeof(s_warn_mark[0].key));
    s_warn_mark[slot].sig = sig;
    s_warn_mark[slot].epoch = epoch;
    return true;
}

#define imp_staged_logw(fresh, ...)                                    \
    do {                                                               \
        if (fresh) ESP_LOGW(TAG, __VA_ARGS__);                         \
        else       ESP_LOGI(TAG, __VA_ARGS__);                         \
    } while (0)

static bool name_is_dir8(const char *n)
{
    if (strlen(n) != 8) return false;
    for (int i = 0; i < 8; i++)
        if (n[i] < '0' || n[i] > '9') return false;
    return true;
}

static bool imp_recent(const char *path, int quiesce_s);
static bool imp_future_file(const char *path, uint64_t *signature);

/* Scan one directory for session EDFs + a drift sidecar. */
static void scan_group_dir(const char *dir, imp_group_t *g, int quiesce_s)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        size_t nl = strlen(nm);
        if (nl > 5 &&
            (!strcasecmp(nm + nl - 5, ".part") ||
             !strcasecmp(nm + nl - 5, ".tmp"))) {
            char part_path[640];
            int n = snprintf(part_path, sizeof(part_path), "%s/%s", dir, nm);
            if (n > 0 && (size_t)n < sizeof(part_path) &&
                imp_recent(part_path, quiesce_s))
                g->has_part = true;
            if (quiesce_s > 0 && n > 0 && (size_t)n < sizeof(part_path) &&
                imp_future_file(part_path, &g->future_part_signature))
                g->future_part = true;
            continue;
        }
        if (!strcmp(nm, IMP_DRIFT_FILE)) {
            snprintf(g->drift_path, sizeof(g->drift_path), "%s/%s", dir,
                     IMP_DRIFT_FILE);
            continue;
        }
        imp_file_t f;
        if (imp_classify(dir, nm, &f)) {
            if (g->n_files < IMP_MAX_FILES) g->files[g->n_files++] = f;
            else g->capacity_exceeded = true;
        }
    }
    closedir(d);
}

/* Enumerate pending groups; chooses the chronologically earliest viable
 * one (in-flight .part/.tmp transfers defer their group to a later call).
 * Sources: IMPORT/DATALOG/<day>/, IMPORT/<day>/, and flat IMPORT .edf
 * files (grouped by their own noon-day label).  Root files are handled by
 * the root pass, not here.  Returns true when *g was filled. */
static bool next_group(const edf_import_ctx_t *ctx, imp_group_t *g)
{
    memset(g, 0, sizeof(*g));
    if (ctx->skip_full) return false;
    bool have = false;

    /* ~65 KiB scratch group — heap (PSRAM on target), never the 14 KiB
     * worker stack. */
    imp_group_t *t = imp_calloc(1, sizeof(*t));
    if (!t) return false;

    /* Day-dir candidates: IMPORT/DATALOG/<8dig>/ and IMPORT/<8dig>/. */
    const char *bases[] = { IMP_DATALOG_DIR, IMP_IMPORT_DIR };
    for (int b = 0; b < 2; b++) {
        DIR *d = opendir(bases[b]);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (!name_is_dir8(ent->d_name)) continue;
            if (group_skipped(ctx, ent->d_name, b == 0 ? 1 : 0)) continue;
            memset(t, 0, sizeof(*t));
            snprintf(t->src_dir, sizeof(t->src_dir), "%s/%.*s",
                     bases[b], 8, ent->d_name);
            struct stat st;
            if (stat(t->src_dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            t->dir_mtime = st.st_mtime;
            memcpy(t->key, ent->d_name, 9);   /* name_is_dir8 ⇒ exactly 8 + NUL */
            scan_group_dir(t->src_dir, t, ctx->quiesce_s);
            if (t->has_part) continue;          /* transfer in flight */
            if (t->n_files == 0) {
                /* Nothing importable in here: an already-drained husk, or a
                 * folder holding only leftovers (AS10 *.crc before the
                 * sidecar fix, quarantined *.bad, a user's own files).
                 * Remove it when it is empty and SKIP it — a candidate we
                 * cannot consume must never abort the scan, or it shadows
                 * every later day forever (issue #338). */
                if (!t->is_flat && rmdir(t->src_dir) != 0)
                    ESP_LOGI(TAG, "import: %s holds no session EDFs — skipped",
                             t->src_dir);
                continue;
            }
            if (!have || strcmp(t->key, g->key) < 0) {
                memcpy(g, t, sizeof(*g));
                have = true;
            }
        }
        closedir(d);
    }
    free(t);

    /* Flat IMPORT .edf — one group per noon-day label.  A stray .part at
     * the import root means a copy is in flight → all flat groups defer. */
    {
        DIR *d = opendir(IMP_IMPORT_DIR);
        if (d) {
            bool blocked = false;
            bool future_part = false;
            uint64_t future_part_signature = 0;
            char flat_key[9] = "";
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                const char *nm = ent->d_name;
                size_t nl = strlen(nm);
                if (nl > 5 &&
                    (!strcasecmp(nm + nl - 5, ".part") ||
                     !strcasecmp(nm + nl - 5, ".tmp"))) {
                    char part_path[640];
                    int n = snprintf(part_path, sizeof(part_path), "%s/%s",
                                     IMP_IMPORT_DIR, nm);
                    if (n > 0 && (size_t)n < sizeof(part_path) &&
                        imp_recent(part_path, ctx->quiesce_s))
                        blocked = true;
                    if (ctx->quiesce_s > 0 && n > 0 && (size_t)n < sizeof(part_path) &&
                        imp_future_file(part_path, &future_part_signature))
                        future_part = true;
                }
                imp_file_t f;
                if (!imp_classify(IMP_IMPORT_DIR, nm, &f)) continue;
                char nd[9];
                imp_noon_day_local(f.ts_dev_ms, nd, sizeof(nd));
                if (group_skipped(ctx, nd, 2)) continue;
                if (!flat_key[0] || strcmp(nd, flat_key) < 0)
                    memcpy(flat_key, nd, sizeof(flat_key));   /* nd is 8 + NUL */
            }
            if (flat_key[0] && !blocked &&
                (!have || strcmp(flat_key, g->key) < 0)) {
                /* The flat noon-day group wins only when strictly earlier
                 * than the best dir group — clear *g first so a previously
                 * selected dir group's files don't leak into it. */
                memset(g, 0, sizeof(*g));
                have = true;
                g->is_flat = true;
                g->future_part = future_part;
                g->future_part_signature = future_part_signature;
                memcpy(g->key, flat_key, sizeof(g->key));
                snprintf(g->src_dir, sizeof(g->src_dir), "%s",
                         IMP_IMPORT_DIR);
                {
                    struct stat dst0;
                    if (stat(g->src_dir, &dst0) == 0)
                        g->dir_mtime = dst0.st_mtime;
                }
                rewinddir(d);
                while ((ent = readdir(d)) != NULL) {
                    imp_file_t f;
                    if (!imp_classify(IMP_IMPORT_DIR, ent->d_name, &f))
                        continue;
                    char nd[9];
                    imp_noon_day_local(f.ts_dev_ms, nd, sizeof(nd));
                    if (!strcmp(nd, flat_key)) {
                        if (g->n_files < IMP_MAX_FILES) g->files[g->n_files++] = f;
                        else g->capacity_exceeded = true;
                    }
                }
                /* root-level drift sidecar, if present */
                char dp[320];
                snprintf(dp, sizeof(dp), "%s/%s",
                         IMP_IMPORT_DIR, IMP_DRIFT_FILE);
                struct stat st;
                if (stat(dp, &st) == 0)
                    snprintf(g->drift_path, sizeof(g->drift_path),
                             "%s", dp);
            }
            closedir(d);
        }
    }

    return have;
}

/* ── Root-files pass: ident + settings + STR → spools ───────────────── */

static bool root_files_pending(void)
{
    static const char *const paths[] = {
        IMP_IMPORT_DIR "/STR.edf",
        IMP_IMPORT_DIR "/Identification.json",
        IMP_IMPORT_DIR "/Identification.tgt",
        IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        struct stat st;
        if (stat(paths[i], &st) == 0) return true;
    }
    return false;
}

/* Resolve identification: IMPORT/Identification.json →
 * IMPORT/Identification.tgt → NULL (session-level fallback uses the EDF
 * recording_id instead, resolved inside commit_session). */
static void resolve_ident(edf_import_ctx_t *ctx)
{
    cJSON *j = read_json_file(IMP_IMPORT_DIR "/Identification.json");
    if (j) {
        ctx->ident = ident_from_ident_json(j);
        cJSON_Delete(j);
        if (ctx->ident) {
            const cJSON *mid = cJSON_GetObjectItem(ctx->ident, "PlatformIdentifier");
            if (cJSON_IsNumber(mid))
                snprintf(ctx->src_family, sizeof(ctx->src_family), "%s",
                         mid->valueint >= 40 ? "AS11" : "AS10");
            const cJSON *s = cJSON_GetObjectItem(ctx->ident, "SerialNumber");
            if (s && cJSON_IsString(s))
                snprintf(ctx->src_serial, sizeof(ctx->src_serial),
                         "%s", s->valuestring);
            return;
        }
    }
    ctx->ident = ident_from_tgt(IMP_IMPORT_DIR "/Identification.tgt");
    if (ctx->ident) {
        snprintf(ctx->src_family, sizeof(ctx->src_family), "AS10");
        const cJSON *s = cJSON_GetObjectItem(ctx->ident, "SerialNumber");
        if (s && cJSON_IsString(s))
            snprintf(ctx->src_serial, sizeof(ctx->src_serial),
                     "%s", s->valuestring);
    }
}

/* SETTINGS/CurrentSettings.json — {"FlowGenerator":{"SettingProfiles":…}}
 * → keep the inner FlowGenerator contents (or the whole doc when already
 * flat). */
static void resolve_settings(edf_import_ctx_t *ctx)
{
    cJSON *j = read_json_file(IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json");
    if (!j) return;
    const cJSON *fg = cJSON_GetObjectItem(j, "FlowGenerator");
    ctx->settings = cJSON_Duplicate(fg ? fg : j, true);
    cJSON_Delete(j);
}

static void retain_root_for_next_run(edf_import_ctx_t *ctx, edf_import_unit_t *u)
{
    cJSON_Delete(ctx->ident);
    cJSON_Delete(ctx->settings);
    ctx->ident = NULL;
    ctx->settings = NULL;
    ctx->src_family[0] = '\0';
    ctx->src_serial[0] = '\0';
    ctx->root_retained = true;
    u->root_retained = true;
}

static esp_err_t process_root_pass(edf_import_ctx_t *ctx, edf_import_unit_t *u)
{
    u->root_pass = true;
    /* A failed root pass retains its files and may be retried on this ctx. */
    cJSON_Delete(ctx->ident);
    cJSON_Delete(ctx->settings);
    ctx->ident = NULL;
    ctx->settings = NULL;
    ctx->src_family[0] = '\0';
    ctx->src_serial[0] = '\0';
    ctx->root_retained = false;
    resolve_ident(ctx);
    resolve_settings(ctx);

    struct stat st;
    bool have_ident_source = stat(IMP_IMPORT_DIR "/Identification.json", &st) == 0 ||
                             stat(IMP_IMPORT_DIR "/Identification.tgt", &st) == 0;
    bool have_settings_source = stat(IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json", &st) == 0;
    bool ident_source_valid = ctx->ident && ctx->src_serial[0] &&
                              settings_provenance_family(ctx->ident) != SETTINGS_FAMILY_UNKNOWN;
    if (stat(IMP_IMPORT_DIR "/STR.edf", &st) == 0) {
        esp_err_t stored = retain_native_str(IMP_IMPORT_DIR "/STR.edf");
        if (stored != ESP_OK) {
            ESP_LOGW(TAG, "import: source store unavailable (error %d); "
                     "processing STR but retaining staged source", (int)stored);
        }
        int settings_before = u->settings_written;
        str_import_result_t result = import_str_edf(IMP_IMPORT_DIR "/STR.edf", ctx, u);
        /* Settings for nights that may already be uploaded: let Project S
         * look again (late settings are sent as a new revision). */
#ifndef EDF_IMPORT_HOST
        if (u->settings_written != settings_before) projects_settings_changed();
#endif
        if (result == STR_IMPORT_RETAIN || result == STR_IMPORT_RETRY) {
            ESP_LOGW(TAG, "import: STR retained for retry");
            retain_root_for_next_run(ctx, u);
            return ESP_OK;
        }
        if (result == STR_IMPORT_PARTIAL || stored != ESP_OK) {
            /* Valid days were written above.  Keep the source files and the
             * resolved identity/settings in memory so the same ctx can still
             * import independent day groups; never clear identity here. */
            /* Retained STR is re-evaluated hourly — report once per
             * outcome change, not once per pass. */
            static int s_last_str_outcome[2] = { -1, -1 };
            if (u->settings_written != s_last_str_outcome[0] ||
                u->spools_written != s_last_str_outcome[1]) {
                s_last_str_outcome[0] = u->settings_written;
                s_last_str_outcome[1] = u->spools_written;
                ESP_LOGW(TAG, "import: STR source retained (%d new settings, %d new spools)",
                         u->settings_written, u->spools_written);
            }
            if (result == STR_IMPORT_PARTIAL) {
                /* Ambiguous days stay resolvable: the staged STR keeps its
                 * canonical name so a later pass can extract their intervals
                 * once the conflict clears.  But the file was already
                 * evaluated — marking it lets the sync layer supersede it
                 * with a fresher bridge copy instead of deferring on staged
                 * input forever (which would deadlock the channel that
                 * carries the resolving evidence). */
                mark_root_evaluated(IMP_IMPORT_DIR "/STR.edf");
                mark_root_evaluated(IMP_IMPORT_DIR "/Identification.json");
                mark_root_evaluated(IMP_IMPORT_DIR "/Identification.tgt");
                mark_root_evaluated(IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json");
            }
            ctx->root_retained = true;
            u->root_retained = true;
            return ESP_OK;
        }
    }
    const cJSON *root_serial = cJSON_GetObjectItemCaseSensitive(ctx->ident, "SerialNumber");
    if ((have_ident_source && !ident_source_valid) ||
        (have_settings_source &&
        (!ctx->settings || !ctx->ident || !ctx->src_serial[0] ||
         !cJSON_IsString(root_serial) || !root_serial->valuestring ||
         strcmp(root_serial->valuestring, ctx->src_serial) != 0 ||
         settings_provenance_family(ctx->ident) == SETTINGS_FAMILY_UNKNOWN))) {
        ESP_LOGW(TAG, "import: settings source identity is unknown; retaining root files");
        retain_root_for_next_run(ctx, u);
        return ESP_OK;
    }

    /* Resolved ident/settings become the device_metadata.json snapshot
     * so sessions lacking sidecars still export correctly. */
    metadata_result_t metadata = write_device_metadata(ctx);
    if (metadata == METADATA_RETRY ||
        (metadata == METADATA_RETAIN && (have_ident_source || have_settings_source))) {
        ESP_LOGW(TAG, "import: root metadata not committed; retaining source files");
        retain_root_for_next_run(ctx, u);
        return ESP_OK;
    }

    /* Consume the sources — after this point the resolved trees live in
     * ctx and per-session sidecars; EDF recording_id remains as a
     * fallback for days imported in later runs. */
    mark_root_processed(IMP_IMPORT_DIR "/STR.edf", "str-v1");
    mark_root_processed(IMP_IMPORT_DIR "/Identification.json", "ident-json-v1");
    mark_root_processed(IMP_IMPORT_DIR "/Identification.tgt", "ident-tgt-v1");
    mark_root_processed(IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json", "current-settings-v1");
    unlink(IMP_IMPORT_DIR "/STR.edf");
    unlink(IMP_IMPORT_DIR "/Identification.json");
    unlink(IMP_IMPORT_DIR "/Identification.tgt");
    unlink(IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json");
    unlink(IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.crc");
    rmdir(IMP_IMPORT_DIR "/SETTINGS");   /* only succeeds when empty */
    return ESP_OK;
}

/* ── Synthesized spool for days with no STR coverage ────────────────── */

/* Percentile helper over a fixed-bin histogram. */
static int32_t hist_pct(const uint32_t *hist, int bins, int32_t lo,
                        int32_t step_milli, uint32_t total, int pct)
{
    if (!total) return -1;
    uint32_t want = (uint32_t)(((uint64_t)total * pct) / 100);
    if (!want) want = 1;
    uint32_t acc = 0;
    for (int i = 0; i < bins; i++) {
        acc += hist[i];
        if (acc >= want) return lo + (int32_t)((int64_t)i * step_milli / 1000);
    }
    return lo + (int32_t)((int64_t)(bins - 1) * step_milli / 1000);
}

static void scan_day_event_line(const char *line, int *cnt_oai, int *cnt_cai,
                                int *cnt_uai, int *cnt_hyp, int *cnt_rera,
                                int64_t *csr_t0, int64_t *csr_min)
{
    if (strstr(line, "\"ObstructiveApneaEnd\"")) (*cnt_oai)++;
    else if (strstr(line, "\"CentralApneaEnd\"")) (*cnt_cai)++;
    else if (strstr(line, "\"ApneaEnd\"")) (*cnt_uai)++;
    else if (strstr(line, "\"HypopneaEnd\"")) (*cnt_hyp)++;
    else if (strstr(line, "\"ReraEnd\"")) (*cnt_rera)++;
    else if (strstr(line, "\"CsrStart\"")) {
        const char *rt = strstr(line, "\"reportTime\":\"");
        if (rt) *csr_t0 = as11_time_parse_iso8601_ms(rt + 14);
    } else if (strstr(line, "\"CsrEnd\"") && *csr_t0 >= 0) {
        const char *rt = strstr(line, "\"reportTime\":\"");
        if (rt) {
            int64_t t = as11_time_parse_iso8601_ms(rt + 14);
            if (t > *csr_t0) *csr_min += (t - *csr_t0) / 60000;
        }
        *csr_t0 = -1;
    }
}

static void scan_day_hist_file(const char *dir, const char *nm, bool pass_b,
                               int32_t lo[6], int32_t hi[6], uint32_t cnt[6],
                               uint32_t (*hist)[2048])
{
    size_t nl = strlen(nm);
    bool is_ov  = nl > 13 && !strcmp(nm + nl - 13, "_overview.snt");
    bool is_pld = nl > 8  && !strcmp(nm + nl - 8,  "_pld.snt");
    bool is_sa2 = nl > 8  && !strcmp(nm + nl - 8,  "_sa2.snt");
    if (!is_ov && !is_pld && !is_sa2) return;

    char fp[600];
    if (!is_ov) {
        snprintf(fp, sizeof(fp), "%s/%.*s_overview.snt", dir, (int)(nl - 8), nm);
        struct stat st;
        if (stat(fp, &st) == 0) return;
    }

    if (snprintf(fp, sizeof(fp), "%s/%s", dir, nm) >= (int)sizeof(fp)) return;
    if (is_ov || snt4_file_is_gzip(fp)) {
        static const char *const k_pld_want[5] = {
            "mask_press", "leak", "resp_rate", "tid_vol", "min_vent"
        };
        static const char *const k_sa2_want[1] = { "spo2" };
        snt4_reader_t *r = snt4_reader_open(fp);
        if (!r) return;
        uint32_t cap = 512;
        int16_t *buf = imp_malloc(5u * cap * sizeof(int16_t));
        if (!buf) { snt4_reader_close(r); return; }
        snt4_record_t rec;
        while (snt4_reader_next(r, &rec) > 0) {
            if (rec.type != SNT4_REC_DATA_BLOCK || !rec.stream || rec.block.n_samples == 0)
                continue;
            bool pld_blk = strcmp(rec.stream->stream_type, "cpap.pld") == 0;
            bool sa2_blk = strcmp(rec.stream->stream_type, "cpap.sa2") == 0;
            if (!pld_blk && !sa2_blk) continue;
            if (rec.block.n_samples > cap) {
                int16_t *nb = imp_realloc(buf, 5u * rec.block.n_samples * sizeof(int16_t));
                if (!nb) break;
                buf = nb;
                cap = rec.block.n_samples;
            }
            if (pld_blk) {
                void *ptrs[5];
                for (int c = 0; c < 5; c++) ptrs[c] = buf + (size_t)c * cap;
                if (snt4_reader_decode_channels(&rec, k_pld_want, ptrs, 5) == 0) {
                    for (uint32_t i = 0; i < rec.block.n_samples; i++) {
                        for (int c = 0; c < 5; c++) {
                            int32_t v = ((const int16_t *)ptrs[c])[i];
                            if (v == SNT_MISSING) continue;
                            if (!pass_b) {
                                if (!cnt[c] || v < lo[c]) lo[c] = v;
                                if (!cnt[c] || v > hi[c]) hi[c] = v;
                                cnt[c]++;
                            } else if (cnt[c] && hi[c] > lo[c]) {
                                int b = (int)(((int64_t)(v - lo[c]) * 2047) / (hi[c] - lo[c]));
                                if (b < 0) b = 0;
                                if (b > 2047) b = 2047;
                                hist[c][b]++;
                            }
                        }
                    }
                }
            } else {
                void *ptrs[1] = { buf };
                if (snt4_reader_decode_channels(&rec, k_sa2_want, ptrs, 1) == 0) {
                    for (uint32_t i = 0; i < rec.block.n_samples; i++) {
                        int32_t v = buf[i];
                        if (v == SNT_MISSING) continue;
                        if (!pass_b) {
                            if (!cnt[5] || v < lo[5]) lo[5] = v;
                            if (!cnt[5] || v > hi[5]) hi[5] = v;
                            cnt[5]++;
                        } else if (cnt[5] && hi[5] > lo[5]) {
                            int b = (int)(((int64_t)(v - lo[5]) * 2047) / (hi[5] - lo[5]));
                            if (b < 0) b = 0;
                            if (b > 2047) b = 2047;
                            hist[5][b]++;
                        }
                    }
                }
            }
        }
        free(buf);
        snt4_reader_close(r);
        return;
    }

    static const int PC_CH[6] = { 0, 3, 4, 5, 6, -2 };  /* -2 → sa2 ch1 */
    FILE *f = fopen(fp, "rb");
    if (!f) return;
    snt_header_t h;
    if (fread(&h, 1, sizeof(h), f) != sizeof(h) ||
        h.magic != SNT_MAGIC || h.n_channels == 0) { fclose(f); return; }
    int16_t *buf = imp_malloc(512u * sizeof(int16_t));
    if (!buf) { fclose(f); return; }
    size_t nf;
    while ((nf = fread(buf, (size_t)h.n_channels * 2, 512 / h.n_channels, f)) > 0) {
        for (size_t i = 0; i < nf; i++) {
            const int16_t *fr = buf + i * h.n_channels;
            for (int c = 0; c < 6; c++) {
                int ch = PC_CH[c];
                if (is_sa2 != (ch == -2)) continue;
                if (ch == -2) ch = 1;
                if (ch >= (int)h.n_channels) continue;
                int32_t v = fr[ch];
                if (v == SNT_MISSING) continue;
                if (!pass_b) {
                    if (!cnt[c] || v < lo[c]) lo[c] = v;
                    if (!cnt[c] || v > hi[c]) hi[c] = v;
                    cnt[c]++;
                } else if (cnt[c] && hi[c] > lo[c]) {
                    int b = (int)(((int64_t)(v - lo[c]) * 2047) / (hi[c] - lo[c]));
                    if (b < 0) b = 0;
                    if (b > 2047) b = 2047;
                    hist[c][b]++;
                }
            }
        }
    }
    free(buf);
    fclose(f);
}

/* Build a spool day record from the imported sessions of streams/<day>. */
static esp_err_t synthesize_day_spool(const char *day, bool *out_wrote)
{
    if (out_wrote) *out_wrote = false;
    char spool_path[300];
    snprintf(spool_path, sizeof(spool_path), "%s/%s.spool", SD_SUMMARIES_DIR, day);
    char backup[700];
    if (imp_recover_replace(spool_path, backup, sizeof(backup)) != 0)
        return ESP_FAIL;
    struct stat st;
    if (stat(spool_path, &st) == 0) {
        if (!import_spool_is_synthetic(spool_path)) return ESP_OK;
        snprintf(spool_path, sizeof(spool_path), "%s/%s.imported.spool",
                 SD_SUMMARIES_DIR, day);
        if (imp_recover_replace(spool_path, backup, sizeof(backup)) != 0)
            return ESP_FAIL;
    } else if (errno != ENOENT) return ESP_FAIL;

    char dir[300];
    snprintf(dir, sizeof(dir), "%s/%s", SD_STREAMS_DIR, day);
    DIR *d = opendir(dir);
    if (!d) return ESP_ERR_NOT_FOUND;

    /* ~4.5 KiB spool record — heap (PSRAM on target), never the stack. */
    str_day_t *sd = imp_calloc(1, sizeof(*sd));
    if (!sd) { closedir(d); return ESP_ERR_NO_MEM; }

    /* Pass 1: session windows + event counts */
    int n_sess = 0;
    int64_t dur_min_total = 0;
    int cnt_oai = 0, cnt_cai = 0, cnt_uai = 0, cnt_hyp = 0, cnt_rera = 0;
    int64_t csr_min = 0;
    sd->day_number = -1;
    for (int k = 0; k < 20; k++) sd->mask_on[k] = sd->mask_off[k] = -1;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        size_t nl = strlen(nm);
        if (nl < 14 || strcmp(nm + nl - 13, "_session.json")) continue;
        char mp[600];
        snprintf(mp, sizeof(mp), "%s/%s", dir, nm);
        cJSON *m = read_json_file(mp);
        if (!m) continue;
        int64_t s = 0, e = 0, drift = 0, off = 0;
        json_i64(m, "start_epoch_ms", &s);
        json_i64(m, "end_epoch_ms", &e);
        json_i64(m, "clock_drift_ms", &drift);
        json_i64(m, "waveform_offset_ms", &off);
        cJSON_Delete(m);
        /* Every completed session in the day counts — live or imported —
         * so mixed days still get correct SessionModeEntries. */
        if (!s || e <= s) continue;

        int64_t wav_dev = s - drift + off;
        int64_t dur_min = (e - s - off) / 60000;
        if (dur_min < 0) dur_min = 0;
        if (n_sess < 20) {
            sd->mask_on[n_sess]  = (wav_dev - (as11_time_local_noon_epoch(day) * 1000)) / 60000;
            sd->mask_off[n_sess] = sd->mask_on[n_sess] + dur_min;
            sd->n_pairs++;
        }
        dur_min_total += dur_min;
        n_sess++;

        /* events → indices */
        char ovp[360];
        snprintf(ovp, sizeof(ovp), "%s/%.*s_overview.snt", dir, (int)(nl - 13), nm);
        if (snt4_file_is_gzip(ovp)) {
            snt4_reader_t *r4 = snt4_reader_open(ovp);
            if (r4) {
                char *line = imp_malloc(640);
                snt4_record_t rec;
                int64_t csr_t0 = -1;
                while (line && snt4_reader_next(r4, &rec) > 0) {
                    if (rec.type != SNT4_REC_EVENT_BLOCK || !rec.payload || rec.payload_len == 0)
                        continue;
                    const char *p = (const char *)rec.payload;
                    const char *end = p + rec.payload_len;
                    while (p < end) {
                        const char *nl_p = memchr(p, '\n', (size_t)(end - p));
                        size_t llen = nl_p ? (size_t)(nl_p - p) : (size_t)(end - p);
                        if (llen > 0 && llen < 640) {
                            memcpy(line, p, llen);
                            line[llen] = '\0';
                            scan_day_event_line(line, &cnt_oai, &cnt_cai, &cnt_uai,
                                                &cnt_hyp, &cnt_rera, &csr_t0, &csr_min);
                        }
                        p = nl_p ? (nl_p + 1) : end;
                    }
                }
                free(line);
                snt4_reader_close(r4);
            }
        } else {
            char ep[360];
            snprintf(ep, sizeof(ep), "%s/%.*s_events.snt", dir, (int)(nl - 13), nm);
            FILE *ef = fopen(ep, "r");
            if (ef) {
                char *line = imp_malloc(640);
                int64_t csr_t0 = -1;
                while (line && fgets(line, 640, ef)) {
                    scan_day_event_line(line, &cnt_oai, &cnt_cai, &cnt_uai,
                                        &cnt_hyp, &cnt_rera, &csr_t0, &csr_min);
                }
                free(line);
                fclose(ef);
            }
        }
    }

    if (n_sess == 0) { closedir(d); free(sd); return ESP_ERR_NOT_FOUND; }
    closedir(d);

    /* readdir() order is arbitrary — SessionModeEntries must be
     * chronological (insertion sort; n_pairs <= 20). */
    for (int a = 1; a < sd->n_pairs; a++) {
        int64_t on = sd->mask_on[a], off = sd->mask_off[a];
        int b = a - 1;
        while (b >= 0 && sd->mask_on[b] > on) {
            sd->mask_on[b + 1] = sd->mask_on[b];
            sd->mask_off[b + 1] = sd->mask_off[b];
            b--;
        }
        sd->mask_on[b + 1] = on;
        sd->mask_off[b + 1] = off;
    }

    sd->duration_min = (int)dur_min_total;
    double hours = dur_min_total / 60.0;
    int ai = cnt_oai + cnt_cai + cnt_uai;
    int ahi = ai + cnt_hyp;
    #define IDX10(c) (hours > 0 ? (int64_t)llround((double)(c) * 10.0 / hours) : 0)
    sd->has_scalar[SF_AHI] = true; sd->scalars[SF_AHI] = IDX10(ahi);
    sd->has_scalar[SF_AI]  = true; sd->scalars[SF_AI]  = IDX10(ai);
    sd->has_scalar[SF_HI]  = true; sd->scalars[SF_HI]  = IDX10(cnt_hyp);
    sd->has_scalar[SF_OAI] = true; sd->scalars[SF_OAI] = IDX10(cnt_oai);
    sd->has_scalar[SF_CAI] = true; sd->scalars[SF_CAI] = IDX10(cnt_cai);
    sd->has_scalar[SF_UAI] = true; sd->scalars[SF_UAI] = IDX10(cnt_uai);
    sd->has_scalar[SF_RIN] = true; sd->scalars[SF_RIN] = IDX10(cnt_rera);
    if (csr_min > 0) {
        sd->has_scalar[SF_CSR] = true; sd->scalars[SF_CSR] = csr_min;
    }
    #undef IDX10

    /* Pass 2: PLD + SpO2 percentiles via bounded histograms.
     * channels: 0 MaskPress, 3 Leak, 4 RespRate, 5 TidVol, 6 MinVent →
     * fields 21/14/25/22/23; sa2 ch1 SpO2 → field 28.
     * Pass A streams each file for [min,max,count]; pass B bins over that
     * range (≤2048 bins/channel).  Raw spool values are phys×100 — the
     * same units the .snt stores, so no rescaling is needed. */
    static const int PC_FD[6] = {
        SF_MEAN_MASK_PRESS, SF_LEAK, SF_RESP_RATE, SF_TIDAL_VOL,
        SF_MIN_VENT, SF_SPO2
    };
    int32_t lo[6] = {0}, hi[6] = {0};
    uint32_t cnt[6] = {0};
    uint32_t (*hist)[2048] = NULL;

    /* scan A: ranges */
    d = opendir(dir);
    while (d && (ent = readdir(d)) != NULL) {
        scan_day_hist_file(dir, ent->d_name, false, lo, hi, cnt, NULL);
    }
    if (d) closedir(d);

    hist = imp_calloc(6 * 2048, sizeof(uint32_t));
    if (hist) {
        /* scan B: fill bins */
        d = opendir(dir);
        while (d && (ent = readdir(d)) != NULL) {
            scan_day_hist_file(dir, ent->d_name, true, lo, hi, cnt, hist);
        }
        if (d) closedir(d);

        for (int c = 0; c < 6; c++) {
            if (!cnt[c]) continue;
            int32_t span = hi[c] - lo[c];
            int32_t step_milli = (int32_t)(((int64_t)span * 1000) / 2047);
            int p50 = hist_pct(hist[c], 2048, lo[c], step_milli, cnt[c], 50);
            int p70 = hist_pct(hist[c], 2048, lo[c], step_milli, cnt[c], 70);
            int p95 = hist_pct(hist[c], 2048, lo[c], step_milli, cnt[c], 95);
            int f = PC_FD[c];
            sd->metrics[f].v[2] = p50; sd->metrics[f].has[2] = true;
            if (f == SF_LEAK) { sd->metrics[f].v[3] = p70; sd->metrics[f].has[3] = true; }
            sd->metrics[f].v[f == SF_LEAK ? 4 : 3] = p95;
            sd->metrics[f].has[f == SF_LEAK ? 4 : 3] = true;
            sd->metrics[f].v[f == SF_LEAK ? 5 : 4] = hi[c];
            sd->metrics[f].has[f == SF_LEAK ? 5 : 4] = true;
        }
        free(hist);
    }

    int64_t noon_ms = as11_time_local_noon_epoch(day) * 1000;
    if (noon_ms <= 0) noon_ms = 0;
    pbuf_t b = {0};
    encode_spool_day(&b, sd, noon_ms, noon_ms + 86400000LL);
    pbuf_put(&b, (const uint8_t *)IMPORT_SPOOL_MARKER, IMPORT_SPOOL_MARKER_LEN);
    free(sd);
    esp_err_t ret = b.ovf ? ESP_ERR_NO_MEM : ESP_OK;
    if (ret == ESP_OK) {
        mkdir(SD_SESSIONS_DIR, 0775);
        mkdir(SD_SUMMARIES_DIR, 0775);
        char tmp[340];
        snprintf(tmp, sizeof(tmp), "%s.part", spool_path);
        FILE *f = fopen(tmp, "wb");
        if (!f) ret = ESP_FAIL;
        else {
            if (fwrite(b.buf, 1, b.len, f) != b.len) ret = (fclose(f), ESP_FAIL);
            else ret = imp_flush_close(f, tmp);
            if (ret == ESP_OK && imp_rename_replace(tmp, spool_path) != 0)
                ret = ESP_FAIL;
            if (ret != ESP_OK) unlink(tmp);
        }
        if (ret == ESP_OK) {
            if (out_wrote) *out_wrote = true;
            ESP_LOGI(TAG, "import: synthesized %s (%d sessions)",
                     spool_path, n_sess);
        }
    }
    free(b.buf);
    return ret;
}

/* ── Per-group processing ───────────────────────────────────────────── */

/* ResMed AS10 cards write a <name>.crc checksum beside every EDF in a
 * DATALOG day folder (AS11 cards do not).  It covers the file we are about
 * to consume, so it goes with it — otherwise the day dir can never become
 * empty and its husk shadows every later day (issue #338). */
static void delete_sidecar_crc(const char *edf_path)
{
    char crc[400];
    size_t n = strlen(edf_path);
    /* AS10 replaces the extension (<name>.edf → <name>.crc); a few tools
     * append instead (<name>.edf.crc) — try both. */
    if (n > 4 && !strcasecmp(edf_path + n - 4, ".edf")) {
        snprintf(crc, sizeof(crc), "%.*s.crc", (int)(n - 4), edf_path);
        unlink(crc);
    }
    snprintf(crc, sizeof(crc), "%s.crc", edf_path);
    unlink(crc);                 /* ENOENT is the normal AS11 case */
}

static void delete_source(const imp_file_t *f)
{
    if (unlink(f->path) == 0) {
        delete_sidecar_crc(f->path);
        return;
    }
    ESP_LOGW(TAG, "import: cannot delete %s: %s", f->path, strerror(errno));
}

/* Never overwrite an earlier rejected file: it may contain different data. */
static bool quarantine_source(const char *path)
{
    char bad[340];
    for (int i = 0; i < 1000; i++) {
        int n = i ? snprintf(bad, sizeof(bad), "%s.bad.%d", path, i)
                  : snprintf(bad, sizeof(bad), "%s.bad", path);
        if (n < 0 || (size_t)n >= sizeof(bad)) return false;
        struct stat st;
        if (stat(bad, &st) == 0) continue;
        if (errno != ENOENT) return false;
        if (rename(path, bad) == 0) return true;
        if (errno != EEXIST) return false;
    }
    return false;
}

static bool directory_has_session_edfs(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return true;
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(d)) != NULL) {
        imp_file_t file;
        if (imp_classify(dir, ent->d_name, &file)) { found = true; break; }
    }
    closedir(d);
    return found;
}

/* Only deterministic input defects are quarantined. Storage or allocation
 * failures keep the original name for retry in a later scan. */
static esp_err_t inspect_session_source(const imp_file_t *file)
{
    imp_edf_t *e = imp_malloc(sizeof(*e));
    if (!e) return ESP_ERR_NO_MEM;
    esp_err_t result = imp_edf_open(e, file->path);
    if (result == ESP_OK && e->incomplete)
        result = ESP_ERR_NOT_FINISHED; /* a still-growing or torn source
                                        * remains staged — distinguishable
                                        * from a true defect */
    if (result == ESP_OK) {
        bool usable = true;
        if (file->kind == K_BRP) {
            int flow = imp_sig_find(e, "Flow");
            if (flow < 0) flow = imp_sig_find(e, "BlowFlow");
            int press = imp_sig_find(e, "Press");
            if (press < 0) press = imp_sig_find(e, "MaskPress");
            usable = flow >= 0 && (press < 0 || e->sigs[press].spr >= e->sigs[flow].spr);
        } else if (file->kind == K_PLD) {
            usable = imp_sig_find(e, "MaskPress") >= 0 || imp_sig_find(e, "Press") >= 0;
        } else if (file->kind == K_SA2) {
            int pulse = imp_sig_find(e, "Pulse"), spo2 = imp_sig_find(e, "SpO2");
            usable = (pulse >= 0 || spo2 >= 0) &&
                     (pulse < 0 || spo2 < 0 || e->sigs[spo2].spr >= e->sigs[pulse].spr);
        } else if (file->kind == K_EVE || file->kind == K_CSL) {
            usable = false;
            for (int i = 0; i < e->n_sigs; i++)
                if (e->sigs[i].is_annot || e->sigs[i].spr > 1) { usable = true; break; }
        }
        if (!usable) result = ESP_ERR_INVALID_SIZE;
    }
    free(e);
    return result;
}

/* A root Identification file alone does not prove which machine produced
 * every EDF in a session. Require agreement across the recording headers. */
static cJSON *cluster_verified_ident(const imp_cluster_t *cl)
{
    const imp_file_t *files[] = { cl->brp, cl->pld, cl->sa2, cl->eve, cl->csl };
    cJSON *first = NULL;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (!files[i]) continue;
        imp_edf_t *e = imp_malloc(sizeof(*e));
        cJSON *ident = NULL;
        /* AS10 EVE/CSL headers commonly lag their filename by 1-2 s (and can
         * reach 3+ s under SD stalls); allow IMP_HDR_SKEW_MS while still
         * rejecting mismatched or renamed EDFs. */
        if (e && imp_edf_open(e, files[i]->path) == ESP_OK &&
            e->ts_dev_ms >= 0 &&
            llabs(e->ts_dev_ms - files[i]->ts_dev_ms) <= IMP_HDR_SKEW_MS)
            ident = ident_from_rec_id(e->rec_id);
        free(e);
        const cJSON *sn = cJSON_GetObjectItemCaseSensitive(ident, "SerialNumber");
        const cJSON *old = cJSON_GetObjectItemCaseSensitive(first, "SerialNumber");
        int family = settings_provenance_family(ident);
        if (!cJSON_IsString(sn) || !sn->valuestring || !sn->valuestring[0] ||
            family == SETTINGS_FAMILY_UNKNOWN ||
            (first && (!cJSON_IsString(old) || strcmp(old->valuestring, sn->valuestring) ||
                       settings_provenance_family(first) != family))) {
            cJSON_Delete(ident);
            cJSON_Delete(first);
            return NULL;
        }
        if (!first) first = ident;
        else cJSON_Delete(ident);
    }
    return first;
}

typedef struct {
    uint8_t decision[IMP_MAX_SESSIONS][IMP_MAX_SESSIONS];
    uint8_t claims[IMP_MAX_SESSIONS];
    bool pending[IMP_MAX_SESSIONS];
    bool merged[IMP_MAX_SESSIONS];
    bool retain_raw[IMP_MAX_SESSIONS];
} imp_associations_t;

static bool assoc_is_verified_pair(imp_assoc_t d)
{
    return d == IMP_ASSOC_SAME_SOURCE ||
           d == IMP_ASSOC_NATIVE_INTERVAL ||
           d == IMP_ASSOC_HEURISTIC;
}

/* Distinguishes two separate TherapyStart events from an AS10 >2 s split
 * where one cluster holds only EVE and the other holds only CSL. */
static bool ann_kinds_overlap(const imp_cluster_t *a, const imp_cluster_t *b)
{
    return (a->eve != NULL && b->eve != NULL) ||
           (a->csl != NULL && b->csl != NULL);
}

static bool wave_kinds_overlap(const imp_cluster_t *a, const imp_cluster_t *b)
{
    return (a->brp != NULL && b->brp != NULL) ||
           (a->pld != NULL && b->pld != NULL) ||
           (a->sa2 != NULL && b->sa2 != NULL);
}

/* True iff all present annotation files in `cl` parse cleanly and carry no
 * events beyond "Recording starts" at onset 0 (aborted TherapyStart stub). */
static bool ann_cluster_is_empty(const imp_cluster_t *cl)
{
    if (!cl->eve && !cl->csl) return false;
    const imp_file_t *srcs[2] = { cl->eve, cl->csl };
    for (int p = 0; p < 2; p++) {
        if (!srcs[p]) continue;
        bool csl = (p == 1);
        imp_ev_list_t L = {0};
        esp_err_t err = collect_tal(srcs[p]->path, &L, csl);
        bool empty = (err == ESP_OK);
        for (int k = 0; empty && k < L.n; k++) {
            if (imp_event_name(L.ev[k].label, csl) != NULL ||
                L.ev[k].onset_ms > 0 || L.ev[k].dur_ms > 0)
                empty = false;
        }
        free(L.ev);
        if (!empty) return false;
    }
    return true;
}

static void apply_assoc_drops(imp_associations_t *a, int n, uint32_t *drop_mask)
{
    for (int i = 0; i < n; i++) {
        if (!drop_mask[i]) continue;
        for (int j = 0; j < n; j++) {
            if (!(drop_mask[i] & (1u << j))) continue;
            a->decision[i][j] = IMP_ASSOC_INDEPENDENT;
            a->claims[i]--;
            a->claims[j]--;
        }
        drop_mask[i] = 0;
    }
}

/* Compare the complete offered set before assigning anything. Conflicting
 * candidate ownership keeps every involved source staged. */
static void associate_clusters(imp_cluster_t *clusters, int n,
                               imp_associations_t *a)
{
    for (int i = 0; i < n; i++) {
        if (clusters[i].eve_ts < 0) continue;
        for (int j = 0; j < n; j++) {
            if (clusters[j].wav_ts < 0) continue;
            imp_cluster_t combined = clusters[i];
            combined.brp = clusters[j].brp;
            combined.pld = clusters[j].pld;
            combined.sa2 = clusters[j].sa2;
            combined.wav_ts = clusters[j].wav_ts;
            cJSON *ident = cluster_verified_ident(&combined);
            int relation = -1;
            if (ident) {
                const cJSON *serial = cJSON_GetObjectItemCaseSensitive(ident, "SerialNumber");
                imp_work_t w = {0};
                w.src_serial = serial->valuestring;
                w.src_family = settings_provenance_family_name(settings_provenance_family(ident));
                imp_noon_day_local(combined.eve_ts, w.day, sizeof(w.day));
                relation = native_mask_relation(&w, combined.eve_ts, combined.wav_ts);
            }
            bool same_stem = combined.eve_ts == combined.wav_ts;
            /* MaskOn cannot precede TherapyStart, and whole-second stems
             * cannot invert the order of two events on one clock: a wave
             * stem before an annotation stem is provably a different
             * session's wave — never a candidate. */
            int64_t gap_ms = combined.wav_ts - combined.eve_ts;
            bool candidate = (gap_ms >= 0 && gap_ms <= IMP_MATCH_MS) ||
                             relation >= 0;
            bool verified = ident != NULL;
            imp_assoc_t decision = association_policy(verified, same_stem, relation, false);
            cJSON_Delete(ident);
            /* Verified machine and MaskOn inside the one-minute window after
             * TherapyStart is the pairing the importer has always used.
             * STR silence must not stall it: the day's STR snapshot is
             * written only after the sessions it could prove, so relation -1
             * is the normal state for a same-day bridge import. */
            if (decision == IMP_ASSOC_DEFER_UNKNOWN && verified &&
                gap_ms >= 0 && gap_ms <= IMP_MATCH_MS)
                decision = IMP_ASSOC_HEURISTIC;
            if (!candidate || decision == IMP_ASSOC_INDEPENDENT) continue;
            a->decision[i][j] = (uint8_t)decision;
            a->claims[i]++;
            a->claims[j]++;
        }
    }

    uint32_t drop_mask[IMP_MAX_SESSIONS] = {0};
    int8_t empty_ann[IMP_MAX_SESSIONS];
    memset(empty_ann, -1, sizeof(empty_ann));

    /* Pass A — Forward mask-bounce interlock (<60 s, AS10 & AS11):
     * Commit 59b2726 excluded backward waves (W1 < A2), but when two sessions
     * occur back-to-back within IMP_MATCH_MS (A1 <= W1 < A2 <= W2), A1 still
     * forward-claims W2 and wedges all four clusters. On one verified machine,
     * A1 cannot leapfrog its own MaskOn W1 and a new TherapyStart A2 to own W2. */
    for (int i1 = 0; i1 < n; i1++) {
        if (clusters[i1].eve_ts < 0 || a->claims[i1] <= 1) continue;
        for (int j2 = 0; j2 < n; j2++) {
            if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i1][j2]) ||
                a->claims[j2] <= 1) continue;
            bool leapfrogs = false;
            for (int j1 = 0; j1 < n && !leapfrogs; j1++) {
                if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i1][j1]) ||
                    clusters[j1].wav_ts >= clusters[j2].wav_ts) continue;
                for (int i2 = 0; i2 < n; i2++) {
                    if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i2][j2])) continue;
                    if (clusters[j1].wav_ts < clusters[i2].eve_ts &&
                        clusters[i2].eve_ts <= clusters[j2].wav_ts &&
                        ann_kinds_overlap(&clusters[i1], &clusters[i2])) {
                        leapfrogs = true;
                        break;
                    }
                }
            }
            if (leapfrogs) drop_mask[i1] |= (1u << j2);
        }
    }
    apply_assoc_drops(a, n, drop_mask);

    /* Pass B — Superseded empty TherapyStart stub (AS11 & AS10):
     * ResMed machines sometimes write an aborted TherapyStart (EVE/CSL with
     * only "Recording starts", zero events, no waveforms) seconds before the
     * real TherapyStart + MaskOn, often in the same 1-minute STR bucket. When
     * a strictly later overlapping-kind TherapyStart A2 (A1 < A2 <= W) on the
     * same verified machine also claims W and A1 has zero events, A1 was
     * superseded before MaskOn — drop (A1, W) so A2 + W pair uniquely.
     * Event-bearing A1 stays contested to preserve arrival-order safety. */
    for (int j = 0; j < n; j++) {
        if (clusters[j].wav_ts < 0 || a->claims[j] <= 1) continue;
        for (int i1 = 0; i1 < n; i1++) {
            if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i1][j])) continue;
            bool superseded = false;
            for (int i2 = 0; i2 < n; i2++) {
                if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i2][j])) continue;
                if (clusters[i1].eve_ts < clusters[i2].eve_ts &&
                    clusters[i2].eve_ts <= clusters[j].wav_ts &&
                    ann_kinds_overlap(&clusters[i1], &clusters[i2])) {
                    superseded = true;
                    break;
                }
            }
            if (!superseded) continue;
            if (empty_ann[i1] < 0)
                empty_ann[i1] = ann_cluster_is_empty(&clusters[i1]) ? 1 : 0;
            if (empty_ann[i1] == 1)
                drop_mask[i1] |= (1u << j);
        }
    }
    apply_assoc_drops(a, n, drop_mask);

    /* Pass C — Single-annotation multi-wave split on verified machine:
     * When one annotation cluster sits in a long STR MaskOn..MaskOff interval
     * that spans multiple separate waveform clusters (e.g. an AS10 night where
     * flow split without writing a new EVE/CSL), pair the annotation cluster
     * with the unique earliest wave cluster at/after eve_ts and release later
     * full/overlapping wave clusters as standalone wave-only sessions.  Disjoint
     * >2 s splits (e.g. BRP then PLD+SAD) do not overlap in wave kinds and
     * still defer safely. */
    for (int i = 0; i < n; i++) {
        if (clusters[i].eve_ts < 0 || a->claims[i] <= 1) continue;
        int j_min = -1;
        bool tied = false;
        for (int j = 0; j < n; j++) {
            if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i][j])) continue;
            if (clusters[j].wav_ts < clusters[i].eve_ts) continue;
            if (j_min < 0 || clusters[j].wav_ts < clusters[j_min].wav_ts) {
                j_min = j;
                tied = false;
            } else if (clusters[j].wav_ts == clusters[j_min].wav_ts) {
                tied = true;
            }
        }
        if (j_min < 0 || tied || a->claims[j_min] != 1) continue;
        for (int j2 = 0; j2 < n; j2++) {
            if (j2 == j_min) continue;
            if (!assoc_is_verified_pair((imp_assoc_t)a->decision[i][j2]) ||
                a->claims[j2] != 1)
                continue;
            if (clusters[j2].wav_ts > clusters[j_min].wav_ts &&
                wave_kinds_overlap(&clusters[j_min], &clusters[j2])) {
                drop_mask[i] |= (1u << j2);
            }
        }
    }
    apply_assoc_drops(a, n, drop_mask);

    for (int i = 0; i < n; i++) {
        if (clusters[i].eve_ts < 0) continue;
        for (int j = 0; j < n; j++) {
            imp_assoc_t decision = (imp_assoc_t)a->decision[i][j];
            if (decision == IMP_ASSOC_INDEPENDENT) continue;
            if (a->claims[i] != 1 || a->claims[j] != 1 ||
                decision == IMP_ASSOC_DEFER_UNKNOWN ||
                decision == IMP_ASSOC_DEFER_CONFLICT) {
                a->pending[i] = a->pending[j] = true;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (clusters[i].eve_ts < 0 || a->pending[i]) continue;
        for (int j = 0; j < n; j++) {
            imp_assoc_t decision = (imp_assoc_t)a->decision[i][j];
            if (a->pending[j] || (decision != IMP_ASSOC_SAME_SOURCE &&
                                  decision != IMP_ASSOC_NATIVE_INTERVAL &&
                                  decision != IMP_ASSOC_HEURISTIC)) continue;
            clusters[i].brp = clusters[j].brp;
            clusters[i].pld = clusters[j].pld;
            clusters[i].sa2 = clusters[j].sa2;
            clusters[i].wav_ts = clusters[j].wav_ts;
            a->merged[j] = true;
            a->retain_raw[i] = clusters[i].eve_ts != clusters[i].wav_ts;
            break;
        }
    }
}

/* Process one day-group: cluster → convert → commit → delete sources.
 * Sessions can land on a streams noon-day that differs from the group's
 * calendar-date key (00:00–11:59 starts belong to the previous noon-day);
 * the unit reports up to two touched days. */
static void process_group(edf_import_ctx_t *ctx, imp_group_t *g,
                          edf_import_unit_t *u)
{
    if (g->has_part) {
        ESP_LOGI(TAG, "import: %s has in-flight transfers — deferred",
                 g->src_dir);
        return;
    }
    memcpy(u->day_label, g->key, sizeof(u->day_label));
    uint64_t g_sig = group_signature(g);
    const bool warn_staged = imp_staged_warn_fresh(g, g_sig);
    if (g->capacity_exceeded) {
        imp_staged_logw(warn_staged, "import: group exceeds source capacity; all sources kept");
        skip_group(ctx, g);
        u->sessions_failed++;
        u->deferred_capacity++;
        return;
    }

    /* A group already evaluated under the current evidence epoch whose
     * surviving file set is unchanged has nothing new to decide — its
     * staged sources stay put until files or evidence change.  One
     * confirmation pass is always granted: identical input can still
     * advance a staged resolution. */
    int state_seen = 0, state_skipped = 0;
    if (group_state_check(g, g_sig,
                          &state_seen, &state_skipped) == GROUP_STATE_SKIP) {
        skip_group(ctx, g);
        u->sessions_skipped += state_skipped;
        ESP_LOGI(TAG, "import: %s unchanged since last evaluation — skipped",
                 g->src_dir);
        return;
    }
    int failed_before = u->sessions_failed;
    int skipped_before = u->sessions_skipped;

    imp_drift_t drift;
    parse_drift_sidecar(g->drift_path[0] ? g->drift_path : NULL, &drift);
    if (drift.pending_transport) {
        /* The sync pass is still retrying GET_DRIFT for this day — a
         * zero-drift commit now would bake the transport failure into
         * every session manifest.  Keep the group staged; a later pass
         * lands the real sidecar (or a settled placeholder). */
        imp_staged_logw(warn_staged,
                        "import: %s drift record still in flight — deferred",
                        g->src_dir);
        if (drift.raw) cJSON_Delete(drift.raw);
        u->deferred = true;
        return;
    }
    const char *import_src = g->drift_path[0] ? "somnobridge" : "file_import";

    imp_cluster_t *cl = imp_psram_calloc(IMP_MAX_SESSIONS, sizeof(*cl));
    imp_associations_t *associations = imp_psram_calloc(1, sizeof(*associations));
    if (!cl || !associations) {
        free(cl);
        free(associations);
        if (drift.raw) cJSON_Delete(drift.raw);
        skip_group(ctx, g);
        u->sessions_failed++;
        ESP_LOGW(TAG, "import: association scratch unavailable; sources kept");
        return;
    }
    int n_sess = cluster_files(g->files, g->n_files, cl, IMP_MAX_SESSIONS);
    if (n_sess < 0) {
        ESP_LOGW(TAG, "import: too many distinct mask sessions; sources kept");
        skip_group(ctx, g);
        if (drift.raw) cJSON_Delete(drift.raw);
        free(associations);
        free(cl);
        u->sessions_failed++;
        u->deferred_capacity++;
        return;
    }
    associate_clusters(cl, n_sess, associations);
    ESP_LOGI(TAG, "import: %s → %d session cluster(s) from %d file(s)",
             g->src_dir, n_sess, g->n_files);

    /* Entries may have landed between the directory scan and now — a stamp
     * mismatch re-queues the unit rather than committing a subset. */
    struct stat dst;
    if (stat(g->src_dir, &dst) != 0 || dst.st_mtime != g->dir_mtime) {
        ESP_LOGI(TAG, "import: %s changed during scan — re-queueing",
                 g->src_dir);
        if (drift.raw) cJSON_Delete(drift.raw);
        free(associations);
        free(cl);
        u->deferred = true;
        return;
    }

    /* The streams noon-day of a committed session can differ from the
     * group's calendar-date key — sessions starting 00:00–11:59 belong to
     * the previous noon-day.  Track the days actually touched so spool
     * synthesis and the rebuild trigger cover them. */
    char days[2][9] = { {0}, {0} };
    int  n_days = 0;
    bool source_retained = false;

    for (int i = 0; i < n_sess; i++) {
        if (associations->merged[i]) continue;
        if (associations->pending[i]) {
            u->sessions_skipped++;
            u->deferred_association++;
            source_retained = true;
            imp_staged_logw(warn_staged, "import: association unknown or conflicting; sources kept");
            continue;
        }
        imp_work_t w;
        memset(&w, 0, sizeof(w));
        w.cl = &cl[i];
        w.drift = &drift;
        w.import_src = import_src;
        const imp_file_t *srcs[] = { cl[i].brp, cl[i].pld, cl[i].sa2,
                                     cl[i].eve, cl[i].csl };
        bool input_failed = false;
        const imp_file_t *inflight = NULL;
        for (int s = 0; s < 5; s++) {
            if (!srcs[s]) continue;
            esp_err_t check = inspect_session_source(srcs[s]);
            if (check == ESP_OK) continue;
            if (check == ESP_ERR_NOT_FINISHED) {
                /* Still-growing or torn source — an upload in flight (or a
                 * stalled one).  Staged and retried; not a defect. */
                source_retained = true;
                if (!inflight) inflight = srcs[s];
                continue;
            }
            input_failed = source_retained = true;
            if ((check == ESP_ERR_INVALID_SIZE || check == ESP_ERR_INVALID_VERSION) &&
                quarantine_source(srcs[s]->path)) u->files_rejected++;
        }
        if (inflight && !input_failed) {
            /* An old mtime means the transfer died rather than paused. */
            struct stat st;
            bool stalled = stat(inflight->path, &st) == 0 &&
                           time(NULL) - st.st_mtime > IMP_STALL_S;
            (void)stalled;               /* host ESP_LOGW is a no-op */
            u->sessions_skipped++;
            u->deferred_inflight++;
            imp_staged_logw(warn_staged,
                            "import: %s — incomplete upload %s; source(s) kept",
                            g->src_dir, stalled ? "stalled" : "still in flight");
            continue;
        }
        if (input_failed) {
            u->sessions_failed++;
            continue;
        }
        cJSON *rec_ident = cluster_verified_ident(&cl[i]);
        int source_count = 0;
        for (int s = 0; s < 5; s++) if (srcs[s]) source_count++;
        if (!rec_ident && source_count > 1) {
            source_retained = true;
            u->sessions_skipped++;
            u->deferred_identity++;
            imp_staged_logw(warn_staged, "import: source identity unknown or conflicting; sources kept");
            continue;
        }
        if (rec_ident) {
            const cJSON *sn = cJSON_GetObjectItemCaseSensitive(rec_ident, "SerialNumber");
            int family = settings_provenance_family(rec_ident);
            w.src_serial = sn->valuestring;
            w.src_family = settings_provenance_family_name(family);
            w.src_identity_verified = true;
            const cJSON *root_sn = cJSON_GetObjectItemCaseSensitive(ctx->ident, "SerialNumber");
            bool root_matches = ctx->ident && cJSON_IsString(root_sn) && root_sn->valuestring &&
                                ctx->src_serial[0] && !strcmp(root_sn->valuestring, w.src_serial) &&
                                !strcmp(ctx->src_serial, w.src_serial) &&
                                settings_provenance_family(ctx->ident) == family;
            w.ident = root_matches ? ctx->ident : rec_ident;
            w.settings = root_matches ? ctx->settings : NULL;
        } else {
            /* Keep a display fallback, but never attest its machine identity. */
            w.ident = ctx->ident;
            w.retain_raw = true;
        }

        if (w.src_identity_verified && hash_cluster_sources(&w, false) != ESP_OK) {
            cJSON_Delete(rec_ident);
            u->sessions_failed++;
            source_retained = true;
            ESP_LOGW(TAG, "import: cannot fingerprint source; files retained for retry");
            continue;
        }
        esp_err_t r = commit_session(&w, &cl[i], &drift);
        cJSON_Delete(rec_ident);

        if (r == ESP_OK) {
            u->sessions_imported++;
            /* Committed content is durable: the manifest already records
             * every offered kind (incl. cross-stem merges via
             * manifest_record_sources), so the staged originals have done
             * their job — consume them.  Only uncommitted sources
             * (staged/failed) are ever left in IMPORT. */
            for (int s = 0; s < 5; s++)
                if (srcs[s]) { delete_source(srcs[s]); u->files_consumed++; }
            if (w.day[0] &&
                (n_days == 0 ||
                 (strcmp(w.day, days[0]) &&
                  (n_days < 2 || strcmp(w.day, days[1]))))) {
                if (n_days < 2) {
                    memcpy(days[n_days], w.day, sizeof(days[0]));
                    n_days++;
                } else {
                    ESP_LOGW(TAG,
                             "import: third streams day %s in %s — "
                             "its rebuild waits for a later trigger",
                             w.day, g->src_dir);
                }
            }
        } else if (r == ESP_ERR_INVALID_STATE || r == ESP_ERR_NOT_SUPPORTED) {
            /* INVALID_STATE: true duplicate — every offered kind proved
             * covered.  NOT_SUPPORTED: augment merged what it safely could
             * and flagged the consumable sources in w.src_consumed; the
             * rest stay in place — unverifiable, never deleted on a
             * guess, retried on a later pass. */
            u->sessions_skipped++;
            /* Sources flagged in src_consumed were provably merged or
             * covered — delete them even under retain_raw: the flag guards
             * the *unverifiable* remainder, not bytes already committed.
             * Keeping them re-offered them on every pass forever. */
            for (int s = 0; s < 5; s++)
                if (srcs[s] && (w.src_consumed & (1u << s))) {
                    delete_source(srcs[s]);
                    u->files_consumed++;
                }
            if (associations->retain_raw[i] || w.retain_raw) source_retained = true;
            if (r == ESP_ERR_NOT_SUPPORTED)
                imp_staged_logw(warn_staged,
                                "import: %s session %s — %ssource(s) kept "
                                "for a later pass",
                                g->src_dir, w.id,
                                w.src_consumed ? "merged; remaining unverifiable "
                                               : "unverifiable ");
            if (r == ESP_ERR_NOT_SUPPORTED) {
                if (w.frozen) u->deferred_frozen++;
                else u->deferred_conflict++;
                source_retained = true;
            }
        } else {
            u->sessions_failed++;
            source_retained = true;
            imp_staged_logw(warn_staged, "import: session failed; source files retained for retry");
        }
    }

    if (u->deferred_association || u->deferred_identity || u->deferred_frozen ||
        u->deferred_conflict || u->deferred_capacity || u->deferred_inflight) {
        imp_staged_logw(warn_staged,
                        "import: staged association=%d identity=%d frozen=%d conflict=%d capacity=%d inflight=%d",
                        u->deferred_association, u->deferred_identity, u->deferred_frozen,
                        u->deferred_conflict, u->deferred_capacity, u->deferred_inflight);
    }

    /* Orphan files in the group that never joined a cluster (unknown
     * kinds are already filtered out by classify). */
    for (int i = 0; i < g->n_files; i++) {
        bool used = false;
        for (int c = 0; c < n_sess && !used; c++) {
            used = (cl[c].brp == &g->files[i] || cl[c].pld == &g->files[i] ||
                    cl[c].sa2 == &g->files[i] || cl[c].eve == &g->files[i] ||
                    cl[c].csl == &g->files[i]);
        }
        if (!used && g->files[i].kind != K_OTHER) {
            /* A stray .edf that matched no cluster (e.g. >60 s TherapyStart
             * → MaskOn gap) — leave it for the user rather than guessing. */
            u->files_rejected++;
            source_retained = true;
            imp_staged_logw(warn_staged,
                            "import: %s joined no session — left in place",
                            g->files[i].path);
        }
    }

    /* The drift sidecar is consumed with the group (its contents live on
     * in each session's manifest). */
    bool remaining = directory_has_session_edfs(g->src_dir);
    if (source_retained && remaining) skip_group(ctx, g);
    if (remaining && u->sessions_failed == failed_before && !g->future_part) {
        /* Only staged/rejected/failed-clean sources remain: record the
         * surviving set so the next pass can skip this group until files
         * or evidence change.  Transient failures never get a marker —
         * they must be retried. */
        group_state_write(g, state_seen + 1,
                          u->sessions_skipped - skipped_before);
    } else if (!remaining) {
        /* Fully drained — a stale marker must not pin this group. */
        char sp[340];
        group_state_path(g, sp, sizeof(sp));
        unlink(sp);
    }
    if (g->drift_path[0] && !source_retained && !remaining)
        unlink(g->drift_path);

    /* Report the streams days actually touched (the group key is the
     * source dir's calendar-date name, which can differ). */
    memcpy(u->day_label, n_days ? days[0] : g->key, sizeof(u->day_label));
    if (n_days > 1) memcpy(u->day2_label, days[1], sizeof(u->day2_label));

    /* Synthesize each touched day's spool when neither live capture nor
     * STR.edf covered it — must precede the day's EDF rebuild for correct
     * STR.  On failure, drop a <day>.needs_spool flag so the final sweep
     * retries it on this or the next scan. */
    for (int di = 0; di < n_days; di++) {
        bool wrote = false;
        if (synthesize_day_spool(days[di], &wrote) == ESP_OK) {
            if (wrote) u->spools_written++;
        } else {
            char flag[340];
            snprintf(flag, sizeof(flag), "%s/%s.needs_spool",
                     SD_SUMMARIES_DIR, days[di]);
            FILE *ff = fopen(flag, "w");
            if (ff) fclose(ff);
        }
    }

    /* Drained day-dir husks are removed; rmdir is a no-op while anything
     * (e.g. quarantined *.bad) remains.  Flat groups share IMPORT/ itself —
     * never remove that. */
    if (!g->is_flat) rmdir(g->src_dir);
    rmdir(IMP_DATALOG_DIR);

    if (drift.raw) cJSON_Delete(drift.raw);
    free(associations);
    free(cl);
}

/* ── Public API ─────────────────────────────────────────────────────── */

/* Quiescence window default.  Host tests create fixtures "just now", so the
 * host default is off; the firmware waits for a copy to go quiet. */
#ifdef EDF_IMPORT_HOST
#define IMP_QUIESCE_DEFAULT_S  0
#else
#define IMP_QUIESCE_DEFAULT_S  30
#endif

edf_import_ctx_t *edf_import_ctx_create(void)
{
    edf_import_ctx_t *c = imp_calloc(1, sizeof(*c));
    if (c) c->quiesce_s = IMP_QUIESCE_DEFAULT_S;
    return c;
}

void edf_import_ctx_set_quiesce(edf_import_ctx_t *ctx, int seconds)
{
    if (ctx) ctx->quiesce_s = seconds < 0 ? 0 : seconds;
}

void edf_import_ctx_destroy(edf_import_ctx_t *ctx)
{
    if (!ctx) return;
    cJSON_Delete(ctx->ident);
    cJSON_Delete(ctx->settings);
    free(ctx->scratch);
    free(ctx);
}

/* True when a directory tree still contains something consumable — a
 * *.edf or a subdirectory holding one, to depth `depth`.  Empty day-dir
 * husks, *.bad quarantine, in-flight *.part and stray sidecars don't
 * count: pending() must go false once everything usable was consumed so
 * the worker actually stops rescheduling itself. */
static bool dir_has_pending(const char *path, int depth, bool skip_root_str)
{
    DIR *d = opendir(path);
    if (!d) return false;
    bool any = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        size_t nl = strlen(nm);
        if (nl >= 1 && nm[0] == '.') continue;
        if (nl > 4 && !strcasecmp(nm + nl - 4, ".edf")) {
            if (skip_root_str && !strcasecmp(nm, "STR.edf")) continue;
            any = true;
            break;
        }
        if (depth <= 0) continue;
        char full[400];
        snprintf(full, sizeof(full), "%s/%s", path, nm);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode) &&
            dir_has_pending(full, depth - 1, false)) { any = true; break; }
    }
    closedir(d);
    return any;
}

/* First .edf that can never join a group: imp_classify rejects it
 * (unsupported name/kind).  Staged, retained and skipped sources all
 * classify — they are tracked per-group, not here. */
static bool first_stray_edf(const char *path, int depth, bool skip_root_str,
                            char *out, size_t cap)
{
    DIR *d = opendir(path);
    if (!d) return false;
    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        size_t nl = strlen(nm);
        if (nl >= 1 && nm[0] == '.') continue;
        char full[400];
        snprintf(full, sizeof(full), "%s/%s", path, nm);
        struct stat st;
        if (depth > 0 && stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (first_stray_edf(full, depth - 1, false, out, cap)) {
                found = true;
                break;
            }
            continue;
        }
        if (nl > 4 && !strcasecmp(nm + nl - 4, ".edf")) {
            if (skip_root_str && !strcasecmp(nm, "STR.edf")) continue;
            imp_file_t f;
            if (!imp_classify(path, nm, &f)) {
                snprintf(out, cap, "%s", full);
                found = true;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

/* True when at least one surviving group would actually be evaluated on
 * this run — i.e. is not signature-skipped.  The root pass exists to give
 * evaluating groups resolved ident/settings; when every pending group is
 * already settled, re-running it only re-warns on unchanged state. */
static bool groups_need_eval(void)
{
    /* ~65 KiB scratch group — heap (PSRAM on target), never the stack. */
    imp_group_t *t = imp_calloc(1, sizeof(*t));
    if (!t) return true;
    const char *bases[] = { IMP_DATALOG_DIR, IMP_IMPORT_DIR };
    for (int b = 0; b < 2; b++) {
        DIR *d = opendir(bases[b]);
        if (!d) continue;
        struct dirent *ent;
        bool need = false;
        while ((ent = readdir(d)) != NULL) {
            if (!name_is_dir8(ent->d_name)) continue;
            memset(t, 0, sizeof(*t));
            snprintf(t->src_dir, sizeof(t->src_dir), "%s/%.*s",
                     bases[b], 8, ent->d_name);
            memcpy(t->key, ent->d_name, 9);
            scan_group_dir(t->src_dir, t, 0);
            if (t->has_part) { need = true; break; }
            if (t->n_files == 0) continue;
            int seen, sk;
            if (group_state_check(t, group_signature(t), &seen, &sk)
                    != GROUP_STATE_SKIP) { need = true; break; }
        }
        closedir(d);
        if (need) { free(t); return true; }
    }
    free(t);
    /* Flat IMPORT .edf files form noon-day groups too — treat any present
     * as needing eval: a manual drop plausibly wants root context. */
    DIR *d = opendir(IMP_IMPORT_DIR);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            imp_file_t f;
            if (imp_classify(IMP_IMPORT_DIR, ent->d_name, &f)) {
                closedir(d);
                return true;
            }
        }
        closedir(d);
    }
    return false;
}

/* Retained root input is retried hourly, or sooner when observable inputs
 * change. A same-size, same-mtime rewrite is detected by the hourly retry. */
#define IMP_ROOT_RETRY_US (60LL * 60 * 1000000)
static uint64_t s_root_retry_signature;
static int64_t s_root_retry_until;

static uint64_t root_retry_signature(void)
{
    static const char *const paths[] = {
        IMP_IMPORT_DIR "/STR.edf",
        IMP_IMPORT_DIR "/Identification.json",
        IMP_IMPORT_DIR "/Identification.tgt",
        IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json",
        SD_STREAMS_DIR,
        SD_SUMMARIES_DIR,
    };
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        struct stat st;
        bool exists = stat(paths[i], &st) == 0;
        h = (h ^ (uint64_t)exists) * UINT64_C(1099511628211);
        if (exists) {
            h = (h ^ (uint64_t)st.st_size) * UINT64_C(1099511628211);
            h = (h ^ (uint64_t)st.st_mtime) * UINT64_C(1099511628211);
        }
    }
    return h;
}

static void root_retry_mark(int64_t now_us)
{
    s_root_retry_signature = root_retry_signature();
    s_root_retry_until = now_us + IMP_ROOT_RETRY_US;
}

static bool root_retry_defer(int64_t now_us, bool groups_pending)
{
    return !groups_pending && s_root_retry_until > now_us &&
           s_root_retry_signature == root_retry_signature();
}

#ifdef EDF_IMPORT_HOST
void edf_import_test_mark_root_retry(int64_t now_us) { root_retry_mark(now_us); }
bool edf_import_test_defer_root_retry(int64_t now_us, bool groups_pending)
{
    return root_retry_defer(now_us, groups_pending);
}
#endif

/* Deferred spool synthesis flags (<day>.needs_spool in summaries/) are
 * import work too — keep the worker alive until the sweep clears them. */
static bool needs_spool_pending(void)
{
    DIR *d = opendir(SD_SUMMARIES_DIR);
    if (!d) return false;
    struct dirent *ent;
    bool any = false;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        if (strlen(nm) == 20 && strcmp(nm + 8, ".needs_spool") == 0) {
            any = true;
            break;
        }
    }
    closedir(d);
    return any;
}

bool edf_import_pending(void)
{
    struct stat st;
    if (stat(IMP_NATIVE_DIRTY, &st) == 0) return true;
    if (root_files_pending()) return true;
    if (dir_has_pending(IMP_IMPORT_DIR, 2, false)) return true;
    return needs_spool_pending();
}

static int64_t imp_monotonic_us(void);

bool edf_import_work_due(void)
{
    struct stat st;
    if (stat(IMP_NATIVE_DIRTY, &st) == 0) return true;
    if (dir_has_pending(IMP_IMPORT_DIR, 2, true)) return true;
    if (needs_spool_pending()) return true;
    if (root_files_pending())
        return !root_retry_defer(imp_monotonic_us(), false);
    return false;
}

/* Final sweep: days the run imported but whose spool synthesis never
 * landed (e.g. interrupted mid-unit) are flagged <day>.needs_spool in
 * summaries/ so this stays O(flags), not O(all days). */
static void final_needs_spool_sweep(void)
{
    DIR *d = opendir(SD_SUMMARIES_DIR);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        size_t nl = strlen(nm);
        if (nl != 20 || strcmp(nm + 8, ".needs_spool") != 0) continue;
        char day[9];
        memcpy(day, nm, 8); day[8] = '\0';
        char flag[400];
        snprintf(flag, sizeof(flag), "%s/%s", SD_SUMMARIES_DIR, nm);
        bool wrote = false;
        if (synthesize_day_spool(day, &wrote) == ESP_OK)
            unlink(flag);
        /* leave the flag on failure — retried next scan */
    }
    closedir(d);
}

/* ── Quiescence ─────────────────────────────────────────────────────────
 * A file modified moments ago may still be mid-copy.  FATFS only refreshes a
 * file's directory entry (size/mtime) on close/sync, so stat() alone cannot
 * prove an FTP upload is finished — the worker additionally holds off while
 * the FTP server is receiving (see edf_import_task); this check covers the
 * tail after the last close and any other writer.  Future-dated files are
 * observed separately with a monotonic quiet window. */
static bool imp_recent(const char *path, int quiesce_s)
{
    if (quiesce_s <= 0) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    time_t now = time(NULL);
    if (st.st_mtime > now + 2) return false;
    return (now - st.st_mtime) < quiesce_s;
}

/* Order-independent signature: readdir ordering is not stable on FAT. */
static bool imp_future_file(const char *path, uint64_t *signature)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_mtime <= time(NULL) + 2) return false;
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        h = (h ^ *p) * UINT64_C(1099511628211);
    h = (h ^ (uint64_t)st.st_size) * UINT64_C(1099511628211);
    h = (h ^ (uint64_t)st.st_mtime) * UINT64_C(1099511628211);
    *signature ^= h;
    return true;
}

#ifdef EDF_IMPORT_HOST
static int64_t s_test_monotonic_us = -1;
void edf_import_test_set_monotonic_us(int64_t value) { s_test_monotonic_us = value; }
#endif

static int64_t imp_monotonic_us(void)
{
#ifdef EDF_IMPORT_HOST
    if (s_test_monotonic_us >= 0) return s_test_monotonic_us;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
#else
    return esp_timer_get_time();
#endif
}

static bool imp_future_deferred(edf_import_ctx_t *ctx, const char *unit,
                                bool future, uint64_t signature)
{
    if (ctx->quiesce_s <= 0 || !future) {
        ctx->future_observed = false;
        return false;
    }
    int64_t now = imp_monotonic_us();
    if (now < 0) return true;
    if (!ctx->future_observed || strcmp(ctx->future_unit, unit) ||
        ctx->future_signature != signature || now < ctx->future_seen_us) {
        snprintf(ctx->future_unit, sizeof(ctx->future_unit), "%s", unit);
        ctx->future_signature = signature;
        ctx->future_seen_us = now;
        ctx->future_observed = true;
        return true;
    }
    return now - ctx->future_seen_us < (int64_t)ctx->quiesce_s * 1000000;
}

static bool root_files_recent(edf_import_ctx_t *ctx)
{
    static const char *const paths[] = {
        IMP_IMPORT_DIR "/STR.edf",
        IMP_IMPORT_DIR "/Identification.json",
        IMP_IMPORT_DIR "/Identification.tgt",
        IMP_IMPORT_DIR "/SETTINGS/CurrentSettings.json",
    };
    bool future = false;
    uint64_t signature = 0;
    /* Any root-level arrival — including names outside the list below and
     * new subdirs — bumps IMPORT/'s own stamp: more evidence may follow. */
    if (imp_recent(IMP_IMPORT_DIR, ctx->quiesce_s)) return true;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (imp_recent(paths[i], ctx->quiesce_s)) return true;
        if (ctx->quiesce_s > 0 && imp_future_file(paths[i], &signature)) future = true;
    }
    return imp_future_deferred(ctx, "root", future, signature);
}

static bool group_recent(edf_import_ctx_t *ctx, const imp_group_t *g)
{
    bool future = g->future_part;
    uint64_t signature = g->future_part_signature;
    /* Creating a file bumps the parent dir's mtime before the entry is ever
     * scanned — the dir check is the 'siblings may still be arriving'
     * signal for every writer, not just in-progress file contents. */
    if (imp_recent(g->src_dir, ctx->quiesce_s)) return true;
    if (g->drift_path[0]) {
        if (imp_recent(g->drift_path, ctx->quiesce_s)) return true;
        if (ctx->quiesce_s > 0 && imp_future_file(g->drift_path, &signature)) future = true;
    }
    for (int i = 0; i < g->n_files; i++) {
        if (imp_recent(g->files[i].path, ctx->quiesce_s)) return true;
        if (ctx->quiesce_s > 0 && imp_future_file(g->files[i].path, &signature)) future = true;
    }
    char unit[320];
    snprintf(unit, sizeof(unit), "%s/%s", g->src_dir, g->key);
    return imp_future_deferred(ctx, unit, future, signature);
}

esp_err_t edf_import_process_next(edf_import_ctx_t *ctx, edf_import_unit_t *out)
{
    if (!ctx || !out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    if (!ctx->cleaned) {
        edf_import_cleanup_residue();
        ctx->cleaned = true;
    }

    if (!ctx->root_done) {
        if (root_files_pending()) {
            /* Root files come first — sessions use the resolved ident and
             * settings — so a root copy still in flight holds everything. */
            if (root_files_recent(ctx)) {
                ESP_LOGI(TAG, "import: root files modified within %d s — deferred",
                         ctx->quiesce_s);
                out->root_pass = true;
                out->deferred = true;
                return ESP_OK;
            }
            ctx->root_done = true;
            esp_err_t rr = process_root_pass(ctx, out);
            if (out->settings_written || out->spools_written)
                import_epoch_bump();
            return rr;
        }
        ctx->root_done = true;
        /* fall through — no root files, look for day groups */
    }

    imp_group_t *g = imp_calloc(1, sizeof(imp_group_t));
    if (!g) return ESP_ERR_NO_MEM;
    bool have = next_group(ctx, g);
    if (have && group_recent(ctx, g)) {
        ESP_LOGI(TAG, "import: %s modified within %d s — deferred",
                 g->src_dir, ctx->quiesce_s);
        out->deferred = true;
        free(g);
        return ESP_OK;
    }
    if (have) {
        process_group(ctx, g, out);
        free(g);
        /* Deleting sources is durable evidence change — unlike re-merging
         * retained files, it can never feed back into marker writes. */
        if (out->files_consumed)
            import_epoch_bump();
        /* A group deferred for in-flight transfers is not an error —
         * report the unit so the worker knows work remains pending. */
        return ESP_OK;
    }
    free(g);

    if (!ctx->sweep_done) {
        ctx->sweep_done = true;
        final_needs_spool_sweep();
    }
    /* Staged and signature-skipped sources classify fine and are already
     * reported per day — the leftover worth warning about is an EDF no
     * group could ever be built from (the #338 case: unsupported names).
     * Find the first one so the message stays actionable. */
    char stray[400];
    if (first_stray_edf(IMP_IMPORT_DIR, 2, ctx->root_retained,
                        stray, sizeof(stray)))
        ESP_LOGW(TAG, "import: %s matches no session group — left in place",
                 stray);
    return ESP_ERR_NOT_FOUND;
}

/* ── ESP worker ─────────────────────────────────────────────────────── */

#ifndef EDF_IMPORT_HOST

#define IMP_WORKER_STACK   (24 * 1024)   /* PSRAM — cJSON_Parse recursion + inlined converters */
#define IMP_WORKER_PRIO    4
#define IMP_SETTLE_MS      15000   /* let SD + FTP quieten before scanning */
#define IMP_DEFER_POLL_MS  3000    /* re-check cadence while a copy is in flight */
#define IMP_DEFER_MAX_MS   (30 * 60 * 1000)  /* give up on a copy that never settles */

static volatile bool s_worker_running;

static void edf_import_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(IMP_SETTLE_MS));

    edf_import_ctx_t *ctx = edf_import_ctx_create();
    bool any_imported = false;
    int idle = 0;
    int defer_ms = 0;
    bool root_deferred = false;
    if (ctx) {
        psram_work_begin("import-start", IMP_WORKER_STACK);
        for (;;) {
            if (!sd_storage_is_ready() || sd_storage_recording_active()) break;

            /* An FTP client writing into IMPORT/ is mid-copy by definition,
             * and FATFS only refreshes size/mtime on close — so stat() can't
             * tell.  Wait it out (no lease held), bounded. */
            if ((ftp_getstate() & 0xFF) == E_FTP_STE_CONTINUE_FILE_RX) {
                defer_ms += IMP_DEFER_POLL_MS;
                if (defer_ms > IMP_DEFER_MAX_MS) {
                    ESP_LOGW(TAG, "import: FTP still receiving after %d min — giving up until next trigger",
                             IMP_DEFER_MAX_MS / 60000);
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(IMP_DEFER_POLL_MS));
                continue;
            }
            if (!edf_import_pending()) {
                /* Empty inbox: still sweep stale residue once (the boot
                 * cleanup normally did this, but the worker can also be
                 * started later) — then exit WITHOUT ever blocking the
                 * export path. */
                if (!ctx->cleaned) {
                    edf_import_cleanup_residue();
                    ctx->cleaned = true;
                }
                break;
            }

            /* sd_storage_lease_acquire returns bool — false on timeout.
             * (A previous esp_err_t comparison here kept the lease
             * forever and deadlocked every export/upload on device.) */
            if (!sd_storage_lease_acquire(SD_LEASE_EXPORT, 30000)) {
                ESP_LOGW(TAG, "import: EXPORT lease busy — retrying");
                vTaskDelay(pdMS_TO_TICKS(30000));
                continue;
            }
            if (!ctx->root_done && root_retry_defer(
                    esp_timer_get_time(), groups_need_eval())) {
                ctx->root_done = true;
                ctx->root_retained = true;
                root_deferred = true;
            }
            edf_import_unit_t u;
            psram_work_phase("import-unit", IMP_WORKER_STACK);
            esp_err_t r = edf_import_process_next(ctx, &u);
            if (r == ESP_OK && u.root_pass && !u.deferred) {
                if (u.root_retained) root_retry_mark(esp_timer_get_time());
                else s_root_retry_until = 0;
            }
            sd_storage_lease_release(SD_LEASE_EXPORT);

            if (r == ESP_OK && u.deferred) {
                defer_ms += IMP_DEFER_POLL_MS;
                if (defer_ms > IMP_DEFER_MAX_MS) {
                    ESP_LOGW(TAG, "import: inbox still changing after %d min — giving up until next trigger",
                             IMP_DEFER_MAX_MS / 60000);
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(IMP_DEFER_POLL_MS));
                continue;
            }
            defer_ms = 0;
            if (r == ESP_ERR_NOT_FOUND) {
                struct stat dirty;
                if (stat(IMP_NATIVE_DIRTY, &dirty) == 0) {
                    if (root_deferred) break;
                    esp_err_t rebuilt = edf_gen_rebuild_native_str();
                    if (rebuilt == ESP_OK) {
                        if (unlink(IMP_NATIVE_DIRTY) != 0 && errno != ENOENT)
                            ESP_LOGW(TAG, "import: cannot clear native STR rebuild marker");
                        uploader_request_scan();
                    } else {
                        ESP_LOGW(TAG, "import: native STR rebuild pending (error %d)", (int)rebuilt);
                    }
                    break;
                }
                if (ctx->root_retained) break;
                if (++idle >= 3) break;
                vTaskDelay(pdMS_TO_TICKS(10000));
                continue;
            }
            if (r != ESP_OK) {
                ESP_LOGE(TAG, "import: unit failed; retaining source files until retry");
                break;
            }
            idle = 0;
            if (u.root_pass)
                ESP_LOGI(TAG, "import: root pass — ident %s settings %s, %d spool(s)",
                         ctx->ident ? "ok" : "none",
                         ctx->settings ? "ok" : "none", u.spools_written);
            else if (u.day_label[0])
                ESP_LOGI(TAG, "import: day %s — %d imported, %d skipped, %d failed, %d files",
                         u.day_label, u.sessions_imported, u.sessions_skipped,
                         u.sessions_failed, u.files_consumed);

            /* Trigger the standard pipeline for each imported day —
             * identical to live captures: rebuild the day's export, then
             * let uploaders pick up what changed.  Uploaders are only
             * nudged when the rebuild actually published. */
            if (u.day_label[0] && u.sessions_imported > 0) {
                any_imported = true;
                psram_work_phase("import-rebuild", IMP_WORKER_STACK);
                struct stat native_dirty;
                bool native_pending = stat(IMP_NATIVE_DIRTY, &native_dirty) == 0;
                esp_err_t rebuilt = native_pending ? edf_gen_rebuild_day_for_native(u.day_label)
                                                   : edf_gen_rebuild_day(u.day_label);
                if (rebuilt == ESP_OK) {
                    if (native_pending && unlink(IMP_NATIVE_DIRTY) != 0 && errno != ENOENT)
                        ESP_LOGW(TAG, "import: cannot clear native STR rebuild marker");
                    uploader_on_export_complete(u.day_label);
                }
                if (u.day2_label[0]) {
                    bool native_pending2 = stat(IMP_NATIVE_DIRTY, &native_dirty) == 0;
                    rebuilt = native_pending2 ? edf_gen_rebuild_day_for_native(u.day2_label)
                                              : edf_gen_rebuild_day(u.day2_label);
                    if (rebuilt == ESP_OK) {
                        if (native_pending2 && unlink(IMP_NATIVE_DIRTY) != 0 && errno != ENOENT)
                            ESP_LOGW(TAG, "import: cannot clear native STR rebuild marker");
                        uploader_on_export_complete(u.day2_label);
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(200));   /* yield between units */
        }
        psram_work_end("import-done", IMP_WORKER_STACK);
        edf_import_ctx_destroy(ctx);
    }

    /* Score the newly imported _sa2.snt oximetry into .sst sidecars —
     * the reconcile pass is a no-op for days already scored. */
    if (any_imported) somno_ml_reconcile();

    ESP_LOGI(TAG, "import: worker finished (stack: %u of %u bytes never used)",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)),
             (unsigned)IMP_WORKER_STACK);
    s_worker_running = false;
    vTaskDelete(NULL);
}

void edf_import_kick_now(void)
{
    esp_err_t err = edf_import_start_worker();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        ESP_LOGW(TAG, "import kick: %s", esp_err_to_name(err));
}

esp_err_t edf_import_start_worker(void)
{
    if (s_worker_running) return ESP_OK;
    s_worker_running = true;
    /* PSRAM stack — keeps ~14 KiB of internal SRAM free for Wi-Fi/TLS
     * (xTaskCreatePinnedToCore would carve it out of internal RAM). */
    if (!psram_task_create(edf_import_task, "edf_import", IMP_WORKER_STACK,
                          NULL, IMP_WORKER_PRIO, 1, NULL, NULL)) {
        s_worker_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#endif /* EDF_IMPORT_HOST */
