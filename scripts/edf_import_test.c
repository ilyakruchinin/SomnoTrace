/*
 * SomnoTrace - Host unit tests for the EDF → SNT import engine
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3, or (at your option) any later version.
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

/* Black-box suite for main/edf_import.c (compiled with -DEDF_IMPORT_HOST so
 * the FreeRTOS worker + edf_gen/uploader hooks stay out).  All timestamps
 * run under TZ=UTC so device-civil == UTC epoch is exact.
 *
 *   phase a  full DATALOG/<day>/ session (BRP+SA2+PLD+EVE+CSL): every .snt
 *            header/value, flow_mm envelope, events.json, manifest fields,
 *            source deletion, file_import drift provenance
 *   phase b  AS10-style day dir (IMPORT/<day>/) + Identification.tgt +
 *            missing SA2 → all-missing fill; AS10 .tgt → flat ident
 *   phase c  torn BRP tail → record clamp; header lying n_records → clamp
 *   phase d  EVE/CSL TAL annotations → canonical event names, onsets,
 *            unknown labels skipped, CSR pair
 *   phase e  _bridge_drift.json → somnobridge drift fields in the manifest
 *   phase f  re-import = duplicate (skipped, sources consumed); different
 *            session at same second → _2 suffix
 *   phase g  STR.edf → per-day .spool protobuf + <day>.settings.json;
 *            AS11 Identification.json → flat ident
 *   phase h  crash residue: .importing marker + staged .part files removed
 *            on the next scan; committed marker left alone
 *   phase i  annotation-only session (EVE+CSL, no waveforms) → empty
 *            streams + events + manifest
 *   phase k  AS10 PLD aliases, STR label boundary, S.* settings overlay
 *   phase l  real ResMed EVE/CSL layout (0.00 s records, one per
 *            annotation): events kept, mask-less span, 0 s waveform → .bad
 *   phase m  drift sidecar size budget: verbatim embed when small, compact
 *            projection + relocated copy when large, manifest always under
 *            the 4096 B cap of the pre-existing readers
 *   phase n  quiescence window: fresh files defer; future-dated files need
 *            a stable monotonic observation; window 0 never defers
 *   phase o  AS10 *.crc sidecars consumed with their EDF; a leftover-only
 *            or quarantined day folder is skipped, never aborting the scan
 *            for later days (issue #338)
 *
 * Fixtures are synthetic — no patient data. */

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "cJSON.h"
#include "edf_import.h"
#include "as11_time.h"
#include "source_store.h"
#include "snt_format.h"
#include "snt4_reader.h"
#include "snt4_gzip.h"
#include "sd_storage.h"
#include "import_spool_marker.h"

/* ── Micro test framework ──────────────────────────────────────────── */
static int g_checks, g_fail;
#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("  FAILED %s:%d %s\n", __func__, __LINE__, msg); } \
} while (0)

/* ── FS helpers ────────────────────────────────────────────────────── */
static void rmtree(const char *p)
{
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", p);
    if (system(cmd) != 0) printf("  warn: rmtree %s failed\n", p);
}
static void mkpath(const char *p)
{
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s", p);
    for (char *q = tmp + 1; *q; q++) {
        if (*q != '/') continue;
        *q = '\0'; mkdir(tmp, 0775); *q = '/';
    }
    mkdir(tmp, 0775);
}
static bool file_exists(const char *p) { struct stat s; return stat(p, &s) == 0; }

static char *read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc(n + 1);
    if (!b) { fclose(f); return NULL; }
    size_t rd = fread(b, 1, n, f); fclose(f); b[rd] = 0;
    return b;
}

/* ── EDF fixture writer ────────────────────────────────────────────── */

typedef struct {
    const char *label;
    const char *unit;
    double      pmin, pmax;
    int         dmin, dmax;
    int         spr;
    const int16_t *samples;   /* nrec*spr values; NULL → zeros */
    const char *tal;          /* annotation-channel record bytes */
    int         tal_len;
    const char *const *tals;  /* optional: one annotation block per record */
    const int  *tal_lens;     /*           (overrides tal/tal_len)          */
} fx_sig_t;

static void fx_field(char *dst, int w, const char *s)
{
    memset(dst, ' ', (size_t)w);
    size_t n = strlen(s);
    if ((int)n > w) n = (size_t)w;
    memcpy(dst, s, n);
}

static uint16_t fx_crc16(const uint8_t *b, size_t n)
{
    uint16_t c = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint16_t)b[i] << 8;
        for (int k = 0; k < 8; k++)
            c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

/* Writes <sigs> signals + a trailing Crc16 signal; every record ends with
 * the 2-byte CRC16-CCITT trailer.  tail_bytes appends junk after the last
 * complete record (torn-tail fixtures). */
static void fx_write_edf(const char *path, const char *rec_id,
                         int y, int mo, int d, int h, int mi, int s,
                         const char *reserved,
                         const char *rdur_s, int decl_recs, int nrec,
                         const fx_sig_t *sigs, int nsig, int tail_bytes)
{
    int total = nsig + 1;
    FILE *f = fopen(path, "wb");
    if (!f) { printf("  FAILED fixture fopen %s\n", path); exit(1); }

    char hdr[256];
    memset(hdr, ' ', sizeof(hdr));
    fx_field(hdr + 0, 8, "0");
    fx_field(hdr + 8, 80, "TEST SUBJECT");
    fx_field(hdr + 88, 80, rec_id);
    char t[32];
    snprintf(t, sizeof(t), "%02d.%02d.%02d", d, mo, y % 100);
    fx_field(hdr + 168, 8, t);
    snprintf(t, sizeof(t), "%02d.%02d.%02d", h, mi, s);
    fx_field(hdr + 176, 8, t);
    snprintf(t, sizeof(t), "%d", 256 + 256 * total);
    fx_field(hdr + 184, 8, t);
    fx_field(hdr + 192, 44, reserved);
    snprintf(t, sizeof(t), "%d", decl_recs);
    fx_field(hdr + 236, 8, t);
    fx_field(hdr + 244, 8, rdur_s);
    snprintf(t, sizeof(t), "%d", total);
    fx_field(hdr + 252, 4, t);
    fwrite(hdr, 1, 256, f);

    char *blk = malloc(256 * (size_t)total);
    memset(blk, ' ', 256 * (size_t)total);
    for (int i = 0; i < nsig; i++) {
        const fx_sig_t *sg = &sigs[i];
        char b[24];
        fx_field(blk + i * 16, 16, sg->label);
        fx_field(blk + 96 * total + i * 8, 8, sg->unit);
        snprintf(b, sizeof(b), "%.2f", sg->pmin); fx_field(blk + 104 * total + i * 8, 8, b);
        snprintf(b, sizeof(b), "%.2f", sg->pmax); fx_field(blk + 112 * total + i * 8, 8, b);
        snprintf(b, sizeof(b), "%d", sg->dmin);  fx_field(blk + 120 * total + i * 8, 8, b);
        snprintf(b, sizeof(b), "%d", sg->dmax);  fx_field(blk + 128 * total + i * 8, 8, b);
        snprintf(b, sizeof(b), "%d", sg->spr);   fx_field(blk + 216 * total + i * 8, 8, b);
    }
    /* Crc16 signal entry (spr=1) */
    fx_field(blk + nsig * 16, 16, "Crc16");
    fx_field(blk + 104 * total + nsig * 8, 8, "-32768.0");
    fx_field(blk + 112 * total + nsig * 8, 8, "32767.00");
    fx_field(blk + 120 * total + nsig * 8, 8, "-32768");
    fx_field(blk + 128 * total + nsig * 8, 8, "32767");
    fx_field(blk + 216 * total + nsig * 8, 8, "1");
    fwrite(blk, 1, 256 * (size_t)total, f);
    free(blk);

    long stride = 2;
    for (int i = 0; i < nsig; i++) stride += sigs[i].spr * 2;
    uint8_t *rec = malloc((size_t)stride);
    for (int r = 0; r < nrec; r++) {
        memset(rec, 0, (size_t)stride);
        long off = 0;
        for (int i = 0; i < nsig; i++) {
            const fx_sig_t *sg = &sigs[i];
            if (sg->tals)
                memcpy(rec + off, sg->tals[r],
                       (size_t)sg->tal_lens[r] < (size_t)sg->spr * 2
                           ? (size_t)sg->tal_lens[r] : (size_t)sg->spr * 2);
            else if (sg->tal)
                memcpy(rec + off, sg->tal,
                       (size_t)sg->tal_len < (size_t)sg->spr * 2
                           ? (size_t)sg->tal_len : (size_t)sg->spr * 2);
            else if (sg->samples)
                memcpy(rec + off, sg->samples + r * sg->spr,
                       (size_t)sg->spr * 2);
            off += sg->spr * 2;
        }
        uint16_t c = fx_crc16(rec, (size_t)stride - 2);
        rec[stride - 2] = (uint8_t)(c & 0xFF);
        rec[stride - 1] = (uint8_t)(c >> 8);
        fwrite(rec, 1, (size_t)stride, f);
    }
    if (tail_bytes > 0) {
        uint8_t *junk = malloc((size_t)tail_bytes);
        memset(junk, 0xAB, (size_t)tail_bytes);
        fwrite(junk, 1, (size_t)tail_bytes, f);
        free(junk);
    }
    free(rec);
    fclose(f);
}

/* Real ResMed EVE/CSL layout: EDF+D, data-record duration 0.00, one 62-byte
 * annotation record (31 samples) per annotation, each led by its own
 * time-keeping TAL "+0\x14\x14\x00".  anns[0] is "Recording starts" on real
 * cards.  Every annotation block carries its trailing NUL; lens[] are the
 * block lengths. */
static void fx_write_real_ann(const char *path, int y, int mo, int d,
                              int h, int mi, int s,
                              const char *const *anns, const int *lens, int n)
{
    static const char tk[] = "+0\x14\x14\x00";
    char bufs[16][64];
    const char *ptr[16];
    int ln[16];
    if (n > 16) n = 16;
    for (int r = 0; r < n; r++) {
        memset(bufs[r], 0, sizeof(bufs[r]));
        memcpy(bufs[r], tk, sizeof(tk) - 1);
        memcpy(bufs[r] + sizeof(tk) - 1, anns[r], (size_t)lens[r]);
        ptr[r] = bufs[r];
        ln[r] = (int)sizeof(tk) - 1 + lens[r];
    }
    const fx_sig_t sig[] = {
        { "EDF Annotations", "", -32768.0, 32767.0, -32768, 32767, 31,
          NULL, NULL, 0, ptr, ln },
    };
    fx_write_edf(path, "SRN=22199999999 MID=46 VID=1", y, mo, d, h, mi, s,
                 "EDF+D", "0.00", n, n, sig, 1, 0);
}

/* ── SNT read-back ─────────────────────────────────────────────────── */

static bool snt_read(const char *path, snt_header_t *h, int16_t **data)
{
    memset(h, 0, sizeof(*h));
    *data = NULL;

    char alt_path[700];
    const char *open_path = path;
    const char *want_type = NULL;
    uint16_t hz_x10 = 10;
    int expected_ch = 1;

    size_t pl = strlen(path);
    if (pl > 9 && strcmp(path + pl - 9, "_flow.snt") == 0) {
        want_type = "cpap.flow"; hz_x10 = 250; expected_ch = 1;
    } else if (pl > 10 && strcmp(path + pl - 10, "_press.snt") == 0) {
        want_type = "cpap.press"; hz_x10 = 250; expected_ch = 1;
    } else if (pl > 12 && strcmp(path + pl - 12, "_flow_mm.snt") == 0) {
        want_type = "cpap.flow_mm"; hz_x10 = 10; expected_ch = 2;
        if (access(path, F_OK) != 0) {
            snprintf(alt_path, sizeof(alt_path), "%.*s_overview.snt", (int)(pl - 12), path);
            open_path = alt_path;
        }
    } else if (pl > 8 && strcmp(path + pl - 8, "_sa2.snt") == 0) {
        want_type = "cpap.sa2"; hz_x10 = 10; expected_ch = 2;
        if (access(path, F_OK) != 0) {
            snprintf(alt_path, sizeof(alt_path), "%.*s_overview.snt", (int)(pl - 8), path);
            open_path = alt_path;
        }
    } else if (pl > 8 && strcmp(path + pl - 8, "_pld.snt") == 0) {
        want_type = "cpap.pld"; hz_x10 = 5; expected_ch = 12;
        if (access(path, F_OK) != 0) {
            snprintf(alt_path, sizeof(alt_path), "%.*s_overview.snt", (int)(pl - 8), path);
            open_path = alt_path;
        }
    }

    if (want_type && snt4_file_is_gzip(open_path)) {
        snt4_reader_t *r = snt4_reader_open(open_path);
        if (!r) return false;
        const snt4_stream_info_t *si = snt4_reader_find_stream_by_type(r, want_type);
        uint32_t total = 0;
        int16_t *out = NULL;
        int64_t start_ms = 0;
        bool err = false;
        snt4_record_t rec;
        while (snt4_reader_next(r, &rec) > 0) {
            if (rec.type == SNT4_REC_SCHEMA && rec.stream &&
                strcmp(rec.stream->stream_type, want_type) == 0) {
                si = rec.stream;
            }
            if (rec.type != SNT4_REC_DATA_BLOCK || !rec.stream ||
                strcmp(rec.stream->stream_type, want_type) != 0)
                continue;
            if (start_ms == 0 && rec.block.start_epoch_us > 0)
                start_ms = rec.block.start_epoch_us / 1000LL;
            uint32_t ns = rec.block.n_samples;
            if (ns == 0) continue;
            int nch = rec.stream->n_channels;
            int16_t *tmp = malloc((size_t)nch * ns * sizeof(int16_t));
            int16_t *grown = realloc(out, ((size_t)total + ns) * nch * sizeof(int16_t) + 2);
            if (!tmp || !grown) { free(tmp); free(grown); err = true; break; }
            out = grown;
            void *ptrs[SNT4_MAX_CHANNELS];
            for (int c = 0; c < nch; c++) ptrs[c] = tmp + (size_t)c * ns;
            if (snt4_reader_decode_all(&rec, ptrs, nch) != 0) {
                free(tmp); err = true; break;
            }
            for (uint32_t i = 0; i < ns; i++)
                for (int c = 0; c < nch; c++)
                    out[((size_t)total + i) * nch + c] = ((const int16_t *)ptrs[c])[i];
            total += ns;
            free(tmp);
        }
        if (snt4_reader_had_error(r)) err = true;
        int final_ch = si ? si->n_channels : expected_ch;
        snt4_reader_close(r);
        if (err) { free(out); return false; }
        h->magic = SNT_MAGIC;
        h->version = SNT_VERSION;
        h->n_channels = (uint8_t)final_ch;
        h->sample_bytes = 2;
        h->sample_hz_x10 = hz_x10;
        h->start_epoch_ms = start_ms;
        h->sample_count = total;
        *data = out;
        return true;
    }

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fread(h, 1, sizeof(*h), f) != sizeof(*h)) { fclose(f); return false; }
    size_t n = (size_t)h->sample_count * h->n_channels;
    *data = malloc(n * 2 + 2);
    if (!*data) { fclose(f); return false; }
    if (n && fread(*data, 2, n, f) != n) {
        fclose(f);
        free(*data);
        *data = NULL;
        memset(h, 0, sizeof(*h));
        return false;
    }
    fclose(f);
    return true;
}

static char *read_events_text(const char *events_path)
{
    char *t = read_text(events_path);
    if (t) return t;
    size_t pl = strlen(events_path);
    if (pl <= 11 || strcmp(events_path + pl - 11, "_events.snt") != 0) return NULL;
    char ov[700];
    snprintf(ov, sizeof(ov), "%.*s_overview.snt", (int)(pl - 11), events_path);
    if (!snt4_file_is_gzip(ov)) return NULL;
    snt4_reader_t *r = snt4_reader_open(ov);
    if (!r) return NULL;
    size_t len = 0, cap = 4096;
    char *buf = malloc(cap);
    if (!buf) { snt4_reader_close(r); return NULL; }
    buf[0] = '\0';
    snt4_record_t rec;
    while (snt4_reader_next(r, &rec) > 0) {
        if (rec.type != SNT4_REC_EVENT_BLOCK || !rec.payload || rec.payload_len == 0)
            continue;
        while (len + rec.payload_len + 2 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); snt4_reader_close(r); return NULL; }
            buf = nb;
        }
        memcpy(buf + len, rec.payload, rec.payload_len);
        len += rec.payload_len;
        buf[len] = '\0';
    }
    snt4_reader_close(r);
    return buf;
}

/* cJSON_Parse(NULL input) would crash — read+parse+free in one helper. */
static cJSON *parse_json_file(const char *path)
{
    char *t = read_text(path);
    cJSON *j = t ? cJSON_Parse(t) : NULL;
    free(t);
    return j;
}

static char p_buf[700];

/* ── Fixture builders ──────────────────────────────────────────────── */

/* Session fixtures.  Filenames carry the session's device-civil prefix;
 * the fixture header startdate/starttime is derived from (y,mo,d) +
 * the time args so header and filename agree like a real card.
 * noon-day label for 2024-01-15 22:10 UTC → 20240115. */
static const char *DAY = "20240115";
static const char *IMPORT_DIR = SD_IMPORT_DIR;
static char DATALOG_DAY[128];

static int16_t  brp_flow[3 * 25];   /* rdur=1s, spr=25, 3 records */
static int16_t  brp_press[3 * 25];
static int16_t  sa2_pulse[3], sa2_spo2[3];
static int16_t  pld_mask[3], pld_leak[3];

static void build_session_dir(const char *dir, const char *ts_wave,
                              const char *ts_eve, bool with_sa2,
                              int y, int mo, int d)
{
    mkpath(dir);
    /* Header clock = filename clock (ts_* are "YYYYMMDD_HHMMSS") so the
     * fixtures stay self-consistent for non-evening start times. */
    int wh = 22, wm = 10, ws = 7, eh = 22, em = 10, es = 0;
    sscanf(ts_wave + 9, "%2d%2d%2d", &wh, &wm, &ws);
    sscanf(ts_eve + 9, "%2d%2d%2d", &eh, &em, &es);
    for (int i = 0; i < 75; i++) brp_flow[i] = (int16_t)(i * 10);
    for (int i = 0; i < 75; i++) brp_press[i] = (int16_t)(100 + i);
    sa2_pulse[0] = 62; sa2_pulse[1] = -1; sa2_pulse[2] = 64;
    sa2_spo2[0] = 97;  sa2_spo2[1] = 96; sa2_spo2[2] = -1;
    for (int i = 0; i < 3; i++) { pld_mask[i] = 110 + i; pld_leak[i] = 20 + i; }

    const fx_sig_t brp_s[] = {
        { "Flow.40ms", "L/s", -2.0, 3.0, -1000, 1500, 25, brp_flow, NULL, 0 },
        { "Press.40ms", "cmH2O", 0.0, 40.0, 0, 2000, 25, brp_press, NULL, 0 },
    };
    char p[640];
    snprintf(p, sizeof(p), "%s/%s_BRP.edf", dir, ts_wave);
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 y, mo, d, wh, wm, ws, "", "1", 3, 3, brp_s, 2, 0);

    if (with_sa2) {
        const fx_sig_t sa2_s[] = {
            { "Pulse.1s", "bpm", 0.0, 300.0, 0, 300, 1, sa2_pulse, NULL, 0 },
            { "SpO2.1s", "%", 0.0, 100.0, 0, 100, 1, sa2_spo2, NULL, 0 },
        };
        snprintf(p, sizeof(p), "%s/%s_SA2.edf", dir, ts_wave);
        fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                     y, mo, d, wh, wm, ws, "", "1", 3, 3, sa2_s, 2, 0);
    }

    const fx_sig_t pld_s[] = {
        { "MaskPress.2s", "cmH2O", 0.0, 40.0, 0, 2000, 1, pld_mask, NULL, 0 },
        { "Press.2s", "cmH2O", 0.0, 50.0, 0, 2500, 1, pld_mask, NULL, 0 },
        { "EprPress.2s", "cmH2O", 0.0, 30.0, 0, 1500, 1, pld_mask, NULL, 0 },
        { "Leak.2s", "L/s", 0.0, 2.0, 0, 100, 1, pld_leak, NULL, 0 },
        { "RespRate.2s", "bpm", 0.0, 90.0, 0, 450, 1, pld_mask, NULL, 0 },
        { "TidVol.2s", "L", 0.0, 4.0, 0, 200, 1, pld_mask, NULL, 0 },
        { "MinVent.2s", "L/min", 0.0, 30.0, 0, 240, 1, pld_mask, NULL, 0 },
        { "Snore.2s", "", 0.0, 5.0, 0, 250, 1, pld_mask, NULL, 0 },
        { "FlowLim.2s", "", 0.0, 1.0, 0, 100, 1, pld_leak, NULL, 0 },
    };
    snprintf(p, sizeof(p), "%s/%s_PLD.edf", dir, ts_wave);
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 y, mo, d, wh, wm, ws, "", "1", 3, 3, pld_s, 9, 0);

    /* EVE.edf — real ResMed structure (record duration 0.00, one record per
     * annotation): "Recording starts", +2.1s Obstructive Apnea 9.4s,
     * +5.0 Hypopnea 10s.  (Adjacent-literal splits after \x15/\x14 — a
     * digit or hex char right after the escape would extend it.) */
    static const char e0[] = "+0\x15" "0\x14" "Recording starts\x14\x00";
    static const char e1[] = "+2.1\x15" "9.4\x14" "Obstructive Apnea\x14\x00";
    static const char e2[] = "+5.0\x15" "10\x14" "Hypopnea\x14\x00";
    const char *const eve_a[] = { e0, e1, e2 };
    const int eve_l[] = { (int)sizeof(e0) - 1, (int)sizeof(e1) - 1,
                          (int)sizeof(e2) - 1 };
    snprintf(p, sizeof(p), "%s/%s_EVE.edf", dir, ts_eve);
    fx_write_real_ann(p, y, mo, d, eh, em, es, eve_a, eve_l, 3);

    snprintf(p, sizeof(p), "%s/%s_CSL.edf", dir, ts_eve);
    /* CSL.edf — one CSR window, same real structure */
    static const char c1[] = "+1.0\x14" "CSR Start\x14\x00";
    static const char c2[] = "+2.0\x14" "CSR End\x14\x00";
    const char *const csl_a[] = { e0, c1, c2 };
    const int csl_l[] = { (int)sizeof(e0) - 1, (int)sizeof(c1) - 1,
                          (int)sizeof(c2) - 1 };
    fx_write_real_ann(p, y, mo, d, eh, em, es, csl_a, csl_l, 3);
}

static void set_fixture_recording_id(const char *dir, const char *rec_id)
{
    DIR *d = opendir(dir);
    struct dirent *entry;
    CHECK(d != NULL, "open fixture directory");
    if (!d) return;
    while ((entry = readdir(d)) != NULL) {
        size_t len = strlen(entry->d_name);
        if (len < 4 || strcasecmp(entry->d_name + len - 4, ".edf")) continue;
        char path[800], field[80];
        snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        FILE *f = fopen(path, "r+b");
        CHECK(f != NULL, "open fixture EDF header");
        if (!f) continue;
        fx_field(field, sizeof(field), rec_id);
        CHECK(fseek(f, 88, SEEK_SET) == 0 && fwrite(field, 1, sizeof(field), f) == sizeof(field),
              "write fixture EDF recording identity");
        fclose(f);
    }
    closedir(d);
}

static bool s_fixture_mask_2210;
static void fixture_mask_2210(const char *serial, const char *family);

static void fresh_tree(void)
{
    rmtree(SD_MOUNT_POINT);
    mkpath(SD_IMPORT_DIR);
    mkpath(SD_STREAMS_DIR);
    mkpath(SD_SUMMARIES_DIR);
    mkpath(DATALOG_DAY);
    if (s_fixture_mask_2210)
        fixture_mask_2210("22199999999", "AS11");
}

static void fixture_mask_2210(const char *serial, const char *family)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/20240115.native.mask-intervals.json",
             SD_SUMMARIES_DIR);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "create synthetic native mask evidence");
    if (!f) return;
    fprintf(f, "{\"day\":\"20240115\",\"serial\":\"%s\","
               "\"family\":\"%s\",\"complete\":true,\"pairs\":[[610,700]]}",
            serial, family);
    fclose(f);
}

/* Runs process_next until NOT_FOUND; returns last unit. */
static edf_import_unit_t drain(edf_import_ctx_t *c, int *units)
{
    edf_import_unit_t u, tot = {0};
    *units = 0;
    while (edf_import_process_next(c, &u) == ESP_OK) {
        tot.sessions_imported += u.sessions_imported;
        tot.sessions_skipped  += u.sessions_skipped;
        tot.sessions_failed   += u.sessions_failed;
        tot.deferred_association += u.deferred_association;
        tot.deferred_identity += u.deferred_identity;
        tot.deferred_frozen += u.deferred_frozen;
        tot.deferred_conflict += u.deferred_conflict;
        tot.deferred_capacity += u.deferred_capacity;
        tot.deferred_inflight += u.deferred_inflight;
        tot.files_consumed    += u.files_consumed;
        tot.files_rejected    += u.files_rejected;
        tot.spools_written    += u.spools_written;
        tot.settings_written  += u.settings_written;
        if (u.day_label[0]) memcpy(tot.day_label, u.day_label, 9);
        if (u.day2_label[0]) memcpy(tot.day2_label, u.day2_label, 9);
        (*units)++;
        if (*units > 40) break;   /* safety: no infinite inbox */
    }
    return tot;
}

static bool fail_empty_flow_open;
FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (fail_empty_flow_open && strstr(path, "_flow.snt.part") && !strcmp(mode, "wb")) {
        errno = EIO;
        return NULL;
    }
    return __real_fopen(path, mode);
}

/* ── phase a: full session, AS11 layout ────────────────────────────── */
static void phase_a(void)
{
    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);

    edf_import_ctx_t *c = edf_import_ctx_create();
    CHECK(c != NULL, "ctx create");
    CHECK(edf_import_pending(), "inbox should be pending");

    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(units == 1, "one unit expected");
    CHECK(t.sessions_imported == 1, "1 session imported");
    CHECK(t.sessions_failed == 0, "no failures");
    CHECK(t.files_consumed == 5, "committed sources are consumed");
    CHECK(!edf_import_pending(), "inbox fully drained");

    /* Session id = eve start (2024-01-15 22:10:00 UTC) → 1705356600000 */
    const char *id = "20240115_221000";
    char p[700];

    /* manifest */
    snprintf(p, sizeof(p), "%s/%s/%s_session.json", SD_STREAMS_DIR, DAY, id);
    cJSON *m = parse_json_file(p);
    CHECK(m != NULL, "manifest parses");
    if (m) {
        cJSON *v;
        CHECK((v = cJSON_GetObjectItem(m, "start_epoch_ms")) &&
              (int64_t)v->valuedouble == 1705356600000LL, "start_epoch_ms");
        /* wav files span 22:10:07 + 3 s → session ends 22:10:10 */
        CHECK((v = cJSON_GetObjectItem(m, "end_epoch_ms")) &&
              (int64_t)v->valuedouble == 1705356600000LL + 10000,
              "end_epoch_ms");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m, "pre_gated")), "pre_gated");
        CHECK((v = cJSON_GetObjectItem(m, "waveform_offset_ms")) &&
              (int64_t)v->valuedouble == 7000, "waveform_offset_ms 7000");
        CHECK((v = cJSON_GetObjectItem(m, "clock_drift_ms")) &&
              (int64_t)v->valuedouble == 0, "drift 0");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m, "clock_drift_valid")),
              "drift not valid");
        v = cJSON_GetObjectItem(m, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "file_import"), "drift source");
        v = cJSON_GetObjectItem(m, "import_source");
        CHECK(v && !strcmp(v->valuestring, "file_import"), "import source");
        CHECK((v = cJSON_GetObjectItem(m, "brp_samples")) &&
              (int)v->valuedouble == 75, "brp_samples=75");
        /* start_iso / end_iso are LOCAL civil strings (localtime_r) —
         * "YYYY-MM-DDTHH:MM:SS" (19 chars, no Z, no millis).  The old
         * imp_dev_to_iso format was "...SS.mmmZ" — catch a regression
         * by shape and by exact value against localtime_r. */
        v = cJSON_GetObjectItem(m, "start_iso");
        CHECK(v && cJSON_IsString(v) && strlen(v->valuestring) == 19 &&
              v->valuestring[10] == 'T' && v->valuestring[16] == ':',
              "start_iso is local civil (no Z, no millis)");
        if (v && cJSON_IsString(v)) {
            time_t tt = (time_t)(1705356600000LL / 1000);
            struct tm lt;
            char want[32];
            localtime_r(&tt, &lt);
            strftime(want, sizeof(want), "%Y-%m-%dT%H:%M:%S", &lt);
            CHECK(!strcmp(v->valuestring, want), "start_iso localtime value");
        }
        v = cJSON_GetObjectItem(m, "end_iso");
        if (v && cJSON_IsString(v)) {
            time_t tt = (time_t)((1705356600000LL + 10000) / 1000);
            struct tm lt;
            char want[32];
            localtime_r(&tt, &lt);
            strftime(want, sizeof(want), "%Y-%m-%dT%H:%M:%S", &lt);
            CHECK(!strcmp(v->valuestring, want), "end_iso localtime value");
        } else {
            CHECK(false, "end_iso present");
        }
        /* Evidence contract: the deleted cross-stem wave source survives
         * as a recorded stem under import_sources. */
        cJSON *srcs = cJSON_GetObjectItem(m, "import_sources");
        CHECK(srcs && cJSON_IsObject(srcs), "import_sources recorded");
        if (srcs) {
            cJSON *brp = cJSON_GetObjectItem(srcs, "brp");
            CHECK(brp && cJSON_IsString(brp) && brp->valuestring &&
                  strstr(brp->valuestring, "20240115_221007"),
                  "cross-stem wave recorded as evidence");
        }
        cJSON_Delete(m);
    }

    /* flow.snt — 1ch 25Hz, 75 samples, phys×100 from L/s.
     * dig 0 → phys 0.00 → 0; dig 10 → 0.02 → 2. */
    snt_header_t h; int16_t *d;
    snprintf(p, sizeof(p), "%s/%s/%s_flow.snt", SD_STREAMS_DIR, DAY, id);
    CHECK(snt_read(p, &h, &d), "flow.snt readable");
    if (h.magic == SNT_MAGIC) {
        CHECK(h.version == 2 && h.n_channels == 1 && h.sample_hz_x10 == 250,
              "flow header");
        CHECK(h.sample_count == 75, "flow count");
        CHECK(d[0] == 0 && d[1] == 2, "flow values");
        CHECK(h.start_epoch_ms == 1705356600000LL + 7000, "flow start=wav");
    }
    free(d);

    /* press.snt — phys 0-40, dig 0-2000: dig=100 → 2.0 → 200 */
    snprintf(p, sizeof(p), "%s/%s/%s_press.snt", SD_STREAMS_DIR, DAY, id);
    CHECK(snt_read(p, &h, &d), "press.snt readable");
    CHECK(d && h.sample_count == 75 && d[0] == 200 && d[1] == 202, "press values");
    free(d);

    /* flow_mm.snt — 2ch 1Hz minmax over each 25-sample second.
     * second 0: dig 0..240 → phys 0.00..0.48 → mm [0, 48] */
    snprintf(p, sizeof(p), "%s/%s/%s_flow_mm.snt", SD_STREAMS_DIR, DAY, id);
    CHECK(snt_read(p, &h, &d), "flow_mm.snt readable");
    CHECK(h.n_channels == 2 && h.sample_hz_x10 == 10 && h.sample_count == 3,
          "flow_mm header");
    CHECK(d && d[0] == 0 && d[1] == 48, "flow_mm sec0");
    free(d);

    /* sa2.snt — stored = phys×100; dig -1 → INT16_MIN */
    snprintf(p, sizeof(p), "%s/%s/%s_sa2.snt", SD_STREAMS_DIR, DAY, id);
    CHECK(snt_read(p, &h, &d), "sa2.snt readable");
    CHECK(h.n_channels == 2 && h.sample_count == 3, "sa2 header");
    CHECK(d && d[0] == 6200 && d[1] == 9700, "sa2 frame0");
    CHECK(d && d[2] == INT16_MIN && d[5] == INT16_MIN, "sa2 missing → sentinel");
    free(d);

    /* pld.snt — 12ch, MaskPress dig 110 → phys 2.20 → 220;
     * Leak dig 20 → 0.4 → 40; FlowLim (ch10) dig 20 → 0.2 → 20;
     * channels 7,8,11 absent from a 9-signal AS11 PLD → 0 */
    snprintf(p, sizeof(p), "%s/%s/%s_pld.snt", SD_STREAMS_DIR, DAY, id);
    CHECK(snt_read(p, &h, &d), "pld.snt readable");
    CHECK(h.n_channels == 12 && h.sample_hz_x10 == 5 && h.sample_count == 3,
          "pld header");
    CHECK(d && d[0] == 220 && d[3] == 40 && d[10] == 20, "pld mapped channels");
    CHECK(d && d[7] == 0 && d[8] == 0 && d[11] == 0, "pld absent channels zero");
    free(d);

    /* events.snt — synthetic therapy + mask window + 2 respiratory + 2 CSR */
    snprintf(p, sizeof(p), "%s/%s/%s_events.snt", SD_STREAMS_DIR, DAY, id);
    char *ev = read_events_text(p);
    CHECK(ev != NULL, "events.snt readable");
    if (ev) {
        CHECK(strstr(ev, "\"TherapyStart\""), "TherapyStart present");
        CHECK(strstr(ev, "\"MaskOn\"") && strstr(ev, "\"MaskOff\""),
              "mask window");
        CHECK(strstr(ev, "\"ObstructiveApneaEnd\""), "OSA mapped");
        CHECK(strstr(ev, "\"HypopneaEnd\""), "Hypopnea mapped");
        CHECK(strstr(ev, "\"CsrStart\"") && strstr(ev, "\"CsrEnd\""), "CSR");
        /* onset 22:10:00+2.1s → reportTime 22:10:02.100 */
        CHECK(strstr(ev, "2024-01-15T22:10:02.100Z"), "onset timestamp");
        free(ev);
    }

    /* Different stems joined by native evidence are recorded in the
     * manifest — the staged originals are consumed on commit. */
    snprintf(p, sizeof(p), "%s/%s/20240115_221007_BRP.edf", DATALOG_DAY, DAY);
    CHECK(!file_exists(p), "cross-stem waveform source consumed");
    edf_import_ctx_destroy(c);
    printf("phase a OK (%d checks)\n", g_checks);
}

/* ── phase b: AS10 path — day dir, .tgt ident, no SA2 ──────────────── */
static void phase_b(void)
{
    fresh_tree();
    /* AS10-style: IMPORT/<day>/ with BRP+PLD+SAD(no oximeter sigs? — no,
     * simply absent SA2/SAD entirely) */
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", IMPORT_DIR, DAY);
    mkpath(dir);

    /* Identification.tgt — AS10 hex-coded fields */
    char tp[700];
    snprintf(tp, sizeof(tp), "%s/Identification.tgt", IMPORT_DIR);
    FILE *f = fopen(tp, "w");
    fputs("#SRN 22161122334\n#PNA AirSense_10_AutoSet\n#PCD 37028\n"
          "#MID 0018\n#VID 0001\n#CID 000F\n#SID SX474-0601\n#RGN E\n", f);
    fclose(f);

    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    fixture_mask_2210("22161122334", "AS10");

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(units == 2, "root pass + day unit");
    CHECK(t.sessions_imported == 1, "1 session");
    CHECK(t.files_consumed == 4, "committed sources consumed");

    const char *id = "20240115_221000";
    char p[700];

    /* AS10 ident → flat _ident.json, family recorded in manifest */
    snprintf(p, sizeof(p), "%s/%s/%s_ident.json", SD_STREAMS_DIR, DAY, id);
    cJSON *ij = parse_json_file(p);
    CHECK(ij != NULL, "ident.json written");
    if (ij) {
        cJSON *s = cJSON_GetObjectItem(ij, "SerialNumber");
        CHECK(s && !strcmp(s->valuestring, "22161122334"), "SRN from .tgt");
        cJSON *m = cJSON_GetObjectItem(ij, "PlatformIdentifier");
        CHECK(m && (int)m->valuedouble == 0x18, "MID hex 0x18 → 24");
        s = cJSON_GetObjectItem(ij, "ProductName");
        CHECK(s && strstr(s->valuestring, "AirSense 10"), "PNA underscores");
        cJSON_Delete(ij);
    }
    snprintf(p, sizeof(p), "%s/%s/%s_session.json", SD_STREAMS_DIR, DAY, id);
    cJSON *mj = parse_json_file(p);
    if (mj) {
        cJSON *v = cJSON_GetObjectItem(mj, "source_device_family");
        CHECK(v && !strcmp(v->valuestring, "AS10"), "family AS10");
        cJSON_Delete(mj);
    }

    /* missing SA2 → all-missing 1 Hz stream covering the 3 s session */
    snt_header_t h; int16_t *d;
    snprintf(p, sizeof(p), "%s/%s/%s_sa2.snt", SD_STREAMS_DIR, DAY, id);
    CHECK(snt_read(p, &h, &d), "sa2.snt exists despite missing SA2.edf");
    CHECK(d && h.sample_count == 3 && d[0] == INT16_MIN && d[1] == INT16_MIN &&
          d[3] == INT16_MIN, "sa2 all-missing fill");
    free(d);

    /* .tgt consumed */
    CHECK(!file_exists(tp), "Identification.tgt deleted");
    edf_import_ctx_destroy(c);
    printf("phase b OK (%d checks)\n", g_checks);
}

/* ── phase c: torn tail — clamp + CRC gating ───────────────────────── */
static void phase_c(void)
{
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    mkpath(dir);

    int16_t flow[3 * 25];
    for (int i = 0; i < 75; i++) flow[i] = (int16_t)(i);
    const fx_sig_t s[] = {
        { "Flow.40ms", "L/s", -2.0, 3.0, -1000, 1500, 25, flow, NULL, 0 },
    };
    char p[700];
    snprintf(p, sizeof(p), "%s/20240115_221000_BRP.edf", dir);
    /* A growing file whose header promises more data must remain staged. */
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 0, "", "1", 99, 3, s, 1, 733);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 0 && file_exists(p),
          "incomplete source remains staged");
    edf_import_ctx_destroy(c);

    /* A complete 17-record file with bad trailing CRCs keeps their positions
     * as missing samples rather than importing arbitrary bytes. */
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 0, "", "1", 17, 3, s, 1, 14 * 52);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1 && t.sessions_failed == 0,
          "complete source imports");

    snprintf(p, sizeof(p), "%s/%s/20240115_221000_flow.snt",
             SD_STREAMS_DIR, DAY);
    snt_header_t h; int16_t *d;
    CHECK(snt_read(p, &h, &d), "flow.snt readable");
    CHECK(h.sample_count == 17 * 25, "17 record slots kept positional");
    /* dig 74 → phys = -2 + (74+1000)·5/2500 = 0.148 → stored 15 */
    CHECK(d && d[74] == 15, "last good sample");
    CHECK(d && d[75] == INT16_MIN && d[424] == INT16_MIN, "CRC junk → missing");
    free(d);
    edf_import_ctx_destroy(c);
    printf("phase c OK (%d checks)\n", g_checks);
}

/* ── phase d: TAL annotation fidelity ──────────────────────────────── */
static void phase_d(void)
{
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    mkpath(dir);

    /* Events covering every mapped label + one unknown + "Recording starts" */
    static const char tal[] =
        "+0\x14\x14\x00"
        "+0.5\x15\x38\x14" "Obstructive Apnea\x14\x00"
        "+3.0\x15\x39\x14" "Central Apnea\x14\x00"
        "+6.0\x15\x31\x32\x14" "Hypopnea\x14\x00"
        "+8.0\x15\x35\x14" "Arousal\x14\x00"
        "+9.0\x15\x36\x14" "RERA\x14\x00"
        "+11.0\x15\x37\x14" "Unclassified Apnea\x14\x00"
        "+13.0\x14" "Recording starts\x14\x00"
        "+14.0\x14" "RubbishLabel\x14\x00";
    const fx_sig_t eve_s[] = {
        { "EDF Annotations", "", -32768.0, 32767.0, -32768, 32767, 200,
          NULL, tal, (int)sizeof(tal) - 1 },
    };
    char p[700];
    snprintf(p, sizeof(p), "%s/20240115_221000_EVE.edf", dir);
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 0, "EDF+D", "1", 1, 1, eve_s, 1, 0);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "eve-only session imports");

    snprintf(p, sizeof(p), "%s/%s/20240115_221000_events.snt",
             SD_STREAMS_DIR, DAY);
    char *ev = read_events_text(p);
    CHECK(ev != NULL, "events readable");
    if (ev) {
        CHECK(strstr(ev, "\"ObstructiveApneaEnd\""), "OSA");
        CHECK(strstr(ev, "\"CentralApneaEnd\""), "CA");
        CHECK(strstr(ev, "\"HypopneaEnd\""), "H");
        CHECK(strstr(ev, "\"ReraEnd\""), "Arousal→Rera");
        CHECK(strstr(ev, "\"ApneaEnd\""), "unclassified→Apnea");
        CHECK(!strstr(ev, "Recording starts"), "Recording starts skipped");
        CHECK(!strstr(ev, "RubbishLabel"), "unknown label skipped");
        /* RERA+Arousal both map to ReraEnd — count event occurrences */
        int n = 0;
        for (char *q = ev; (q = strstr(q, "\"event\":\"ReraEnd\"")); q++) n++;
        CHECK(n == 2, "two ReraEnd events");
        free(ev);
    }
    edf_import_ctx_destroy(c);
    printf("phase d OK (%d checks)\n", g_checks);
}

/* ── phase e: SomnoBridge drift sidecar ────────────────────────────── */
static void phase_e(void)
{
    s_fixture_mask_2210 = true;
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    /* drift = +214000 ms measured by the bridge */
    char dp[700];
    snprintf(dp, sizeof(dp), "%s/_bridge_drift.json", dir);
    FILE *f = fopen(dp, "w");
    fputs("{\"source_of_truth\":{\"clock_drift_ms\":\"214000\",\"half_ms\":300,"
          "\"quality\":\"qualified\",\"basis\":\"anchor\",\"generation\":4},"
          "\"estimate\":{\"has_drift\":true,\"clock_drift_ms\":\"214200\","
          "\"half_ms\":900}}", f);
    fclose(f);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "session imported");

    /* Session id is in the drifted (NTP) domain: 22:10:00 + 214 s → 221334 */
    char p[700];
    snprintf(p, sizeof(p), "%s/%s/20240115_221334_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m = parse_json_file(p);
    CHECK(m != NULL, "manifest parses");
    if (m) {
        cJSON *v;
        CHECK((v = cJSON_GetObjectItem(m, "clock_drift_ms")) &&
              (int64_t)v->valuedouble == 214000, "drift = 214000");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m, "clock_drift_valid")),
              "sot → valid");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m, "clock_drift_usable")),
              "sot → usable");
        v = cJSON_GetObjectItem(m, "clock_drift_source");
        CHECK(v && !strncmp(v->valuestring, "somnobridge_", 12),
              "somnobridge source");
        v = cJSON_GetObjectItem(m, "import_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge"), "import source");
        v = cJSON_GetObjectItem(m, "somnobridge_drift");
        CHECK(v && cJSON_IsObject(v), "sidecar embedded");
        /* start_epoch_ms = eve_dev + drift → 1705356600000+214000 */
        v = cJSON_GetObjectItem(m, "start_epoch_ms");
        CHECK(v && (int64_t)v->valuedouble == 1705356600000LL + 214000,
              "drifted start");
        cJSON_Delete(m);
    }
    CHECK(!file_exists(dp), "sidecar consumed with fully-drained group");
    edf_import_ctx_destroy(c);

    /* estimate-only sidecar → valid=false, usable iff half_ms ≤ 5000 */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"has_drift\":true,\"clock_drift_ms\":\"3000\","
          "\"half_ms\":800}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_221003_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m2 = parse_json_file(p);
    if (m2) {
        cJSON *v = cJSON_GetObjectItem(m2, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 3000, "estimate drift used");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m2, "clock_drift_valid")),
              "estimate → not valid");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m2, "clock_drift_usable")),
              "estimate ±800ms → usable");
        cJSON_Delete(m2);
    }
    edf_import_ctx_destroy(c);

    /* estimate with half_ms > 5000 → NOT usable: drift stays 0, session id
     * and epochs are unshifted, but the sidecar is still preserved. */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"has_drift\":true,\"clock_drift_ms\":\"3000\","
          "\"half_ms\":15000}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m3 = parse_json_file(p);
    CHECK(m3 != NULL, "unusable-estimate manifest parses");
    if (m3) {
        cJSON *v = cJSON_GetObjectItem(m3, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 0,
              "unusable estimate → drift 0");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m3, "clock_drift_valid")),
              "unusable estimate → not valid");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m3, "clock_drift_usable")),
              "estimate ±15s → not usable");
        v = cJSON_GetObjectItem(m3, "start_epoch_ms");
        CHECK(v && (int64_t)v->valuedouble == 1705356600000LL,
              "unusable estimate → unshifted start");
        v = cJSON_GetObjectItem(m3, "somnobridge_drift");
        CHECK(v && cJSON_IsObject(v), "unusable sidecar still embedded");
        cJSON_Delete(m3);
    }
    edf_import_ctx_destroy(c);

    /* ── schema-5 envelope shapes (SomnoBridge update6) ── */

    /* sot as interval_ms (no scalar clock_drift_ms) → midpoint used */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"source_of_truth\":{\"selected_view\":\"current_session_estimate\","
          "\"quality\":\"qualified\",\"interval_ms\":[213500,214500],"
          "\"accuracy_half_ms\":500,\"reference_at_ms\":1705357000000}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_221334_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m4 = parse_json_file(p);
    CHECK(m4 != NULL, "schema-5 sot manifest parses");
    if (m4) {
        cJSON *v = cJSON_GetObjectItem(m4, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 214000,
              "interval midpoint drift");
        v = cJSON_GetObjectItem(m4, "clock_drift_half_ms");
        CHECK(v && (int64_t)v->valuedouble == 500, "sot half recorded");
        v = cJSON_GetObjectItem(m4, "clock_drift_measured_at_ms");
        CHECK(v && (int64_t)v->valuedouble == 1705357000000LL,
              "sot reference_at");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m4, "clock_drift_valid")),
              "sot valid");
        v = cJSON_GetObjectItem(m4, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge_qualified"),
              "sot source = qualified");
        cJSON_Delete(m4);
    }
    edf_import_ctx_destroy(c);

    /* best_available_offset previous-session fallback → -480000 ms */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"best_available_offset\":{\"selected_view\":"
          "\"previous_session_fallback\",\"quality\":\"provisional\","
          "\"interval_ms\":[-480500,-479500],\"accuracy_half_ms\":500,"
          "\"reference_at_ms\":1705356400000}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_220200_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m5 = parse_json_file(p);
    CHECK(m5 != NULL, "best-available manifest parses");
    if (m5) {
        cJSON *v = cJSON_GetObjectItem(m5, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -480000,
              "best_available drift -480s");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m5, "clock_drift_valid")),
              "best_available valid");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m5, "clock_drift_usable")),
              "best_available usable");
        v = cJSON_GetObjectItem(m5, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge_fallback"),
              "fallback view → fallback source");
        cJSON_Delete(m5);
    }
    edf_import_ctx_destroy(c);

    /* Fresh just-ended fallback (estimate.reference_at_ms == best.reference_at_ms
     * and measurement_reference_age_ms <= 15 min): use measurement_half_ms +
     * 100 ppm instead of the flat +1000 ms 24 h allowance; genuine older-day
     * fallback (mismatched reference_at_ms) keeps full accuracy_half_ms.   */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
          "\"clock_drift_ms\":-480000,\"accuracy_half_ms\":850,"
          "\"reference_at_ms\":1705356400000},"
          "\"best_available_offset\":{\"selected_view\":"
          "\"previous_session_fallback\",\"quality\":\"provisional\","
          "\"interval_ms\":[-481850,-478150],\"accuracy_half_ms\":1850,"
          "\"measurement_half_ms\":850,\"measurement_reference_age_ms\":300000,"
          "\"reference_at_ms\":1705356400000}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_220200_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m5b = parse_json_file(p);
    CHECK(m5b != NULL, "fresh-fallback manifest parses");
    if (m5b) {
        cJSON *v = cJSON_GetObjectItem(m5b, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -480000,
              "fresh fallback drift -480s");
        v = cJSON_GetObjectItem(m5b, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge_fallback"),
              "fresh fallback keeps somnobridge_fallback source");
        v = cJSON_GetObjectItem(m5b, "clock_drift_half_ms");
        CHECK(v && (int64_t)v->valuedouble == 880,
              "fresh fallback uses measurement_half + 100ppm (880ms)");
        cJSON_Delete(m5b);
    }
    edf_import_ctx_destroy(c);

    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
          "\"clock_drift_ms\":-480500,\"accuracy_half_ms\":900,"
          "\"reference_at_ms\":1705442800000},"
          "\"best_available_offset\":{\"selected_view\":"
          "\"previous_session_fallback\",\"quality\":\"provisional\","
          "\"interval_ms\":[-481850,-478150],\"accuracy_half_ms\":1850,"
          "\"measurement_half_ms\":850,\"measurement_reference_age_ms\":86400000,"
          "\"reference_at_ms\":1705356400000}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_220200_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m5c = parse_json_file(p);
    CHECK(m5c != NULL, "aged-fallback manifest parses");
    if (m5c) {
        cJSON *v = cJSON_GetObjectItem(m5c, "clock_drift_half_ms");
        CHECK(v && (int64_t)v->valuedouble == 1850,
              "aged fallback keeps full accuracy_half_ms (1850ms)");
        cJSON_Delete(m5c);
    }
    edf_import_ctx_destroy(c);

    /* completed_session_fallback eligible record → -481000 ms */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"completed_session_fallback\":{\"fallback_eligible\":true,"
          "\"adjusted_half_ms\":2300,\"record\":{\"clock_drift_ms\":"
          "\"-481000\",\"accuracy_half_ms\":1300,"
          "\"reference_at_ms\":1705356000000}}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_220159_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m6 = parse_json_file(p);
    CHECK(m6 != NULL, "completed-fallback manifest parses");
    if (m6) {
        cJSON *v = cJSON_GetObjectItem(m6, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -481000,
              "completed fallback drift");
        v = cJSON_GetObjectItem(m6, "clock_drift_half_ms");
        CHECK(v && (int64_t)v->valuedouble == 2300,
              "adjusted half used");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m6, "clock_drift_valid")),
              "completed fallback valid");
        cJSON_Delete(m6);
    }
    edf_import_ctx_destroy(c);

    /* estimate-only + confirmed device zone UTC-10 under a UTC host:
     * applied shift = -480000 + (0 - 36000)*1000 = -36480000 */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
          "\"clock_drift_ms\":\"-480000\",\"accuracy_half_ms\":1191,"
          "\"timezone_rule\":\"UTC-10\",\"timezone_confirmed\":true}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_120200_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m7 = parse_json_file(p);
    CHECK(m7 != NULL, "device-zone manifest parses");
    if (m7) {
        cJSON *v = cJSON_GetObjectItem(m7, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -36480000,
              "drift+zone applied");
        v = cJSON_GetObjectItem(m7, "device_tz_offset_s");
        CHECK(v && (int64_t)v->valuedouble == 36000,
              "device offset +10h");
        v = cJSON_GetObjectItem(m7, "device_tz_delta_ms");
        CHECK(v && (int64_t)v->valuedouble == -36000000,
              "zone delta -10h");
        v = cJSON_GetObjectItem(m7, "device_tz_rule");
        CHECK(v && !strcmp(v->valuestring, "UTC-10"),
              "device rule recorded");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m7, "clock_drift_valid")),
              "estimate not valid");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m7, "clock_drift_usable")),
              "estimate usable");
        cJSON_Delete(m7);
    }
    edf_import_ctx_destroy(c);

    /* unconfirmed device zone → zone delta NOT applied */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
          "\"clock_drift_ms\":\"-480000\",\"accuracy_half_ms\":1191,"
          "\"timezone_rule\":\"UTC-10\",\"timezone_confirmed\":false}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_220200_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m8 = parse_json_file(p);
    CHECK(m8 != NULL, "unconfirmed-zone manifest parses");
    if (m8) {
        cJSON *v = cJSON_GetObjectItem(m8, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -480000,
              "unconfirmed zone → drift only");
        CHECK(cJSON_GetObjectItem(m8, "device_tz_offset_s") == NULL,
              "no device offset field");
        CHECK(cJSON_GetObjectItem(m8, "device_tz_delta_ms") == NULL,
              "no zone delta field");
        cJSON_Delete(m8);
    }
    edf_import_ctx_destroy(c);

    /* unusable estimate (half 15000) but confirmed zone → zone delta
     * still applied, drift stays 0 */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
          "\"clock_drift_ms\":\"-480000\",\"accuracy_half_ms\":15000,"
          "\"timezone_rule\":\"UTC-10\",\"timezone_confirmed\":true}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_121000_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m9 = parse_json_file(p);
    CHECK(m9 != NULL, "zone-only manifest parses");
    if (m9) {
        cJSON *v = cJSON_GetObjectItem(m9, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -36000000,
              "zone-only shift");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m9, "clock_drift_usable")),
              "estimate not usable");
        cJSON_Delete(m9);
    }
    edf_import_ctx_destroy(c);

    /* poisoned drift magnitude (>24 h) → ignored entirely (RC1 bug) */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
          "\"clock_drift_ms\":\"-1793194135596\",\"accuracy_half_ms\":1191}}",
          f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m10 = parse_json_file(p);
    CHECK(m10 != NULL, "garbage-drift manifest parses");
    if (m10) {
        cJSON *v = cJSON_GetObjectItem(m10, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 0,
              "garbage drift → 0");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m10, "clock_drift_valid")),
              "garbage → not valid");
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(m10, "clock_drift_usable")),
              "garbage → not usable");
        v = cJSON_GetObjectItem(m10, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge_none"),
              "garbage → none source");
        v = cJSON_GetObjectItem(m10, "start_epoch_ms");
        CHECK(v && (int64_t)v->valuedouble == 1705356600000LL,
              "garbage → unshifted start");
        cJSON_Delete(m10);
    }
    edf_import_ctx_destroy(c);

    /* garbage sot must not shadow a valid lower tier (fallthrough) */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"source_of_truth\":{\"quality\":\"qualified\",\"interval_ms\":"
          "[-1793194135596,-1793194135000],\"accuracy_half_ms\":500},"
          "\"completed_session_fallback\":{\"fallback_eligible\":true,"
          "\"adjusted_half_ms\":1300,\"record\":{\"clock_drift_ms\":"
          "\"-480500\",\"accuracy_half_ms\":1300,"
          "\"reference_at_ms\":1705356000000}}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(p, sizeof(p), "%s/%s/20240115_220159_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *m11 = parse_json_file(p);
    CHECK(m11 != NULL, "fallthrough manifest parses");
    if (m11) {
        cJSON *v = cJSON_GetObjectItem(m11, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == -480500,
              "garbage sot → fallback tier");
        v = cJSON_GetObjectItem(m11, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge_fallback"),
              "fallback source");
        cJSON_Delete(m11);
    }
    edf_import_ctx_destroy(c);

    /* pending transport-error placeholder → the group defers instead of
     * committing drift=0; the settled record then imports with the real
     * drift applied.  (Regression: a one-shot GET_DRIFT timeout used to
     * bake a ~51-minute shift into every session of that day.) */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"schema\":5,\"pending\":true,\"reason\":\"transport_error\"}", f);
    fclose(f);
    c = edf_import_ctx_create();
    edf_import_unit_t pu;
    CHECK(edf_import_process_next(c, &pu) == ESP_OK && pu.deferred,
          "pending drift → unit deferred");
    CHECK(pu.sessions_imported == 0 && pu.sessions_failed == 0,
          "pending drift → nothing committed");
    CHECK(file_exists(dp), "pending sidecar kept staged");
    /* The real record lands — the same day now imports with drift. */
    f = fopen(dp, "w");
    fputs("{\"source_of_truth\":{\"clock_drift_ms\":\"214000\",\"half_ms\":300,"
          "\"quality\":\"qualified\",\"basis\":\"anchor\",\"generation\":4}}", f);
    fclose(f);
    edf_import_unit_t ru;
    CHECK(edf_import_process_next(c, &ru) == ESP_OK &&
          ru.sessions_imported == 1,
          "settled drift → session imported");
    snprintf(p, sizeof(p), "%s/%s/20240115_221334_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *mp = parse_json_file(p);
    CHECK(mp != NULL, "post-pending manifest parses");
    if (mp) {
        cJSON *v = cJSON_GetObjectItem(mp, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 214000,
              "settled drift applied after pending");
        cJSON_Delete(mp);
    }
    edf_import_ctx_destroy(c);

    /* A settled placeholder (bridge answered "nothing for this day")
     * imports immediately — drift 0 is the honest outcome. */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    f = fopen(dp, "w");
    fputs("{\"schema\":5,\"pending\":true,"
          "\"reason\":\"metadata_unavailable\"}", f);
    fclose(f);
    c = edf_import_ctx_create();
    edf_import_unit_t st = drain(c, &units);
    CHECK(st.sessions_imported == 1, "settled placeholder imports");
    snprintf(p, sizeof(p), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    cJSON *ms = parse_json_file(p);
    CHECK(ms != NULL, "settled-placeholder manifest parses");
    if (ms) {
        cJSON *v = cJSON_GetObjectItem(ms, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 0, "settled → drift 0");
        v = cJSON_GetObjectItem(ms, "clock_drift_source");
        CHECK(v && !strcmp(v->valuestring, "somnobridge_none"),
              "settled → none source");
        cJSON_Delete(ms);
    }
    edf_import_ctx_destroy(c);
    s_fixture_mask_2210 = false;
    printf("phase e OK (%d checks)\n", g_checks);
}

/* ── phase f: duplicates + id collision ────────────────────────────── */
static void phase_f(void)
{
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", true,
                      2024, 1, 15);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    drain(c, &units);
    edf_import_ctx_destroy(c);

    /* Re-drop identical files → duplicate detection consumes them */
    build_session_dir(dir, "20240115_221000", "20240115_221000", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 0, "no second import");
    CHECK(t.sessions_skipped == 1, "duplicate skipped");
    CHECK(t.files_consumed == 5, "duplicate sources consumed");
    edf_import_ctx_destroy(c);

    /* Same anchor, slightly different content → still the same session */
    build_session_dir(dir, "20240115_221000", "20240115_221000", false,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_skipped == 1, "same-start = duplicate");
    edf_import_ctx_destroy(c);

    /* Foreign session already occupying the id (a *different* session
     * whose start is >90 s away) → suffix _2 */
    fresh_tree();
    mkpath(DATALOG_DAY);
    char mpath[700];
    snprintf(mpath, sizeof(mpath), "%s/%s", SD_STREAMS_DIR, DAY);
    mkpath(mpath);
    snprintf(mpath, sizeof(mpath), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    FILE *f = fopen(mpath, "w");
    /* existing session at 22:06:40 — 200 s away → not a dup */
    fputs("{\"id\":\"20240115_221000\",\"start_epoch_ms\":1705356400000,"
          "\"end_epoch_ms\":1705356410000,\"clock_drift_ms\":0,"
          "\"clock_drift_valid\":true}", f);
    fclose(f);

    build_session_dir(dir, "20240115_221000", "20240115_221000", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "collision import proceeds");
    snprintf(p_buf, sizeof(p_buf), "%s/%s/20240115_221000_2_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(file_exists(p_buf), "suffixed _2 manifest written");
    edf_import_ctx_destroy(c);
    printf("phase f OK (%d checks)\n", g_checks);
}

/* Minimal protobuf walker: returns the varint value of field `want`
 * (wire 0), or -1 when absent.  Good enough to audit our own spool. */
static uint64_t pb_varint(const unsigned char *b, size_t n, size_t *i)
{
    uint64_t v = 0;
    int sh = 0;
    while (*i < n) {
        uint8_t c = b[(*i)++];
        v |= (uint64_t)(c & 0x7f) << sh;
        if (!(c & 0x80)) break;
        sh += 7;
    }
    return v;
}

static int64_t pb_find_varint(const unsigned char *b, size_t n, int want)
{
    size_t i = 0;
    while (i < n) {
        uint64_t tag = pb_varint(b, n, &i);
        int field = (int)(tag >> 3), wire = (int)(tag & 7);
        if (wire == 0) {
            uint64_t v = pb_varint(b, n, &i);
            if (field == want) return (int64_t)v;
        } else if (wire == 2) {
            i += (size_t)pb_varint(b, n, &i);
        } else if (wire == 5) {
            i += 4;
        } else if (wire == 1) {
            i += 8;
        } else {
            break;
        }
    }
    return -1;
}

/* Summary metrics are length-delimited submessages (outer field = metric
 * id, inner varints = percentile slots 1..5). */
static int64_t pb_find_nested_varint(const unsigned char *b, size_t n,
                                     int outer, int inner)
{
    size_t i = 0;
    while (i < n) {
        uint64_t tag = pb_varint(b, n, &i);
        int field = (int)(tag >> 3), wire = (int)(tag & 7);
        if (wire == 2) {
            uint64_t len = pb_varint(b, n, &i);
            if (field == outer)
                return pb_find_varint(b + i, (size_t)len, inner);
            i += (size_t)len;
        } else if (wire == 0) {
            (void)pb_varint(b, n, &i);
        } else if (wire == 5) {
            i += 4;
        } else if (wire == 1) {
            i += 8;
        } else {
            break;
        }
    }
    return -1;
}

static uint8_t *read_bin(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)len + 1);
    *n = fread(b, 1, (size_t)len, f);
    fclose(f);
    return b;
}

/* ── phase g: STR → spool + AS11 ident ─────────────────────────────── */
static void phase_g(void)
{
    fresh_tree();
    char legacy_path[700];
    snprintf(legacy_path, sizeof(legacy_path), "%s/20240115.settings.json", SD_SUMMARIES_DIR);
    FILE *legacy = fopen(legacy_path, "w");
    CHECK(legacy != NULL, "create legacy settings");
    if (legacy) { fputs("{\"legacy_marker\":true}", legacy); fclose(legacy); }
    /* AS11 Identification.json */
    char ip[700];
    snprintf(ip, sizeof(ip), "%s/Identification.json", IMPORT_DIR);
    FILE *f = fopen(ip, "w");
    fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{"
          "\"Product\":{\"SerialNumber\":\"22199876543\","
          "\"ProductName\":\"AirSense 11 AutoSet\","
          "\"PlatformIdentifier\":46,\"VariantIdentifier\":1},"
          "\"Software\":{\"SoftwareVersion\":\"SX566-0302\"}}}}", f);
    fclose(f);

    /* STR.edf — two consecutive day records in header/index order. */
    static int16_t str_date[2]  = { 19736, 19737 };
    static int16_t str_on[40]   = { 620, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                    630, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
    static int16_t str_off[40]  = { 1040, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                    1050, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
    static int16_t str_dur[2]   = { 420, 420 };
    static int16_t str_mode[2]  = { 1, 1 };     /* AutoSetProfile */
    static int16_t str_ahi[2]   = { 18, 23 };   /* spool raw = dig*10 */
    static int16_t str_oai[2]   = { 9, 11 };
    static int16_t str_mp[2]    = { 1100, 1080 };
    const fx_sig_t str_s[] = {
        { "Date",    "d",   0, 40000,   0, 40000, 1, str_date, NULL, 0 },
        { "MaskOn",  "min", -1, 1440,  -1, 1440, 20, str_on,   NULL, 0 },
        { "MaskOff", "min", -1, 1440,  -1, 1440, 20, str_off,  NULL, 0 },
        { "Duration","min", 0,  1440,   0, 1440,  1, str_dur,  NULL, 0 },
        { "Mode",    "",    0,  32,     0,   32,  1, str_mode, NULL, 0 },
        { "AHI",     "e/h", 0,  300,    0,  300,  1, str_ahi,  NULL, 0 },
        { "OAI",     "e/h", 0,  150,    0,  150,  1, str_oai,  NULL, 0 },
        { "MaskPress.50", "cmH2O", 0, 40, 0, 2000, 1, str_mp,  NULL, 0 },
    };
    char sp[700];
    snprintf(sp, sizeof(sp), "%s/STR.edf", IMPORT_DIR);
    /* real STR files use record_duration=86400 s (one day per record) */
    fx_write_edf(sp, "SRN=22199876543 MID=46 VID=1",
                 2024, 1, 14, 12, 0, 0, "", "86400", 2, 2, str_s, 8, 0);

    /* session on 2024-01-15 so the resolved AS11 ident gets attached */
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", true,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22199876543 MID=46 VID=1");

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.spools_written == 2, "two spools from STR");
    CHECK(t.sessions_imported == 1, "session imported");
    cJSON *legacy_json = parse_json_file(legacy_path);
    CHECK(legacy_json && cJSON_IsTrue(cJSON_GetObjectItem(legacy_json, "legacy_marker")),
          "existing unmarked settings must remain intact");
    cJSON_Delete(legacy_json);

    /* 20240115.spool — field walk: f2 noon_ms(0115), f3 +24h, f5=420,
     * f7 AHI raw=230, f10 OAI raw=110, f39 session count=1. */
    snprintf(sp, sizeof(sp), "%s/20240115.spool", SD_SUMMARIES_DIR);
    size_t n = 0;
    uint8_t *blob = read_bin(sp, &n);
    CHECK(blob && n > 20, "spool 20240115 non-empty");
    if (blob) {
        CHECK(pb_find_varint(blob, n, 2) == 1705320000000LL,
              "f2 noon 2024-01-15 UTC");
        CHECK(pb_find_varint(blob, n, 5) == 420, "f5 duration");
        CHECK(pb_find_varint(blob, n, 7) == 230, "f7 AHI raw");
        CHECK(pb_find_varint(blob, n, 10) == 110, "f10 OAI raw");
        CHECK(pb_find_varint(blob, n, 39) == 1, "f39 session count");
        free(blob);
    }
    snprintf(sp, sizeof(sp), "%s/20240114.spool", SD_SUMMARIES_DIR);
    blob = read_bin(sp, &n);
    CHECK(blob != NULL, "spool 20240114 exists");
    if (blob) {
        CHECK(pb_find_varint(blob, n, 7) == 180, "f7 AHI day2");
        free(blob);
    }

    /* Native daily settings contain only fields from the STR record. */
    CHECK(t.settings_written == 2, "two native settings snapshots");
    snprintf(sp, sizeof(sp), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    cJSON *sj = parse_json_file(sp);
    CHECK(sj != NULL, "day settings written");
    if (sj) {
        cJSON *v = cJSON_GetObjectItem(
            cJSON_GetObjectItem(sj, "_as11_edf_settings"), "Mode");
        CHECK(cJSON_IsNumber(v) && v->valueint == 1, "AutoSet mode");
        cJSON_Delete(sj);
    }
    CHECK(!file_exists(ip), "Identification.json consumed");
    snprintf(sp, sizeof(sp), "%s/STR.edf", IMPORT_DIR);
    CHECK(!file_exists(sp), "STR.edf consumed");

    /* the imported session's _ident.json carries the resolved AS11 ident */
    snprintf(sp, sizeof(sp), "%s/%s/20240115_221000_ident.json",
             SD_STREAMS_DIR, DAY);
    cJSON *ij = parse_json_file(sp);
    CHECK(ij != NULL, "ident.json written");
    if (ij) {
        cJSON *v = cJSON_GetObjectItem(ij, "SerialNumber");
        CHECK(v && !strcmp(v->valuestring, "22199876543"),
              "serial from Identification.json");
        v = cJSON_GetObjectItem(ij, "ProductName");
        CHECK(v && !strcmp(v->valuestring, "AirSense 11 AutoSet"),
              "product from Identification.json");
        v = cJSON_GetObjectItem(ij, "SoftwareVersion");
        CHECK(v && !strcmp(v->valuestring, "SX566-0302"), "sw version");
        cJSON_Delete(ij);
    }
    edf_import_ctx_destroy(c);

    /* Re-importing the same STR: both spools exist already, so none counts
     * as new (the worker would otherwise rebuild + re-offer a day for no
     * reason) */
    snprintf(sp, sizeof(sp), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(sp, "SRN=22199876543 MID=46 VID=1",
                 2024, 1, 14, 12, 0, 0, "", "86400", 2, 2, str_s, 8, 0);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.spools_written == 0, "re-imported STR creates no new spools");
    CHECK(t.settings_written == 0, "unchanged STR creates no new settings");
    edf_import_ctx_destroy(c);

    /* A fresh ctx with no root ident falls back to EDF recording_id */
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, "20240116");
    build_session_dir(dir, "20240116_221000", "20240116_221000", true,
                      2024, 1, 16);
    c = edf_import_ctx_create();
    drain(c, &units);
    snprintf(sp, sizeof(sp), "%s/%s/20240116_221000_ident.json",
             SD_STREAMS_DIR, "20240116");
    ij = parse_json_file(sp);
    CHECK(ij != NULL, "rec_id fallback ident written");
    if (ij) {
        cJSON *v = cJSON_GetObjectItem(ij, "SerialNumber");
        CHECK(v && !strcmp(v->valuestring, "22199999999"), "SRN from rec_id");
        v = cJSON_GetObjectItem(ij, "PlatformIdentifier");
        CHECK(v && (int)v->valuedouble == 46, "MID=46");
        v = cJSON_GetObjectItem(ij, "ProductName");
        CHECK(v && !strcmp(v->valuestring, "AirSense 11"), "MID>=40 → AS11");
        cJSON_Delete(ij);
    }
    edf_import_ctx_destroy(c);
    printf("phase g OK (%d checks)\n", g_checks);
}

/* ── phase h: crash residue cleanup ────────────────────────────────── */
static void phase_h(void)
{
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", SD_STREAMS_DIR, DAY);
    mkpath(dir);

    /* Simulate an import killed mid-commit: marker + staged parts + one
     * renamed stream, NO manifest. */
    char p[700];
    snprintf(p, sizeof(p), "%s/20240115_221000_session.json.importing", dir);
    FILE *f = fopen(p, "w"); fputs("SomnoTrace import grouping v2\n", f); fclose(f);
    snprintf(p, sizeof(p), "%s/20240115_221000_flow.snt.part", dir);
    f = fopen(p, "wb"); fwrite("0123456789", 1, 10, f); fclose(f);
    snprintf(p, sizeof(p), "%s/20240115_221000_events.snt", dir);
    f = fopen(p, "wb"); fwrite("0123456789", 1, 10, f); fclose(f);
    /* A committed marker (manifest exists) must survive: */
    snprintf(p, sizeof(p), "%s/20240115_230000_session.json.importing", dir);
    f = fopen(p, "w"); fputs("SomnoTrace import grouping v2\n", f); fclose(f);
    snprintf(p, sizeof(p), "%s/20240115_230000_session.json", dir);
    f = fopen(p, "w");
    fputs("{\"start_epoch_ms\":1705360200000,\"state\":\"completed\","
          "\"import_grouping_version\":2}", f); fclose(f);
    snprintf(p, sizeof(p), "%s/20240115_230000_flow.snt", dir);
    f = fopen(p, "wb"); fwrite("0123456789", 1, 10, f); fclose(f);
    snprintf(p, sizeof(p), "%s/20240115_200000_session.json.importing", dir);
    f = fopen(p, "w"); fclose(f); /* pre-cohort marker */
    snprintf(p, sizeof(p), "%s/20240115_200000_flow.snt.part", dir);
    f = fopen(p, "wb"); fwrite("legacy", 1, 6, f); fclose(f);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    drain(c, &units);   /* nothing to import — cleanup still runs */
    edf_import_ctx_destroy(c);

    snprintf(p, sizeof(p), "%s/20240115_221000_session.json.importing", dir);
    CHECK(!file_exists(p), "dead marker removed");
    snprintf(p, sizeof(p), "%s/20240115_221000_flow.snt.part", dir);
    CHECK(!file_exists(p), "stale .part removed");
    snprintf(p, sizeof(p), "%s/20240115_221000_events.snt", dir);
    CHECK(!file_exists(p), "orphan events.snt removed");
    snprintf(p, sizeof(p), "%s/20240115_230000_session.json", dir);
    CHECK(file_exists(p), "committed manifest kept");
    snprintf(p, sizeof(p), "%s/20240115_230000_flow.snt", dir);
    CHECK(file_exists(p), "committed flow kept");
    snprintf(p, sizeof(p), "%s/20240115_230000_session.json.importing", dir);
    CHECK(!file_exists(p), "committed marker removed");
    snprintf(p, sizeof(p), "%s/20240115_200000_session.json.importing", dir);
    CHECK(file_exists(p), "pre-cohort marker preserved");
    snprintf(p, sizeof(p), "%s/20240115_200000_flow.snt.part", dir);
    CHECK(file_exists(p), "pre-cohort staged artifact preserved");
    printf("phase h OK (%d checks)\n", g_checks);
}

/* ── phase i: annotation-only session ──────────────────────────────── */
static void phase_i(void)
{
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    mkpath(dir);
    static const char tal[] = "+0\x14\x14\x00+1.0\x14" "Mask On\x14\x00";
    const fx_sig_t eve_s[] = {
        { "EDF Annotations", "", -32768.0, 32767.0, -32768, 32767, 50,
          NULL, tal, (int)sizeof(tal) - 1 },
    };
    char p[700];
    snprintf(p, sizeof(p), "%s/20240115_221000_EVE.edf", dir);
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 0, "EDF+D", "1", 1, 1, eve_s, 1, 0);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "ann-only session imported");

    /* empty streams exist so edf_gen can still emit the session */
    static const char *const sfx[] = {
        "_flow.snt", "_press.snt", "_flow_mm.snt", "_sa2.snt", "_pld.snt"
    };
    for (int i = 0; i < 5; i++) {
        snprintf(p, sizeof(p), "%s/%s/20240115_221000%s",
                 SD_STREAMS_DIR, DAY, sfx[i]);
        snt_header_t h; int16_t *d;
        CHECK(snt_read(p, &h, &d), sfx[i]);
        CHECK(h.sample_count == 0, "header-only stream");
        free(d);
    }
    edf_import_ctx_destroy(c);
    printf("phase i OK (%d checks)\n", g_checks);
}

/* ── phase j: one day-dir, sessions split across the noon seam ──────── */
static void phase_j(void)
{
    fresh_tree();
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);   /* .../20240115 */
    /* 01:00 belongs to the previous noon-day; 22:00 stays on 0115. */
    build_session_dir(dir, "20240115_010000", "20240115_010000", false,
                      2024, 1, 15);
    build_session_dir(dir, "20240115_220000", "20240115_220000", false,
                      2024, 1, 15);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 2, "both sessions imported");
    CHECK(!strcmp(t.day_label, "20240114"), "early session's day reported");
    CHECK(!strcmp(t.day2_label, "20240115"), "second streams day reported");

    char p[700];
    snprintf(p, sizeof(p), "%s/20240114/20240115_010000_session.json",
             SD_STREAMS_DIR);
    CHECK(file_exists(p), "early session under previous noon-day");
    snprintf(p, sizeof(p), "%s/20240115/20240115_220000_session.json",
             SD_STREAMS_DIR);
    CHECK(file_exists(p), "evening session under dir-name day");
    snprintf(p, sizeof(p), "%s/20240114.spool", SD_SUMMARIES_DIR);
    CHECK(file_exists(p), "spool synthesized for 20240114");
    snprintf(p, sizeof(p), "%s/20240115.spool", SD_SUMMARIES_DIR);
    CHECK(file_exists(p), "spool synthesized for 20240115");
    edf_import_ctx_destroy(c);
    printf("phase j OK (%d checks)\n", g_checks);
}

/* ── phase k: AS10 PLD aliases + label boundary + S.* settings overlay ── */
static void phase_k(void)
{
    fresh_tree();
    char dir[256], p[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", false,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22199876543 MID=46 VID=1");

    /* Overwrite PLD.edf with the AS10 short-label variant — every channel
     * carries a distinct dig so a misrouted probe cannot pass silently.
     * phys = dig/10, stored native = phys*100 = dig*10. */
    static int16_t s_mp[3]={110,111,112}, s_pr[3]={220,221,222},
                   s_epr[3]={330,331,332}, s_lk[3]={440,441,442},
                   s_rr[3]={550,551,552}, s_vt[3]={660,661,662},
                   s_mv[3]={770,771,772}, s_tg[3]={880,881,882},
                   s_ie[3]={990,991,992}, s_sn[3]={120,240,360},
                   s_fl[3]={150,250,350}, s_ti[3]={260,360,460};
    const fx_sig_t pld_s[] = {
        {"MaskPress.2s","",0,100,0,1000,1,s_mp,NULL,0},
        {"Press.2s","",0,100,0,1000,1,s_pr,NULL,0},
        {"EprPress.2s","",0,100,0,1000,1,s_epr,NULL,0},
        {"Leak.2s","",0,100,0,1000,1,s_lk,NULL,0},
        {"RR.2s","",0,100,0,1000,1,s_rr,NULL,0},     /* AS10 RespRate */
        {"Vt.2s","",0,100,0,1000,1,s_vt,NULL,0},     /* AS10 TidVol   */
        {"MV.2s","",0,100,0,1000,1,s_mv,NULL,0},     /* AS10 MinVent  */
        {"TgMV.2s","",0,100,0,1000,1,s_tg,NULL,0},   /* AS10 TgtVent  */
        {"I:E.2s","",0,100,0,1000,1,s_ie,NULL,0},    /* AS10 IERatio  */
        {"Snore.2s","",0,100,0,1000,1,s_sn,NULL,0},
        {"FL.2s","",0,100,0,1000,1,s_fl,NULL,0},     /* AS10 FlowLim  */
        {"Ti.2s","",0,100,0,1000,1,s_ti,NULL,0},
    };
    snprintf(p, sizeof(p), "%s/20240115_221000_PLD.edf", dir);
    fx_write_edf(p, "SRN=22199876543 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 0, "", "1", 3, 3, pld_s, 12, 0);

    /* CurrentSettings.json — carries a marker field the STR does not
     * cover; the S.* overlay must preserve it (not stub the tree). */
    snprintf(p, sizeof(p), "%s/SETTINGS", IMPORT_DIR);
    mkpath(p);
    snprintf(p, sizeof(p), "%s/SETTINGS/CurrentSettings.json", IMPORT_DIR);
    FILE *f = fopen(p, "w");
    fputs("{\"FlowGenerator\":{\"SettingProfiles\":{\"TherapyProfiles\":"
          "{\"CpapProfile\":{\"SetPressure\":4.0}},"
          "\"FeatureProfiles\":{\"PatientViewFeature\":"
          "{\"PatientView\":\"Basic\"}}}}}", f);
    fclose(f);

    /* STR.edf — one day, Mode=3 (CPAP), S.* settings channels, plus a
     * Flow.50 decoy ahead of Flow.5 so an unbounded prefix lookup would
     * read the median into the 5th-percentile slot. */
    static int16_t k_date[1]={19737}, k_dur[1]={420}, k_mode[1]={3},
                   k_cp[1]={500}, k_ramp[1]={2}, k_hum[1]={6},
                   k_mask[1]={3}, k_cc[1]={1},
                   k_f50[1]={300}, k_f5[1]={500};
    const fx_sig_t str_s[] = {
        {"Date","d",0,40000,0,40000,1,k_date,NULL,0},
        {"Duration","min",0,1440,0,1440,1,k_dur,NULL,0},
        {"Mode","",0,32,0,32,1,k_mode,NULL,0},
        {"S.C.Press","cmH2O",0,40,0,2000,1,k_cp,NULL,0},
        {"S.RampEnable","",0,4,0,4,1,k_ramp,NULL,0},
        {"S.HumLevel","",0,8,0,8,1,k_hum,NULL,0},
        {"S.Mask","",0,8,0,8,1,k_mask,NULL,0},
        {"S.ClimateControl","",0,4,0,4,1,k_cc,NULL,0},
        {"Flow.50","L/s",-2,3,-1000,1500,1,k_f50,NULL,0},  /* decoy */
        {"Flow.5","L/s",-2,3,-1000,1500,1,k_f5,NULL,0},
    };
    snprintf(p, sizeof(p), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(p, "SRN=22199876543 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 5, "", "86400", 1, 1, str_s, 10, 0);

    /* Identification.json so the root pass resolves AS11 (1-indexed enums) */
    snprintf(p, sizeof(p), "%s/Identification.json", IMPORT_DIR);
    f = fopen(p, "w");
    fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{"
          "\"Product\":{\"SerialNumber\":\"22199876543\","
          "\"ProductName\":\"AirSense 11 AutoSet\","
          "\"PlatformIdentifier\":46,\"VariantIdentifier\":1},"
          "\"Software\":{\"SoftwareVersion\":\"SX566-0302\"}}}}", f);
    fclose(f);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "session imported");
    CHECK(t.spools_written == 1, "one spool from STR");

    /* AS10 aliases — all 12 channels decoded, none stuck at 0. */
    snprintf(p, sizeof(p), "%s/%s/20240115_221000_pld.snt",
             SD_STREAMS_DIR, DAY);
    snt_header_t h; int16_t *d;
    CHECK(snt_read(p, &h, &d), "as10 pld.snt readable");
    if (h.magic == SNT_MAGIC) {
        CHECK(h.n_channels == 12 && h.sample_count == 3, "pld header");
        CHECK(d[4] == 5500 && d[5] == 6600 && d[6] == 7700,
              "RR/Vt/MV aliases");
        CHECK(d[7] == 8800 && d[8] == 9900 && d[10] == 1500,
              "TgMV/I:E/FL aliases");
        CHECK(d[11] == 2600, "Ti channel");
    }
    free(d);

    /* Flow.5 must decode from the Flow.5 signal (dig 500 → 500*1/5 = 100),
     * not the Flow.50 decoy that precedes it (dig 300 → 60). */
    snprintf(p, sizeof(p), "%s/20240115.spool", SD_SUMMARIES_DIR);
    size_t n = 0;
    uint8_t *blob = read_bin(p, &n);
    CHECK(blob != NULL, "spool exists");
    if (blob) {
        CHECK(pb_find_nested_varint(blob, n, 37, 1) == 100,
              "Flow.5 decoded (not Flow.50)");
        free(blob);
    }

    /* Native daily settings do not inherit fields absent from STR. */
    snprintf(p, sizeof(p), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    cJSON *sj = parse_json_file(p);
    CHECK(sj != NULL, "day settings written");
    if (sj) {
        cJSON *fields = cJSON_GetObjectItem(sj, "_as11_edf_settings");
        cJSON *v = cJSON_GetObjectItem(fields, "Mode");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 3, "Mode 3 retained");
        v = cJSON_GetObjectItem(fields, "S.C.Press");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 10.0,
              "S.C.Press 500 → 10.0 cmH2O");
        v = cJSON_GetObjectItem(fields, "S.RampEnable");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 2, "S.RampEnable 2 retained");
        v = cJSON_GetObjectItem(fields, "S.HumLevel");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 6, "S.HumLevel 6 retained");
        v = cJSON_GetObjectItem(fields, "S.ClimateControl");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 1, "S.ClimateControl 1 retained");
        v = cJSON_GetObjectItem(fields, "S.Mask");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 3, "S.Mask 3 retained");
        v = cJSON_GetObjectItem(fields, "S.PtAccess");
        CHECK(v == NULL, "unmapped CurrentSettings field must remain unknown");
        cJSON_Delete(sj);
    }
    edf_import_ctx_destroy(c);
    printf("phase k OK (%d checks)\n", g_checks);
}

/* ── phase l: real ResMed annotation layout (record duration 0.00) ───── */
static void phase_l(void)
{
    char dir[256], p[700];
    static const char r0[] = "+0\x15" "0\x14" "Recording starts\x14\x00";
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);

    /* l1: annotation-only session, events out to +300 s.  The 0 s records
     * give no span, so the session must stretch to the last annotation. */
    fresh_tree();
    mkpath(dir);
    static const char h1[] = "+60.0\x15" "12\x14" "Hypopnea\x14\x00";
    static const char o1[] = "+300.0\x15" "10\x14" "Obstructive Apnea\x14\x00";
    static const char s1[] = "+120.0\x14" "CSR Start\x14\x00";
    static const char s2[] = "+180.0\x14" "CSR End\x14\x00";
    const char *const ea[] = { r0, h1, o1 };
    const int el[] = { (int)sizeof(r0) - 1, (int)sizeof(h1) - 1, (int)sizeof(o1) - 1 };
    const char *const ca[] = { r0, s1, s2 };
    const int cl_[] = { (int)sizeof(r0) - 1, (int)sizeof(s1) - 1, (int)sizeof(s2) - 1 };
    snprintf(p, sizeof(p), "%s/20240115_221000_EVE.edf", dir);
    fx_write_real_ann(p, 2024, 1, 15, 22, 10, 0, ea, el, 3);
    snprintf(p, sizeof(p), "%s/20240115_221000_CSL.edf", dir);
    fx_write_real_ann(p, 2024, 1, 15, 22, 10, 0, ca, cl_, 3);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1 && t.sessions_failed == 0,
          "real-layout annotation-only session imports");
    CHECK(t.files_consumed == 2, "EVE + CSL consumed");

    snprintf(p, sizeof(p), "%s/%s/20240115_221000_events.snt", SD_STREAMS_DIR, DAY);
    char *ev = read_events_text(p);
    CHECK(ev != NULL, "events readable");
    if (ev) {
        CHECK(strstr(ev, "\"HypopneaEnd\""), "0.00-duration EVE: hypopnea kept");
        CHECK(strstr(ev, "\"ObstructiveApneaEnd\""), "0.00-duration EVE: OSA kept");
        CHECK(strstr(ev, "\"CsrStart\"") && strstr(ev, "\"CsrEnd\""),
              "0.00-duration CSL: CSR pair kept");
        CHECK(!strstr(ev, "Recording starts"), "Recording starts skipped");
        free(ev);
    }
    snprintf(p, sizeof(p), "%s/%s/20240115_221000_session.json", SD_STREAMS_DIR, DAY);
    cJSON *m = parse_json_file(p);
    CHECK(m != NULL, "manifest parses");
    if (m) {
        cJSON *a = cJSON_GetObjectItem(m, "start_epoch_ms");
        cJSON *b = cJSON_GetObjectItem(m, "end_epoch_ms");
        CHECK(a && b && (int64_t)b->valuedouble - (int64_t)a->valuedouble == 310000,
              "session spans to the last annotation end (+300 s + 10 s)");
        cJSON_Delete(m);
    }
    /* the zero-wave session is counted in the synthesized day spool */
    snprintf(p, sizeof(p), "%s/20240115.spool", SD_SUMMARIES_DIR);
    size_t n = 0;
    uint8_t *blob = read_bin(p, &n);
    CHECK(blob != NULL, "day spool synthesized");
    if (blob) {
        CHECK(pb_find_varint(blob, n, 39) == 1, "session counted in spool");
        CHECK(pb_find_varint(blob, n, 5) == 5, "310 s → 5 whole minutes");
        free(blob);
    }
    edf_import_ctx_destroy(c);

    /* l2: only "Recording starts" (no events) — still a valid, positive-length
     * session so it isn't dropped from the day's SessionModeEntries. */
    fresh_tree();
    mkpath(dir);
    const char *const ra[] = { r0 };
    const int rl[] = { (int)sizeof(r0) - 1 };
    snprintf(p, sizeof(p), "%s/20240115_221000_EVE.edf", dir);
    fx_write_real_ann(p, 2024, 1, 15, 22, 10, 0, ra, rl, 1);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "event-less real-layout session imports");
    snprintf(p, sizeof(p), "%s/%s/20240115_221000_session.json", SD_STREAMS_DIR, DAY);
    m = parse_json_file(p);
    if (m) {
        cJSON *a = cJSON_GetObjectItem(m, "start_epoch_ms");
        cJSON *b = cJSON_GetObjectItem(m, "end_epoch_ms");
        CHECK(a && b && (int64_t)b->valuedouble - (int64_t)a->valuedouble == 1000,
              "zero-length session floors at +1 s");
        cJSON_Delete(m);
    }
    snprintf(p, sizeof(p), "%s/20240115.spool", SD_SUMMARIES_DIR);
    blob = read_bin(p, &n);
    CHECK(blob && pb_find_varint(blob, n, 39) == 1, "floor keeps it in the spool");
    free(blob);
    edf_import_ctx_destroy(c);

    /* l3: the relaxation is for annotation files only — a waveform file
     * declaring a 0 s record is malformed and must be quarantined, never
     * converted. */
    fresh_tree();
    mkpath(dir);
    for (int i = 0; i < 75; i++) brp_flow[i] = (int16_t)(i * 10);
    for (int i = 0; i < 75; i++) brp_press[i] = (int16_t)(100 + i);
    const fx_sig_t brp_s[] = {
        { "Flow.40ms", "L/s", -2.0, 3.0, -1000, 1500, 25, brp_flow, NULL, 0 },
        { "Press.40ms", "cmH2O", 0.0, 40.0, 0, 2000, 25, brp_press, NULL, 0 },
    };
    snprintf(p, sizeof(p), "%s/20240115_221007_BRP.edf", dir);
    fx_write_edf(p, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 7, "", "0", 3, 3, brp_s, 2, 0);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_imported == 0 && t.sessions_failed == 1,
          "waveform with 0 s records is rejected");
    CHECK(t.files_rejected == 1, "…and quarantined");
    char bad[760];
    snprintf(bad, sizeof(bad), "%s.bad", p);
    CHECK(file_exists(bad) && !file_exists(p), "BRP renamed to .bad");
    snprintf(p, sizeof(p), "%s/%s/20240115_221007_session.json", SD_STREAMS_DIR, DAY);
    CHECK(!file_exists(p), "no manifest committed");
    CHECK(!edf_import_pending(), ".bad does not keep the inbox pending");
    edf_import_ctx_destroy(c);

    printf("phase l OK (%d checks)\n", g_checks);
}

/* ── phase m: drift sidecar size budget ────────────────────────────── */

/* A GET_DRIFT-shaped sidecar: scalar tier records plus the bulky members
 * (file tuples, component lists, a free-text flags string) that real
 * records carry.  n_files tunes the size; flags_len adds one giant scalar. */
static cJSON *mk_sidecar(int n_files, int flags_len)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "schema", 5);
    cJSON *sot = cJSON_AddObjectToObject(r, "source_of_truth");
    cJSON_AddStringToObject(sot, "clock_drift_ms", "214000");
    cJSON_AddNumberToObject(sot, "half_ms", 300);
    cJSON_AddStringToObject(sot, "quality", "qualified");
    cJSON_AddStringToObject(sot, "basis", "anchor");
    cJSON_AddNumberToObject(sot, "reference_at_ms", 1705356700000.0);
    cJSON *files = cJSON_AddArrayToObject(sot, "files");
    for (int i = 0; i < n_files; i++) {
        cJSON *f = cJSON_CreateObject();
        char nm[96];
        snprintf(nm, sizeof(nm), "A:\\DATALOG\\20240115\\20240115_2210%02d_BRP.edf", i % 60);
        cJSON_AddStringToObject(f, "path", nm);
        cJSON_AddNumberToObject(f, "size", 123456 + i);
        cJSON_AddStringToObject(f, "raw_start", "2024-01-15T22:10:07");
        cJSON_AddItemToArray(files, f);
    }
    cJSON *sc = cJSON_AddArrayToObject(sot, "systematic_components");
    for (int i = 0; i < 4; i++) {
        cJSON *c = cJSON_CreateObject();
        cJSON_AddStringToObject(c, "name", "timezone_prior");
        cJSON_AddNumberToObject(c, "bound_ms", 1000 + i);
        cJSON_AddItemToArray(sc, c);
    }
    if (flags_len > 0) {
        char *big = malloc((size_t)flags_len + 1);
        memset(big, 'x', (size_t)flags_len);
        big[flags_len] = '\0';
        cJSON_AddStringToObject(sot, "flags", big);
        free(big);
    }
    return r;
}

typedef struct {
    bool compact_present;     /* somnobridge_drift in the manifest */
    bool truncated;           /* somnobridge_drift_truncated */
    bool file_ref;            /* somnobridge_drift_file + the file on disk */
    int  files_in_manifest;   /* sot.files length inside the manifest (-1 absent) */
    int  files_in_copy;       /* sot.files length in the relocated copy (-1 absent) */
    long manifest_bytes;
} drift_case_t;

static drift_case_t run_sidecar_case(const char *label, int n_files, int flags_len)
{
    drift_case_t out = { false, false, false, -1, -1, 0 };
    fresh_tree();
    char dir[256], dp[700], p[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221007", "20240115_221000", false, 2024, 1, 15);
    cJSON *sc = mk_sidecar(n_files, flags_len);
    char *txt = cJSON_PrintUnformatted(sc);
    cJSON_Delete(sc);
    snprintf(dp, sizeof(dp), "%s/_bridge_drift.json", dir);
    FILE *f = fopen(dp, "w");
    fputs(txt, f);
    fclose(f);
    free(txt);

    edf_import_ctx_t *c = edf_import_ctx_create();
    int units;
    edf_import_unit_t t = drain(c, &units);
    char msg[120];
    snprintf(msg, sizeof(msg), "%s: session imported", label);
    CHECK(t.sessions_imported == 1 && t.sessions_failed == 0, msg);
    CHECK(!file_exists(dp), "sidecar consumed with fully-drained group");

    /* id is in the drifted domain: 22:10:00 + 214 s */
    snprintf(p, sizeof(p), "%s/%s/20240115_221334_session.json", SD_STREAMS_DIR, DAY);
    struct stat st;
    if (stat(p, &st) == 0) out.manifest_bytes = (long)st.st_size;
    snprintf(msg, sizeof(msg), "%s: manifest within the 4096 B reader cap", label);
    CHECK(out.manifest_bytes > 0 && out.manifest_bytes < 4096, msg);
    snprintf(msg, sizeof(msg), "%s: manifest within the importer budget", label);
    CHECK(out.manifest_bytes > 0 && out.manifest_bytes <= 3584, msg);

    cJSON *m = parse_json_file(p);
    CHECK(m != NULL, "manifest parses");
    if (m) {
        cJSON *v = cJSON_GetObjectItem(m, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 214000, "drift still applied");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(m, "clock_drift_usable")), "still usable");
        v = cJSON_GetObjectItem(m, "start_epoch_ms");
        CHECK(v && (int64_t)v->valuedouble == 1705356600000LL + 214000, "drifted start");
        cJSON *d = cJSON_GetObjectItem(m, "somnobridge_drift");
        out.compact_present = (d != NULL);
        out.truncated = cJSON_IsTrue(cJSON_GetObjectItem(m, "somnobridge_drift_truncated"));
        if (d) {
            cJSON *fl = cJSON_GetObjectItem(cJSON_GetObjectItem(d, "source_of_truth"), "files");
            if (cJSON_IsArray(fl)) out.files_in_manifest = cJSON_GetArraySize(fl);
        }
        cJSON *fr = cJSON_GetObjectItem(m, "somnobridge_drift_file");
        if (fr && cJSON_IsString(fr)) {
            snprintf(p, sizeof(p), "%s/%s/%s", SD_STREAMS_DIR, DAY, fr->valuestring);
            cJSON *cp = parse_json_file(p);
            out.file_ref = (cp != NULL);
            if (cp) {
                cJSON *fl2 = cJSON_GetObjectItem(cJSON_GetObjectItem(cp, "source_of_truth"), "files");
                if (cJSON_IsArray(fl2)) out.files_in_copy = cJSON_GetArraySize(fl2);
                cJSON_Delete(cp);
            }
        }
        cJSON_Delete(m);
    }
    edf_import_ctx_destroy(c);
    return out;
}

static void phase_m(void)
{
    s_fixture_mask_2210 = true;
    /* m1: small sidecar — embedded verbatim, nothing relocated (unchanged) */
    drift_case_t a = run_sidecar_case("small", 1, 0);
    CHECK(a.compact_present && !a.truncated && !a.file_ref, "small: verbatim embed");
    CHECK(a.files_in_manifest == 1, "small: files array kept in the manifest");

    /* m2: ~6.6 KB (a typical large GET_DRIFT record) — compact projection in
     * the manifest, verbatim copy beside it */
    a = run_sidecar_case("large", 60, 0);
    CHECK(a.compact_present && a.truncated, "large: compact projection + truncated flag");
    CHECK(a.files_in_manifest == -1, "large: bulky files[] kept out of the manifest");
    CHECK(a.file_ref && a.files_in_copy == 60, "large: verbatim copy relocated intact");

    /* m3: > 64 KiB — projection only, no relocated copy */
    a = run_sidecar_case("huge", 700, 0);
    CHECK(a.compact_present && a.truncated && !a.file_ref,
          "huge: projection only, copy skipped");

    /* m4: a giant scalar defeats even the projection — the embed is dropped,
     * the session (and its drift fields) survive */
    a = run_sidecar_case("giant-scalar", 1, 6000);
    CHECK(!a.compact_present && a.truncated, "giant-scalar: embed dropped, flagged");
    CHECK(a.file_ref, "giant-scalar: verbatim copy still relocated");

    /* m5: sidecar < 2048 B whose verbatim embed overflows the 3584 B manifest
     * cap is compacted + relocated rather than dropped */
    a = run_sidecar_case("embed-overflow", 9, 750);
    CHECK(a.compact_present && a.truncated, "embed-overflow: compacted instead of dropped");
    CHECK(a.files_in_manifest == -1, "embed-overflow: files[] stripped on compact");
    CHECK(a.file_ref && a.files_in_copy == 9, "embed-overflow: verbatim copy relocated");
    s_fixture_mask_2210 = false;
    printf("phase m OK (%d checks)\n", g_checks);
}

/* ── phase n: quiescence window (copy still in flight) ─────────────── */

/* Stamp every file under `root` with mtime = now + delta_s. */
static void touch_tree(const char *root, long delta_s)
{
    /* Dirs as well as files — a finished copy leaves an aged directory
     * stamp, and the importer's dir-level quiescence keys on it. */
    char cmd[900];
    snprintf(cmd, sizeof(cmd), "find '%s' -exec touch -d @%ld {} +",
             root, (long)time(NULL) + delta_s);
    if (system(cmd) != 0) printf("  warn: touch_tree %s failed\n", root);
}

static void phase_n(void)
{
    s_fixture_mask_2210 = true;
    char dir[256], p[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    int units;

    /* n1: files modified moments ago → deferred, nothing consumed; once they
     * have been quiet for the window the same unit imports. */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true, 2024, 1, 15);
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 60);
    edf_import_unit_t u;
    CHECK(edf_import_process_next(c, &u) == ESP_OK, "n1: call ok");
    CHECK(u.deferred && u.sessions_imported == 0 && u.files_consumed == 0,
          "n1: fresh files are deferred");
    snprintf(p, sizeof(p), "%s/20240115_221007_BRP.edf", dir);
    CHECK(file_exists(p), "n1: sources untouched while deferred");
    CHECK(edf_import_pending(), "n1: still pending");
    touch_tree(IMPORT_DIR, -120);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.deferred &&
          u.sessions_imported == 1, "n1: quiet files import");
    CHECK(!file_exists(p), "n1: committed source consumed after import");
    edf_import_ctx_destroy(c);

    /* n2: a root copy in flight (Identification.json just written) holds
     * the whole inbox, aged day files included — sessions need the root's
     * ident/settings. */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false, 2024, 1, 15);
    touch_tree(IMPORT_DIR, -120);
    snprintf(p, sizeof(p), "%s/Identification.json", IMPORT_DIR);
    FILE *f = fopen(p, "w");
    fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{\"Product\":"
          "{\"SerialNumber\":\"22199876543\",\"PlatformIdentifier\":46}}}}", f);
    fclose(f);                                   /* mtime = now */
    c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 60);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.deferred && u.root_pass,
          "n2: fresh root file defers the root pass");
    snprintf(p, sizeof(p), "%s/20240115_221007_BRP.edf", dir);
    CHECK(file_exists(p), "n2: day files held back too");
    touch_tree(IMPORT_DIR, -120);
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "n2: everything imports once quiet");
    edf_import_ctx_destroy(c);

    /* n3: a fresh drift sidecar also holds its group */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false, 2024, 1, 15);
    touch_tree(IMPORT_DIR, -120);
    snprintf(p, sizeof(p), "%s/_bridge_drift.json", dir);
    f = fopen(p, "w");
    fputs("{\"source_of_truth\":{\"clock_drift_ms\":\"1000\",\"half_ms\":300}}", f);
    fclose(f);
    c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 60);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.deferred,
          "n3: fresh sidecar defers the group");
    touch_tree(IMPORT_DIR, -120);
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "n3: imports once the sidecar is quiet");
    edf_import_ctx_destroy(c);

    /* n4: future-dated sources and .part files must first remain unchanged
     * for a monotonic window, even when the wall clock is wrong. */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false, 2024, 1, 15);
    snprintf(p, sizeof(p), "%s/upload.part", dir);
    f = fopen(p, "w"); CHECK(f != NULL, "n4: create future transfer marker");
    if (f) { fputs("first", f); fclose(f); }
    touch_tree(IMPORT_DIR, 3600);
    c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 60);
    edf_import_test_set_monotonic_us(0);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.deferred,
          "n4: future-dated group is not assumed quiet");
    edf_import_test_set_monotonic_us(30000000);
    f = fopen(p, "a");
    if (f) { fputs("still transferring", f); fclose(f); }
    touch_tree(IMPORT_DIR, 3600);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.deferred,
          "n4: changing future transfer restarts quiet window");
    edf_import_test_set_monotonic_us(91000000);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.deferred &&
          u.sessions_imported == 1, "n4: stable future group eventually imports");
    edf_import_ctx_destroy(c);

    fresh_tree();
    snprintf(p, sizeof(p), "%s/Identification.json", IMPORT_DIR);
    f = fopen(p, "w");
    if (f) {
        fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{\"Product\":"
              "{\"SerialNumber\":\"22199999999\",\"PlatformIdentifier\":46}}}}", f);
        fclose(f);
    }
    touch_tree(IMPORT_DIR, 3600);
    c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 60);
    edf_import_test_set_monotonic_us(0);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.deferred && u.root_pass,
          "n4: future-dated root is initially deferred");
    edf_import_test_set_monotonic_us(61000000);
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.deferred && u.root_pass,
          "n4: stable future root eventually imports");
    edf_import_ctx_destroy(c);
    edf_import_test_set_monotonic_us(-1);

    /* n5: window 0 (explicit "import now") ignores recency */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", false, 2024, 1, 15);
    c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 0);
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "n5: quiesce 0 imports fresh files");
    edf_import_ctx_destroy(c);

    s_fixture_mask_2210 = false;
    printf("phase n OK (%d checks)\n", g_checks);
}

/* ── phase o: AS10 *.crc sidecars + junk husks must not wedge the scan ── */

/* AS10 cards keep a <name>.crc beside every EDF in a DATALOG day folder. */
static int crc_siblings(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t nl = strlen(e->d_name);
        if (nl <= 4 || strcasecmp(e->d_name + nl - 4, ".edf") != 0) continue;
        char p[700], c[720];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        /* AS10 replaces the extension: <name>.edf → <name>.crc */
        snprintf(c, sizeof(c), "%.*s.crc", (int)(strlen(p) - 4), p);
        FILE *f = fopen(c, "wb");
        if (f) { fputs("0000\n", f); fclose(f); n++; }
    }
    closedir(d);
    return n;
}

static void phase_o(void)
{
    char dir[256], p[720];
    int units;

    /* o1: AS10 day folders carry a .crc beside every EDF.  Importing the
     * first day must consume them, remove the husk, and reach the SECOND
     * day in the same drain — issue #338: the husk used to shadow every
     * later day, so each reboot imported exactly one folder. */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/20240115", IMPORT_DIR);
    build_session_dir(dir, "20240115_221000", "20240115_221000", true, 2024, 1, 15);
    CHECK(crc_siblings(dir) == 5, "o1: 5 .crc siblings written");
    snprintf(dir, sizeof(dir), "%s/20240116", IMPORT_DIR);
    build_session_dir(dir, "20240116_221000", "20240116_221000", true, 2024, 1, 16);
    CHECK(crc_siblings(dir) == 5, "o1: second day's .crc siblings written");
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t t = drain(c, &units);
    CHECK(units == 2 && t.sessions_imported == 2,
          "o1: both day folders import in one drain");
    char h1[300], h2[300];
    snprintf(h1, sizeof(h1), "%s/20240115", IMPORT_DIR);
    snprintf(h2, sizeof(h2), "%s/20240116", IMPORT_DIR);
    CHECK(!file_exists(h1) && !file_exists(h2),
          "o1: husks removed (.crc consumed with their EDF)");
    CHECK(!edf_import_pending(), "o1: inbox empty afterwards");
    edf_import_ctx_destroy(c);

    /* o2: a leftover-only folder with the LOWEST key is skipped, not an
     * abort of the whole scan */
    fresh_tree();
    snprintf(p, sizeof(p), "%s/20240114", IMPORT_DIR);
    mkpath(p);
    snprintf(p, sizeof(p), "%s/20240114/notes.txt", IMPORT_DIR);
    FILE *f = fopen(p, "w");
    if (f) { fputs("keep me\n", f); fclose(f); }
    snprintf(dir, sizeof(dir), "%s/20240115", IMPORT_DIR);
    build_session_dir(dir, "20240115_221000", "20240115_221000", false, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1, "o2: day after a leftover-only folder imports");
    char notes[320];
    snprintf(notes, sizeof(notes), "%s/20240114/notes.txt", IMPORT_DIR);
    CHECK(file_exists(notes), "o2: the user's own file is left alone");
    edf_import_ctx_destroy(c);

    /* o3: an unreadable candidate must not pin other days. */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/20240115", IMPORT_DIR);
    build_session_dir(dir, "20240115_221000", "20240115_221000", false, 2024, 1, 15);
    snprintf(p, sizeof(p), "%s/20240115_221000_BRP.edf", dir);
    f = fopen(p, "wb");
    if (f) { fputs("garbage", f); fclose(f); }
    char old_bad[760], new_bad[760], drift_path[760], crc_path[760];
    snprintf(old_bad, sizeof(old_bad), "%s.bad", p);
    snprintf(new_bad, sizeof(new_bad), "%s.bad.1", p);
    f = fopen(old_bad, "w");
    if (f) { fputs("prior quarantine", f); fclose(f); }
    snprintf(crc_path, sizeof(crc_path), "%s/20240115_221000_BRP.crc", dir);
    f = fopen(crc_path, "w");
    if (f) { fputs("checksum", f); fclose(f); }
    snprintf(drift_path, sizeof(drift_path), "%s/_bridge_drift.json", dir);
    f = fopen(drift_path, "w");
    if (f) { fputs("{\"source_of_truth\":{\"clock_drift_ms\":\"1000\"}}", f); fclose(f); }
    snprintf(dir, sizeof(dir), "%s/20240116", IMPORT_DIR);
    build_session_dir(dir, "20240116_221000", "20240116_221000", false, 2024, 1, 16);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(file_exists(p), "o3: short source remains staged for retry");
    CHECK(t.sessions_imported == 1, "o3: the healthy day still imports");
    f = fopen(old_bad, "r");
    CHECK(f && fgetc(f) == 'p', "o3: previous quarantine is not overwritten");
    if (f) fclose(f);
    CHECK(!file_exists(new_bad), "o3: ambiguous short source is not renamed");
    CHECK(file_exists(crc_path) && file_exists(drift_path),
          "o3: quarantined sources keep checksum and drift sidecars");
    snprintf(h2, sizeof(h2), "%s/20240116", IMPORT_DIR);
    CHECK(!file_exists(h2), "o3: healthy day's husk removed");
    edf_import_ctx_destroy(c);

    printf("phase o OK (%d checks)\n", g_checks);
}

static void phase_p(void)
{
    fresh_tree();
    char source[700], blocked[700];
    FILE *meta = fopen(SD_DEVICE_METADATA_PATH, "w");
    CHECK(meta != NULL, "create other-machine metadata");
    if (meta) {
        fputs("{\"ident\":{\"SerialNumber\":\"fixture-old\"},\"settings\":{\"old\":true}}", meta);
        fclose(meta);
    }
    static int16_t date[] = {19737}, mode[] = {3}, pressure[] = {400};
    const fx_sig_t sig[] = {
        {"Date", "d", 0, 40000, 0, 40000, 1, date, NULL, 0},
        {"Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0},
        {"S.C.Press", "cmH2O", 0, 40, 0, 2000, 1, pressure, NULL, 0},
    };
    snprintf(source, sizeof(source), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 3, 0);
    snprintf(blocked, sizeof(blocked), "%s/20240115.native.settings.json.tmp",
             SD_SUMMARIES_DIR);
    CHECK(mkdir(blocked, 0775) == 0, "create blocked temporary path");
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t u;
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "failed snapshot retains root for a later scan");
    CHECK(file_exists(source), "failed root pass must retain source STR");
    CHECK(rmdir(blocked) == 0, "remove test-created blocker");
    edf_import_ctx_destroy(c);
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.settings_written == 1,
          "retry writes imported settings");
    CHECK(!file_exists(source), "successful retry consumes source STR");
    cJSON *kept = parse_json_file(SD_DEVICE_METADATA_PATH);
    cJSON *kept_ident = cJSON_GetObjectItem(kept, "ident");
    cJSON *kept_serial = cJSON_GetObjectItem(kept_ident, "SerialNumber");
    CHECK(cJSON_IsString(kept_serial) && !strcmp(kept_serial->valuestring, "fixture-old"),
          "different machine must not replace cached identity");
    cJSON_Delete(kept);
    edf_import_ctx_destroy(c);
    mode[0] = -1;
    pressure[0] = -1;
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 3, 0);
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.settings_written == 1,
          "new unknown STR record invalidates earlier settings");
    char settings_path[700];
    snprintf(settings_path, sizeof(settings_path), "%s/20240115.native.settings.json",
             SD_SUMMARIES_DIR);
    cJSON *unknown = parse_json_file(settings_path);
    cJSON *profiles = cJSON_GetObjectItem(unknown, "_as11_edf_settings");
    CHECK(cJSON_IsObject(profiles) && cJSON_GetArraySize(profiles) == 0,
          "unknown record must not retain previous settings");
    cJSON_Delete(unknown);
    edf_import_ctx_destroy(c);
    printf("phase p OK (%d checks)\n", g_checks);
}

static void phase_q(void)
{
    fresh_tree();
    char source[700], ident[700], snapshot[700];
    static int16_t date[] = {19737}, mode[] = {3}, pressure[] = {400};
    const fx_sig_t sig[] = {
        {"Date", "d", 0, 40000, 0, 40000, 1, date, NULL, 0},
        {"Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0},
        {"S.C.Press", "cmH2O", 0, 40, 0, 2000, 1, pressure, NULL, 0},
    };
    snprintf(source, sizeof(source), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 3, 0);
    snprintf(ident, sizeof(ident), "%s/Identification.json", IMPORT_DIR);
    FILE *f = fopen(ident, "w");
    CHECK(f != NULL, "create conflicting identification");
    if (f) {
        fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{\"Product\":"
              "{\"SerialNumber\":\"22188888888\",\"PlatformIdentifier\":46}}}}", f);
        fclose(f);
    }
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t u;
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "retain mismatched root identity");
    CHECK(file_exists(source) && file_exists(ident), "retain mismatched root files");
    edf_import_ctx_destroy(c);

    f = fopen(ident, "w");
    CHECK(f != NULL, "correct fixture identity");
    if (f) {
        fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{\"Product\":"
              "{\"SerialNumber\":\"22199999999\",\"PlatformIdentifier\":46}}}}", f);
        fclose(f);
    }
    snprintf(snapshot, sizeof(snapshot), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    f = fopen(snapshot, "w");
    CHECK(f != NULL, "create existing other-machine snapshot");
    if (f) {
        fputs("{\"marker\":\"preserve\",\"_somnotrace_provenance\":"
              "{\"version\":1,\"source\":\"imported_str\",\"day\":\"20240115\","
              "\"serial\":\"22188888888\",\"local_sessions\":[]}}", f);
        fclose(f);
    }
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "reject other-machine snapshot overwrite");
    cJSON *old = parse_json_file(snapshot);
    CHECK(old && cJSON_GetObjectItem(old, "marker"), "preserve existing snapshot");
    cJSON_Delete(old);
    CHECK(file_exists(source), "retain STR after snapshot conflict");
    edf_import_ctx_destroy(c);
    f = fopen(snapshot, "w");
    CHECK(f != NULL, "create same-machine snapshot");
    if (f) {
        fputs("{\"marker\":\"preserve\",\"_as11_edf_settings\":{},\"_somnotrace_provenance\":"
              "{\"version\":1,\"source\":\"native_str_day\",\"day\":\"20240115\","
              "\"family\":\"AS11\",\"serial\":\"22199999999\",\"local_sessions\":[]}}", f);
        fclose(f);
    }
    char day_dir[700], session_path[800], ident_path[800];
    snprintf(day_dir, sizeof(day_dir), "%s/20240115", SD_STREAMS_DIR);
    mkpath(day_dir);
    snprintf(session_path, sizeof(session_path), "%s/20240115_220000_session.json", day_dir);
    snprintf(ident_path, sizeof(ident_path), "%s/20240115_220000_ident.json", day_dir);
    f = fopen(session_path, "w");
    CHECK(f != NULL, "create local session");
    if (f) {
        fputs("{\"source_serial\":\"22188888888\",\"source_device_family\":\"AS11\"}", f);
        fclose(f);
    }
    f = fopen(ident_path, "w");
    CHECK(f != NULL, "create local other-machine identity");
    if (f) { fputs("{\"SerialNumber\":\"22188888888\"}", f); fclose(f); }
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "reject day with another machine's session");
    old = parse_json_file(snapshot);
    CHECK(old && !cJSON_GetObjectItem(old, "marker"), "preserve native evidence despite session conflict");
    cJSON_Delete(old);
    CHECK(file_exists(source), "retain STR after session conflict");
    edf_import_ctx_destroy(c);
    printf("phase q OK (%d checks)\n", g_checks);
}

static void phase_r(void)
{
    static int16_t dates[] = {19737, 19738}, modes[] = {3, 3}, pressures[] = {400, 450};
    const fx_sig_t signals[] = {
        {"Date", "d", 0, 40000, 0, 40000, 1, dates, NULL, 0},
        {"Mode", "", 0, 32, 0, 32, 1, modes, NULL, 0},
        {"S.C.Press", "cmH2O", 0, 40, 0, 2000, 1, pressures, NULL, 0},
    };
    char source[700], dir[700], path[800];
    fresh_tree();
    snprintf(source, sizeof(source), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 2, 2, signals, 3, 0);
    snprintf(dir, sizeof(dir), "%s/20240115", SD_STREAMS_DIR);
    mkpath(dir);
    snprintf(path, sizeof(path), "%s/20240115_220000_session.json", dir);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL, "create unverified local session");
    if (f) { fputs("{}", f); fclose(f); }
    snprintf(dir, sizeof(dir), "%s/20240117", DATALOG_DAY);
    build_session_dir(dir, "20240117_221000", "20240117_221000", false, 2024, 1, 17);

    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t u;
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.root_retained &&
          u.settings_written == 2, "unverified session does not block native daily evidence");
    CHECK(!file_exists(source), "consume successfully retained STR");
    snprintf(path, sizeof(path), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    CHECK(file_exists(path), "store native settings independently of session coverage");
    snprintf(path, sizeof(path), "%s/20240115.spool", SD_SUMMARIES_DIR);
    CHECK(file_exists(path), "write missing native summary day");
    snprintf(path, sizeof(path), "%s/20240116.native.settings.json", SD_SUMMARIES_DIR);
    CHECK(file_exists(path), "import independent day settings");
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_imported == 1,
          "retained root does not starve queued sessions");
    CHECK(!file_exists(source), "root remains consumed after session import");
    edf_import_ctx_destroy(c);

    for (int kind = 0; kind < 5; kind++) {
        fresh_tree();
        snprintf(source, sizeof(source), "%s/STR.edf", IMPORT_DIR);
        if (kind == 0) {
            f = fopen(source, "w");
            if (f) { fputs("not EDF", f); fclose(f); }
        } else if (kind == 1) {
            fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                         2024, 1, 15, 0, 0, 0, "", "86400", 2, 1, signals, 3, 0);
        } else if (kind == 2) {
            const fx_sig_t other[] = {
                {"Flow.40ms", "", 0, 100, 0, 100, 1, pressures, NULL, 0},
            };
            fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                         2024, 1, 15, 0, 0, 0, "", "60", 1, 1, other, 1, 0);
        } else if (kind == 3) {
            fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                         2024, 1, 15, 0, 0, 0, "", "60", 1, 1, signals, 3, 0);
        } else {
            fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                         2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, signals, 1, 0);
        }
        snprintf(dir, sizeof(dir), "%s/20240117", DATALOG_DAY);
        build_session_dir(dir, "20240117_221000", "20240117_221000", false, 2024, 1, 17);
        c = edf_import_ctx_create();
        CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
              "malformed, truncated or non-STR root retained");
        CHECK(file_exists(source), "invalid STR not consumed");
        CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_imported == 1,
              "invalid root does not starve queued sessions");
        edf_import_ctx_destroy(c);
    }

    fresh_tree();
    f = fopen(SD_DEVICE_METADATA_PATH, "w");
    if (f) { fputs("{\"ident\":{\"SerialNumber\":\"old\"},\"settings\":{\"old\":true}}", f); fclose(f); }
    snprintf(dir, sizeof(dir), "%s/SETTINGS", IMPORT_DIR);
    mkpath(dir);
    snprintf(path, sizeof(path), "%s/CurrentSettings.json", dir);
    f = fopen(path, "w");
    if (f) { fputs("{\"FlowGenerator\":{\"new\":true}}", f); fclose(f); }
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "retain identity-less settings import");
    CHECK(file_exists(path), "identity-less settings source is retained");
    cJSON *metadata = parse_json_file(SD_DEVICE_METADATA_PATH);
    cJSON *settings = cJSON_GetObjectItem(metadata, "settings");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(settings, "old")) &&
          !cJSON_GetObjectItem(settings, "new"), "do not pair unknown settings with old identity");
    cJSON_Delete(metadata);
    edf_import_ctx_destroy(c);
    printf("phase r OK (%d checks)\n", g_checks);
}

static void phase_store_budget(void)
{
    fresh_tree();
    static int16_t date[] = {19737}, mode[] = {3}, pressure[] = {400};
    const fx_sig_t signals[] = {
        {"Date", "d", 0, 40000, 0, 40000, 1, date, NULL, 0},
        {"Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0},
        {"S.C.Press", "cmH2O", 0, 40, 0, 2000, 1, pressure, NULL, 0},
    };
    char source[700];
    snprintf(source, sizeof(source), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, signals, 3, 0);
    CHECK(source_store_set_budget(1) == ESP_OK, "limit source store for test");
    edf_import_ctx_t *ctx = edf_import_ctx_create();
    edf_import_unit_t unit;
    CHECK(ctx && edf_import_process_next(ctx, &unit) == ESP_OK &&
          unit.root_retained && unit.settings_written == 1 && unit.spools_written == 1,
          "source-store failure retains input without blocking valid daily import");
    CHECK(file_exists(source), "source remains staged without archival storage");
    edf_import_ctx_destroy(ctx);
    edf_import_test_mark_root_retry(1000000);
    CHECK(edf_import_test_defer_root_retry(2000000, false),
          "unchanged retained root is backed off");
    CHECK(!edf_import_test_defer_root_retry(2000000, true),
          "pending session groups bypass root backoff");
    CHECK(!edf_import_test_defer_root_retry(3601000000LL, false),
          "retained root is retried after one hour");

    /* edf_import_work_due() uses imp_monotonic_us(): IMP_NATIVE_DIRTY still
     * demands a wakeup even while root retry is backed off; once that marker is
     * cleared, an unchanged retained root suppresses background wakeups. */
    char dirty_marker[700];
    snprintf(dirty_marker, sizeof(dirty_marker), "%s/native-str.needs_rebuild", SD_SUMMARIES_DIR);
    edf_import_test_set_monotonic_us(1000000);
    edf_import_test_mark_root_retry(1000000);
    CHECK(edf_import_work_due(), "native rebuild marker keeps sync wakeup active");
    CHECK(unlink(dirty_marker) == 0, "clear native rebuild marker");
    edf_import_test_mark_root_retry(1000000);
    edf_import_test_set_monotonic_us(2000000);
    CHECK(edf_import_pending(), "pending stays true during retained-root backoff");
    CHECK(!edf_import_work_due(), "sync wakeup suppressed during retained-root backoff");

    char added_ident[700];
    snprintf(added_ident, sizeof(added_ident), "%s/Identification.json", IMPORT_DIR);
    FILE *change = fopen(added_ident, "w");
    CHECK(change != NULL, "create changed root dependency");
    if (change) { fputs("{}", change); fclose(change); }
    CHECK(!edf_import_test_defer_root_retry(2000000, false),
          "changed root dependency bypasses backoff");
    CHECK(edf_import_work_due(), "changed root dependency triggers sync wakeup");
    CHECK(unlink(added_ident) == 0, "remove test-owned dependency");
    edf_import_test_mark_root_retry(1000000);
    edf_import_test_set_monotonic_us(2000000);
    CHECK(!edf_import_work_due(), "backoff re-engages after dependency removed");
    edf_import_test_set_monotonic_us(3601000000LL);
    CHECK(edf_import_work_due(), "expired backoff triggers sync wakeup");
    edf_import_test_set_monotonic_us(-1);
    CHECK(source_store_set_budget(SOURCE_STORE_DEFAULT_BUDGET) == ESP_OK, "restore store budget");
    char day_file[700], backup[740];
    snprintf(day_file, sizeof(day_file), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    snprintf(backup, sizeof(backup), "%s.replace-backup", day_file);
    CHECK(rename(day_file, backup) == 0, "stage prior day as interrupted FAT backup");
    change = fopen(day_file, "w");
    CHECK(change != NULL, "create incomplete replacement");
    if (change) { fputs("{}", change); fclose(change); }
    ctx = edf_import_ctx_create();
    CHECK(ctx && edf_import_process_next(ctx, &unit) == ESP_OK &&
          !unit.root_retained && unit.settings_written == 0 && unit.spools_written == 0,
          "retry archives source without rewriting unchanged days");
    CHECK(!file_exists(source), "archived source consumed after retry");
    CHECK(!file_exists(backup), "retry restored prior daily record before validation");
    edf_import_ctx_destroy(ctx);
}

static void phase_s(void)
{
    char ident[800], settings[800], temp[700], dir[512];
    fresh_tree();
    snprintf(ident, sizeof(ident), "%s/Identification.json", IMPORT_DIR);
    FILE *f = fopen(ident, "w");
    CHECK(f != NULL, "s1: create identification");
    if (f) {
        fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{\"Product\":"
              "{\"SerialNumber\":\"22199999999\",\"PlatformIdentifier\":46}}}}", f);
        fclose(f);
    }
    snprintf(dir, sizeof(dir), "%s/SETTINGS", IMPORT_DIR);
    mkpath(dir);
    snprintf(settings, sizeof(settings), "%s/CurrentSettings.json", dir);
    f = fopen(settings, "w");
    CHECK(f != NULL, "s1: create settings");
    if (f) { fputs("{\"FlowGenerator\":{\"fixture\":true}}", f); fclose(f); }
    snprintf(temp, sizeof(temp), "%s.tmp", SD_DEVICE_METADATA_PATH);
    CHECK(mkdir(temp, 0775) == 0, "s1: block metadata write");
    char queued[800];
    snprintf(queued, sizeof(queued), "%s/20240117", DATALOG_DAY);
    build_session_dir(queued, "20240117_221000", "20240117_221000", false, 2024, 1, 17);
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t u;
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "s1: metadata failure retains root");
    CHECK(file_exists(ident) && file_exists(settings), "s1: failed root sources retained");
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_imported == 1,
          "s1: failed root does not block independent day");
    CHECK(rmdir(temp) == 0, "s1: remove fixture blocker");
    edf_import_ctx_destroy(c);
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.root_retained,
          "s1: retry commits root metadata");
    CHECK(!file_exists(ident) && !file_exists(settings), "s1: committed sources consumed");
    cJSON *metadata = parse_json_file(SD_DEVICE_METADATA_PATH);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(metadata, "settings"), "fixture")),
          "s1: source settings durably saved");
    cJSON_Delete(metadata);
    edf_import_ctx_destroy(c);

    fresh_tree();
    f = fopen(SD_DEVICE_METADATA_PATH, "w");
    if (f) {
        fputs("{\"ident\":{\"SerialNumber\":\"old\",\"PlatformIdentifier\":46},"
              "\"settings\":{\"old\":true}}", f);
        fclose(f);
    }
    f = fopen(ident, "w");
    if (f) {
        fputs("{\"FlowGenerator\":{\"IdentificationProfiles\":{\"Product\":"
              "{\"SerialNumber\":\"22199999999\",\"PlatformIdentifier\":46}}}}", f);
        fclose(f);
    }
    mkpath(dir);
    f = fopen(settings, "w");
    if (f) { fputs("{\"FlowGenerator\":{\"new\":true}}", f); fclose(f); }
    snprintf(dir, sizeof(dir), "%s/20240117", DATALOG_DAY);
    build_session_dir(dir, "20240117_221000", "20240117_221000", false, 2024, 1, 17);
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained,
          "s2: foreign current settings retained rather than lost");
    CHECK(file_exists(ident) && file_exists(settings), "s2: root files preserved");
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_imported == 1,
          "s2: unrelated queued session still imports");
    metadata = parse_json_file(SD_DEVICE_METADATA_PATH);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(metadata, "settings"), "old")),
          "s2: existing cache preserved");
    cJSON_Delete(metadata);
    edf_import_ctx_destroy(c);

    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/20240115", DATALOG_DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", false, 2024, 1, 15);
    snprintf(queued, sizeof(queued), "%s/20240116", DATALOG_DAY);
    build_session_dir(queued, "20240116_221000", "20240116_221000", false, 2024, 1, 16);
    snprintf(temp, sizeof(temp), "%s/20240115", SD_STREAMS_DIR);
    mkpath(temp);
    snprintf(temp, sizeof(temp), "%s/20240115/20240115_221000_ident.json.tmp", SD_STREAMS_DIR);
    CHECK(mkdir(temp, 0775) == 0, "s3: block session identity write");
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_skipped == 1,
          "s3: unowned identity artifact defers publication");
    snprintf(ident, sizeof(ident), "%s/20240115_221000_BRP.edf", dir);
    CHECK(file_exists(ident), "s3: valid input retained under its original name");
    snprintf(queued, sizeof(queued), "%s/20240115_221000_BRP.edf.bad", dir);
    CHECK(!file_exists(queued), "s3: I/O failure is not mislabeled corrupt");
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_imported == 1,
          "s3: failed group does not starve later day");
    CHECK(rmdir(temp) == 0, "s3: remove fixture blocker");
    edf_import_ctx_destroy(c);
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.sessions_imported == 1,
          "s3: retained session succeeds on later retry");
    edf_import_ctx_destroy(c);
    printf("phase s OK (%d checks)\n", g_checks);
}

static void phase_native_corruption(void)
{
    static int16_t dates[] = {19737, 19738}, modes[] = {3, 3}, pressures[] = {400, 450};
    const fx_sig_t signals[] = {
        {"Date", "d", 0, 40000, 0, 40000, 1, dates, NULL, 0},
        {"Mode", "", 0, 32, 0, 32, 1, modes, NULL, 0},
        {"S.C.Press", "cmH2O", 0, 40, 0, 2000, 1, pressures, NULL, 0},
    };
    char source[700], snapshot[700], bad[750], previous[750], next_day[700], temp[750];
    snprintf(source, sizeof(source), "%s/STR.edf", IMPORT_DIR);
    snprintf(snapshot, sizeof(snapshot), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    snprintf(bad, sizeof(bad), "%s.bad.1", snapshot);
    snprintf(previous, sizeof(previous), "%s.bad", snapshot);
    snprintf(next_day, sizeof(next_day), "%s/20240116.native.settings.json", SD_SUMMARIES_DIR);
    snprintf(temp, sizeof(temp), "%s.tmp", snapshot);

    fresh_tree();
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 2, 2, signals, 3, 0);
    FILE *f = fopen(snapshot, "wb");
    CHECK(f != NULL, "create zeroed native snapshot");
    if (f) {
        for (int i = 0; i < 512; i++) fputc(0, f);
        fputs("damaged tail", f);
        fclose(f);
    }
    f = fopen(previous, "wb");
    if (f) { fputs("previous quarantine", f); fclose(f); }
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t u;
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.root_retained &&
          u.settings_written == 2, "recover damaged day and continue to later day");
    CHECK(!file_exists(source) && file_exists(next_day),
          "successful recovery consumes source and imports later day");
    cJSON *recovered = parse_json_file(snapshot);
    cJSON *fields = cJSON_GetObjectItem(recovered, "_as11_edf_settings");
    CHECK(cJSON_IsObject(fields) && cJSON_IsNumber(cJSON_GetObjectItem(fields, "Mode")),
          "recovered snapshot contains native settings");
    cJSON_Delete(recovered);
    f = fopen(bad, "rb");
    CHECK(f && fgetc(f) == 0, "corrupt bytes preserved in a distinct quarantine");
    if (f) fclose(f);
    char *old = read_text(previous);
    CHECK(old && !strcmp(old, "previous quarantine"), "earlier quarantine is preserved");
    free(old);
    edf_import_ctx_destroy(c);

    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 2, 2, signals, 3, 0);
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.root_retained &&
          u.settings_written == 0, "reimport after recovery is idempotent");
    edf_import_ctx_destroy(c);

    fresh_tree();
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 2, 2, signals, 3, 0);
    f = fopen(snapshot, "wb");
    if (f) { fputc(0, f); fclose(f); }
    CHECK(mkdir(temp, 0775) == 0, "block recovery temporary file");
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained &&
          file_exists(source) && file_exists(previous),
          "failed recovery preserves source and quarantined bytes");
    edf_import_ctx_destroy(c);
    CHECK(rmdir(temp) == 0, "remove test-created write blocker");
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && !u.root_retained &&
          file_exists(snapshot) && file_exists(previous),
          "retry after interrupted recovery reconstructs snapshot");
    edf_import_ctx_destroy(c);

    fresh_tree();
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 2, 2, signals, 3, 0);
    f = fopen(snapshot, "wb");
    if (f) { fputs("{\"incomplete\":", f); fclose(f); }
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained &&
          file_exists(snapshot) && !file_exists(previous),
          "uncertain parse failure is retained rather than misclassified");
    edf_import_ctx_destroy(c);

    fresh_tree();
    fx_write_edf(source, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 2, 2, signals, 3, 0);
    f = fopen(source, "r+b");
    CHECK(f != NULL, "open synthetic STR for checksum failure");
    if (f) {
        fseek(f, 256 + 256 * 4, SEEK_SET);
        int ch = fgetc(f);
        fseek(f, -1, SEEK_CUR);
        fputc(ch ^ 1, f);
        fclose(f);
    }
    f = fopen(snapshot, "wb");
    if (f) { fputc(0, f); fclose(f); }
    c = edf_import_ctx_create();
    CHECK(edf_import_process_next(c, &u) == ESP_OK && u.root_retained &&
          file_exists(snapshot) && !file_exists(previous),
          "bad STR record cannot repair or quarantine existing snapshot");
    edf_import_ctx_destroy(c);
    printf("native corruption recovery OK (%d checks)\n", g_checks);
}

static void remove_fixture_kind(const char *dir, const char *prefix, const char *kind)
{
    char path[640];
    snprintf(path, sizeof(path), "%s/%s_%s.edf", dir, prefix, kind);
    CHECK(unlink(path) == 0, "remove synthetic fixture");
}

static void write_growing_brp(const char *dir, int records, bool changed_prefix)
{
    char path[640];
    int16_t flow[25 * 180] = {0}, press[25 * 180] = {0};
    if (changed_prefix) flow[0] = 100;
    const fx_sig_t sig[] = {
        { "Flow.40ms", "L/s", -2.0, 3.0, -1000, 1500, 25, flow, NULL, 0 },
        { "Press.40ms", "cmH2O", 0, 40, 0, 2000, 25, press, NULL, 0 },
    };
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    fx_write_edf(path, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 7, "", "1",
                 records, records, sig, 2, 0);
}

static void write_brp_with_extra(const char *dir, int records, bool changed_prefix)
{
    char path[640];
    int16_t flow[150] = {0}, press[150] = {0}, extra[6] = {0};
    if (changed_prefix) extra[0] = 100;
    const fx_sig_t sig[] = {
        { "Flow.40ms", "L/s", -2.0, 3.0, -1000, 1500, 25, flow, NULL, 0 },
        { "Press.40ms", "cmH2O", 0, 40, 0, 2000, 25, press, NULL, 0 },
        { "ExtraSignal", "", 0, 100, 0, 100, 1, extra, NULL, 0 },
    };
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    fx_write_edf(path, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 22, 10, 7, "", "1",
                 records, records, sig, 3, 0);
}

static void write_mask_str(bool split, bool incomplete)
{
    static int16_t date[] = {19737}, mode[] = {3};
    int16_t on[] = {610, split ? 637 : -1};
    int16_t off[] = {incomplete ? -1 : (split ? 620 : 700), split ? 700 : -1};
    const fx_sig_t sig[] = {
        { "Date", "d", 0, 32767, 0, 32767, 1, date, NULL, 0 },
        { "Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0 },
        { "MaskOn", "min", 0, 1440, 0, 1440, 2, on, NULL, 0 },
        { "MaskOff", "min", 0, 1440, 0, 1440, 2, off, NULL, 0 },
    };
    char path[640];
    snprintf(path, sizeof(path), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(path, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 4, 0);
}

static void write_near_mask_str(void)
{
    int16_t date[] = {19737}, mode[] = {3};
    int16_t on[] = {609, 610}, off[] = {610, 700};
    const fx_sig_t sig[] = {
        { "Date", "d", 0, 32767, 0, 32767, 1, date, NULL, 0 },
        { "Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0 },
        { "MaskOn", "min", 0, 1440, 0, 1440, 2, on, NULL, 0 },
        { "MaskOff", "min", 0, 1440, 0, 1440, 2, off, NULL, 0 },
    };
    char path[640];
    snprintf(path, sizeof(path), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(path, "SRN=22199999999 MID=46 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 4, 0);
}

/* Machine-side STR.edf grows the current day's MaskOn/MaskOff vectors in
 * place — same name, same record shape, more pairs. */
static void write_mask_str_pairs(const int16_t *on, const int16_t *off,
                                 int n, const char *rec_id)
{
    int16_t date[] = {19737}, mode[] = {3};
    const fx_sig_t sig[] = {
        { "Date", "d", 0, 32767, 0, 32767, 1, date, NULL, 0 },
        { "Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0 },
        { "MaskOn", "min", 0, 1440, 0, 1440, n, on, NULL, 0 },
        { "MaskOff", "min", 0, 1440, 0, 1440, n, off, NULL, 0 },
    };
    char path[640];
    snprintf(path, sizeof(path), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(path, rec_id,
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 4, 0);
}

static char *file_snapshot(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc(*n ? *n : 1);
    if (b && fread(b, 1, (size_t)*n, f) != (size_t)*n) { free(b); b = NULL; }
    fclose(f);
    return b;
}

static void phase_incremental_sources(void)
{
    char dir[300], path[700], mp[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    snprintf(mp, sizeof(mp), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    int units;
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t t = drain(c, &units);
    CHECK(t.sessions_imported == 1 && file_exists(mp),
          "annotation-only session created with source anchors");
    edf_import_ctx_destroy(c);

    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    snprintf(path, sizeof(path), "%s/_bridge_drift.json", dir);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL, "open synthetic drift sidecar");
    if (f) {
        fputs("{\"source_of_truth\":{\"clock_drift_ms\":\"14400000\","
              "\"half_ms\":300,\"valid\":true}}", f);
        fclose(f);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    CHECK(t.sessions_imported == 1 && t.sessions_failed == 0,
          "late waveforms augment the annotation session");
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240116_021007_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(!file_exists(path), "changed drift does not create another session");
    cJSON *m = parse_json_file(mp);
    CHECK(m != NULL, "augmented manifest parses");
    if (m) {
        cJSON *v = cJSON_GetObjectItem(m, "brp_samples");
        CHECK(cJSON_IsNumber(v) && v->valueint == 75, "late flow retained");
        v = cJSON_GetObjectItem(m, "clock_drift_ms");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 0,
              "existing session clock domain stays consistent");
        v = cJSON_GetObjectItem(m, "waveform_offset_ms");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 7000,
              "late waveform offset retained");
    }
    cJSON_Delete(m);
    snprintf(path, sizeof(path), "%s/20240115.spool", SD_SUMMARIES_DIR);
    CHECK(import_spool_is_synthetic(path), "synthetic spool carries its provenance");
    snprintf(path, sizeof(path), "%s/20240115.imported.spool", SD_SUMMARIES_DIR);
    CHECK(file_exists(path), "late waveforms refresh a separate imported summary");
    write_mask_str(false, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115.native.spool", SD_SUMMARIES_DIR);
    CHECK(file_exists(path), "late native STR gets a separate authoritative summary");

    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "EVE-only session imports");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240115_221000_events.snt",
             SD_STREAMS_DIR, DAY);
    char *late_csl_events = read_events_text(path);
    CHECK(t.sessions_imported == 1 && late_csl_events &&
          strstr(late_csl_events, "ObstructiveApneaEnd") &&
          strstr(late_csl_events, "CsrStart"),
          "late CSL augments EVE without discarding earlier events");
    free(late_csl_events);

    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "Unknown machine");
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 0,
          "unidentified annotation group remains staged");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "Unknown machine");
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    char late_manifest[700];
    snprintf(late_manifest, sizeof(late_manifest), "%s/%s/20240115_221007_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 0 && file_exists(path) && !file_exists(late_manifest),
          "unverified late waveforms stay staged instead of creating a duplicate");

    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "waveform-first session imports");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240115_221007_session.json",
             SD_STREAMS_DIR, DAY);
    m = parse_json_file(path);
    CHECK(t.sessions_imported == 1 && m && !file_exists(mp),
          "earlier annotation augments waveform-first session");
    if (m) {
        cJSON *v = cJSON_GetObjectItem(m, "start_epoch_ms");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 1705356600000.0,
              "session start follows annotation anchor");
        v = cJSON_GetObjectItem(m, "waveform_offset_ms");
        CHECK(cJSON_IsNumber(v) && v->valuedouble == 7000,
              "waveform remains at its original timestamp");
    }
    cJSON_Delete(m);

    fresh_tree();
    mkpath(dir);
    write_growing_brp(dir, 60, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115.spool", SD_SUMMARIES_DIR);
    size_t spool_len = 0;
    uint8_t *spool = read_bin(path, &spool_len);
    CHECK(spool && pb_find_varint(spool, spool_len, 5) == 1,
          "initial derived summary records one minute");
    free(spool);
    mkpath(dir);
    write_growing_brp(dir, 120, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115.imported.spool", SD_SUMMARIES_DIR);
    spool = read_bin(path, &spool_len);
    CHECK(spool && pb_find_varint(spool, spool_len, 5) == 2,
          "growing waveform refreshes derived summary duration");
    free(spool);
    snprintf(path, sizeof(path), "%s/20240115.spool", SD_SUMMARIES_DIR);
    spool = read_bin(path, &spool_len);
    CHECK(spool && pb_find_varint(spool, spool_len, 5) == 1,
          "summary refresh leaves the original spool untouched");
    free(spool);

    fresh_tree();
    mkpath(dir);
    write_brp_with_extra(dir, 3, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "source with extra signal imports");
    mkpath(dir);
    write_brp_with_extra(dir, 6, true);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    CHECK(file_exists(path) && t.sessions_imported == 0,
          "growing source with changed unconverted prefix stays staged");
    snprintf(path, sizeof(path), "%s/%s/20240115_221007_session.json",
             SD_STREAMS_DIR, DAY);
    m = parse_json_file(path);
    CHECK(m && cJSON_GetObjectItem(m, "brp_samples")->valueint == 75,
          "unconverted conflict leaves previous waveform intact");
    cJSON_Delete(m);
    write_brp_with_extra(dir, 6, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(path);
    CHECK(t.sessions_imported == 1 && m &&
          cJSON_GetObjectItem(m, "brp_samples")->valueint == 150,
          "verified original EDF prefix permits an append");
    cJSON_Delete(m);
    mkpath(dir);
    write_brp_with_extra(dir, 6, true);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    CHECK(t.sessions_imported == 0 && file_exists(path),
          "same-length unconverted source change stays staged");

    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    snprintf(path, sizeof(path), "%s/_bridge_drift.json", dir);
    f = fopen(path, "w");
    CHECK(f != NULL, "create synthetic embedded drift evidence");
    if (f) {
        fputs("{\"padding\":\"", f);
        for (int i = 0; i < 1000; i++) fputc('x', f);
        fputs("\"}", f);
        fclose(f);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp);
    CHECK(t.sessions_imported == 1 && m &&
          cJSON_IsObject(cJSON_GetObjectItem(m, "somnobridge_drift")),
          "initial manifest contains embedded drift evidence");
    if (m) {
        char *text = cJSON_PrintUnformatted(m);
        size_t used = text ? strlen(text) : 0;
        free(text);
        size_t pad_len = used < 3400 ? 3400 - used : 0;
        char *pad = malloc(pad_len + 1);
        CHECK(pad != NULL && pad_len > 0, "reserve synthetic manifest padding");
        if (pad) {
            memset(pad, 'y', pad_len);
            pad[pad_len] = '\0';
            cJSON_AddStringToObject(m, "test_padding", pad);
            free(pad);
            text = cJSON_PrintUnformatted(m);
            f = fopen(mp, "w");
            CHECK(text && f && fputs(text, f) >= 0, "write synthetic near-cap manifest");
            if (f) fclose(f);
            free(text);
        }
    }
    cJSON_Delete(m);
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp);
    cJSON *ref = cJSON_GetObjectItem(m, "somnobridge_drift_file");
    snprintf(path, sizeof(path), "%s/%s/20240115_221000_bridge_drift.json",
             SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 1 && cJSON_IsString(ref) && file_exists(path),
          "growing manifest relocates rather than discards embedded drift");
    cJSON *saved_drift = parse_json_file(path);
    cJSON *padding = cJSON_GetObjectItem(saved_drift, "padding");
    CHECK(cJSON_IsString(padding) && strlen(padding->valuestring) == 1000,
          "relocated drift retains original evidence");
    cJSON_Delete(saved_drift);
    cJSON_Delete(m);

    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    write_growing_brp(dir, 3, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "initial synthetic recording imported");
    mkpath(dir);
    write_growing_brp(dir, 6, false);
    char blocker[720], pending[720];
    snprintf(blocker, sizeof(blocker), "%s.tmp", mp);
    snprintf(pending, sizeof(pending), "%s/%s/20240115_221000_augment.pending",
             SD_STREAMS_DIR, DAY);
    CHECK(mkdir(blocker, 0775) == 0, "block manifest commit for fault injection");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    CHECK(t.sessions_failed > 0 && file_exists(path) && file_exists(pending),
          "failed manifest commit retains source and recovery marker");
    CHECK(rmdir(blocker) == 0, "remove synthetic write blocker");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp);
    CHECK(t.sessions_imported == 1 && m, "growing waveform updates existing session");
    CHECK(!file_exists(pending), "successful retry clears recovery marker");
    if (m) {
        cJSON *v = cJSON_GetObjectItem(m, "brp_samples");
        CHECK(cJSON_IsNumber(v) && v->valueint == 150, "extended samples preserved");
    }
    cJSON_Delete(m);
    mkpath(dir);
    write_growing_brp(dir, 6, true);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_221007_BRP.edf", dir);
    CHECK(file_exists(path) && t.sessions_imported == 0,
          "conflicting rewrite remains staged without replacing samples");
    m = parse_json_file(mp);
    if (m) {
        cJSON *v = cJSON_GetObjectItem(m, "brp_samples");
        CHECK(cJSON_IsNumber(v) && v->valueint == 150, "conflict leaves session intact");
    }
    cJSON_Delete(m);

    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    mkpath(dir);
    static const char e0[] = "+0\x15" "0\x14" "Recording starts\x14\x00";
    static const char e1[] = "+2.1\x15" "9.4\x14" "Obstructive Apnea\x14\x00";
    static const char e2[] = "+5.0\x15" "10\x14" "Hypopnea\x14\x00";
    static const char e3[] = "+25\x15" "10\x14" "Central Apnea\x14\x00";
    const char *const anns[] = {e0, e1, e2, e3};
    const int lens[] = {sizeof(e0)-1, sizeof(e1)-1, sizeof(e2)-1, sizeof(e3)-1};
    snprintf(path, sizeof(path), "%s/20240115_221000_EVE.edf", dir);
    fx_write_real_ann(path, 2024, 1, 15, 22, 10, 0, anns, lens, 4);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240115_221000_events.snt",
             SD_STREAMS_DIR, DAY);
    char *events = read_events_text(path);
    CHECK(t.sessions_imported == 1 && events &&
          strstr(events, "CentralApneaEnd") && strstr(events, "CsrStart"),
          "updated EVE adds events without losing existing CSL");
    free(events);
    mkpath(dir);
    const char *const changed_anns[] = {e0, e2, e3};
    const int changed_lens[] = {sizeof(e0)-1, sizeof(e2)-1, sizeof(e3)-1};
    snprintf(path, sizeof(path), "%s/20240115_221000_EVE.edf", dir);
    fx_write_real_ann(path, 2024, 1, 15, 22, 10, 0, changed_anns, changed_lens, 3);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 0 && file_exists(path),
          "annotation rewrite removing an existing event is retained");
    snprintf(path, sizeof(path), "%s/%s/20240115_221000_events.snt",
             SD_STREAMS_DIR, DAY);
    events = read_events_text(path);
    CHECK(events && strstr(events, "ObstructiveApneaEnd") &&
          strstr(events, "CentralApneaEnd") && strstr(events, "CsrStart"),
          "conflicting annotation rewrite leaves previous events intact");
    free(events);

    fresh_tree();
    fixture_mask_2210("22199999999", "AS11");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    snprintf(path, sizeof(path), "%s/20240115_221000_EVE.edf", dir);
    f = fopen(path, "r+b");
    CHECK(f != NULL, "open annotation for synthetic CRC failure");
    if (f) {
        CHECK(fseek(f, 768, SEEK_SET) == 0, "seek to annotation record");
        int ch = fgetc(f);
        CHECK(ch != EOF && fseek(f, -1, SEEK_CUR) == 0 &&
              fputc(ch ^ 1, f) != EOF, "corrupt annotation record");
        fclose(f);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_failed > 0 && file_exists(path),
          "bad annotation CRC retains all source files for retry");
    CHECK(!file_exists(mp), "bad annotation does not publish a session");

    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    build_session_dir(dir, "20240115_221020", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240115_221020_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 1 && file_exists(path),
          "distinct nearby waveform anchors stay separate");
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221007", "BRP");
    remove_fixture_kind(dir, "20240115_221007", "PLD");
    remove_fixture_kind(dir, "20240115_221007", "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_221000_EVE.edf", dir);
    CHECK(t.sessions_imported == 0 && file_exists(path),
          "ambiguous annotation stays staged rather than merging two sessions");

    fresh_tree();
    mkpath(dir);
    static const char long_event[] = "+1800\x15" "10\x14" "Hypopnea\x14\x00";
    const char *const long_anns[] = {e0, long_event};
    const int long_lens[] = {sizeof(e0)-1, sizeof(long_event)-1};
    snprintf(path, sizeof(path), "%s/20240115_221000_EVE.edf", dir);
    fx_write_real_ann(path, 2024, 1, 15, 22, 10, 0, long_anns, long_lens, 2);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    build_session_dir(dir, "20240115_223715", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_223715_BRP.edf", dir);
    CHECK(t.sessions_imported == 0 && file_exists(path),
          "ambiguous long-gap overlap is retained instead of split");

    fresh_tree();
    build_session_dir(dir, "20240115_223715", "20240115_221000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    const char *const start_only[] = {e0};
    const int start_len[] = {sizeof(e0)-1};
    snprintf(path, sizeof(path), "%s/20240115_221000_EVE.edf", dir);
    fx_write_real_ann(path, 2024, 1, 15, 22, 10, 0, start_only, start_len, 1);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_223715_BRP.edf", dir);
    CHECK(t.sessions_imported == 1 && file_exists(mp) && file_exists(path),
          "27-minute gap without STR evidence remains staged");

    fresh_tree();
    write_mask_str(false, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115.native.mask-intervals.json",
             SD_SUMMARIES_DIR);
    m = parse_json_file(path);
    CHECK(m && cJSON_IsTrue(cJSON_GetObjectItem(m, "complete")),
          "native STR interval retained as machine-specific evidence");
    cJSON_Delete(m);
    build_session_dir(dir, "20240115_223715", "20240115_221000", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240115_223715_session.json",
             SD_STREAMS_DIR, DAY);
    m = parse_json_file(mp);
    CHECK(t.sessions_imported == 1 && m && !file_exists(path),
          "native mask evidence reconciles 27-minute staggered anchors");
    if (m) {
        cJSON *v = cJSON_GetObjectItem(m, "waveform_offset_ms");
        CHECK(cJSON_IsNumber(v) && v->valueint == 1635000,
              "long-gap reconciliation preserves original waveform time");
    }
    cJSON_Delete(m);
    build_session_dir(dir, "20240115_223715", "20240115_221000", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 0 && t.sessions_skipped > 0,
          "long-gap source replay is idempotent");

    fresh_tree();
    write_mask_str(true, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    build_session_dir(dir, "20240115_223715", "20240115_221000", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 2 && file_exists(mp) && file_exists(path),
          "distinct native mask intervals stay separate");

    fresh_tree();
    write_near_mask_str();
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    build_session_dir(dir, "20240115_221030", "20240115_220950", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/%s/20240115_221030_session.json",
             SD_STREAMS_DIR, DAY);
    snprintf(pending, sizeof(pending), "%s/%s/20240115_220950_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 2 && file_exists(path) && file_exists(pending),
          "separate mask intervals override a 40-second filename match");

    fresh_tree();
    build_session_dir(dir, "20240115_120007", "20240115_115950", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_120007", "BRP");
    remove_fixture_kind(dir, "20240115_120007", "PLD");
    remove_fixture_kind(dir, "20240115_120007", "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240114/20240115_115950_session.json",
             SD_STREAMS_DIR);
    CHECK(t.sessions_imported == 1 && file_exists(path),
          "pre-noon annotation lands in the previous reporting day");
    build_session_dir(dir, "20240115_120007", "20240115_115950", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_115950", "EVE");
    remove_fixture_kind(dir, "20240115_115950", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_120007_BRP.edf", dir);
    snprintf(pending, sizeof(pending), "%s/20240115/20240115_120007_session.json",
             SD_STREAMS_DIR);
    CHECK(t.sessions_imported == 0 && file_exists(path) && !file_exists(pending),
          "cross-noon possible match remains staged without a duplicate");

    fresh_tree();
    build_session_dir(dir, "20240115_140000", "20240115_110000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_140000", "BRP");
    remove_fixture_kind(dir, "20240115_140000", "PLD");
    remove_fixture_kind(dir, "20240115_140000", "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "long-gap pre-noon annotation imports");
    build_session_dir(dir, "20240115_140000", "20240115_110000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_110000", "EVE");
    remove_fixture_kind(dir, "20240115_110000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115_140000_BRP.edf", dir);
    CHECK(t.sessions_imported == 0 && file_exists(path),
          "long-gap cross-noon possible match remains staged");

    fresh_tree();
    write_mask_str(false, true);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115.native.mask-intervals.json",
             SD_SUMMARIES_DIR);
    m = parse_json_file(path);
    CHECK(!m || cJSON_IsFalse(cJSON_GetObjectItem(m, "complete")),
          "incomplete mask interval is not treated as evidence");
    cJSON_Delete(m);

    fresh_tree();
    write_mask_str(false, false);
    f = fopen(path, "wb");
    CHECK(f != NULL, "create corrupt synthetic mask evidence");
    if (f) {
        for (int i = 0; i < 512; i++) fputc(0, f);
        fclose(f);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(path);
    snprintf(pending, sizeof(pending), "%s.bad", path);
    CHECK(m && cJSON_IsTrue(cJSON_GetObjectItem(m, "complete")) &&
          file_exists(pending), "corrupt derived masks are quarantined and recovered");
    cJSON_Delete(m);
    printf("incremental source reconciliation OK (%d checks)\n", g_checks);
}

/* A re-pulled STR.edf carries a grown MaskOn/MaskOff table under the same
 * filename (the machine rewrites today's record in place). Re-import must
 * refresh the STR-sourced base spool; an unmarked AS11 spool (live pull, or
 * a pre-marker STR write) stays authoritative and is never rewritten. */
static void phase_str_regrowth(void)
{
    char path[700];
    snprintf(path, sizeof(path), "%s/20240115.spool", SD_SUMMARIES_DIR);
    int16_t on3[] = {610, 640, 660}, off3[] = {620, 650, 700};
    int16_t on5[] = {610, 640, 660, 690, 710};
    int16_t off5[] = {620, 650, 670, 700, 720};

    fresh_tree();
    write_mask_str_pairs(on3, off3, 3, "SRN=22199999999 MID=46 VID=1");
    int units;
    edf_import_ctx_t *c = edf_import_ctx_create();
    drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(file_exists(path), "STR-sourced day summary written");
    CHECK(!import_spool_is_synthetic(path), "STR summary is not synthetic");
    CHECK(import_spool_is_native_str(path), "STR summary carries provenance");
    long n1 = 0;
    char *v1 = file_snapshot(path, &n1);
    CHECK(v1 != NULL, "first STR summary readable");

    write_mask_str_pairs(on5, off5, 5, "SRN=22199999999 MID=46 VID=1");
    c = edf_import_ctx_create();
    drain(c, &units);
    edf_import_ctx_destroy(c);
    long n2 = 0;
    char *v2 = file_snapshot(path, &n2);
    CHECK(v2 != NULL, "refreshed STR summary readable");
    if (v1 && v2) {
        long head = n1 < n2 ? n1 : n2;
        CHECK(n1 != n2 || memcmp(v1, v2, (size_t)head) != 0,
              "regrown STR refreshes the day summary");
    }
    snprintf(path, sizeof(path), "%s/20240115.native.spool",
             SD_SUMMARIES_DIR);
    CHECK(!file_exists(path), "base spool refresh leaves no overlay");
    snprintf(path, sizeof(path),
             "%s/20240115.native.mask-intervals.json", SD_SUMMARIES_DIR);
    cJSON *m = parse_json_file(path);
    CHECK(m != NULL, "regrown mask evidence parses");
    if (m) {
        cJSON *pairs = cJSON_GetObjectItem(m, "pairs");
        CHECK(cJSON_IsArray(pairs) && cJSON_GetArraySize(pairs) == 5,
              "mask evidence tracks all five sessions");
    }
    cJSON_Delete(m);

    /* The identical record re-staged must not rewrite the summary. */
    write_mask_str_pairs(on5, off5, 5, "SRN=22199999999 MID=46 VID=1");
    c = edf_import_ctx_create();
    drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(path, sizeof(path), "%s/20240115.spool", SD_SUMMARIES_DIR);
    long n3 = 0;
    char *v3 = file_snapshot(path, &n3);
    if (v2 && v3)
        CHECK(n2 == n3 && !memcmp(v2, v3, (size_t)n2),
              "unchanged STR does not rewrite the summary");
    free(v1); free(v2); free(v3);

    fresh_tree();
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "create stand-in live summary");
    if (f) { fputs("LIVE", f); fclose(f); }
    write_mask_str_pairs(on5, off5, 5, "SRN=22199999999 MID=46 VID=1");
    c = edf_import_ctx_create();
    drain(c, &units);
    edf_import_ctx_destroy(c);
    long n4 = 0;
    char *v4 = file_snapshot(path, &n4);
    if (v4)
        CHECK(n4 == 4 && !memcmp(v4, "LIVE", 4),
              "unmarked AS11 summary is never rewritten");
    free(v4);
    snprintf(path, sizeof(path), "%s/20240115.native.spool",
             SD_SUMMARIES_DIR);
    CHECK(!file_exists(path),
          "unmarked AS11 summary keeps STR out of the overlay slot");
    printf("STR regrowth OK (%d checks)\n", g_checks);
}

/* Arrival order must not turn a timing guess into durable source ownership. */
static void phase_grouping_arrival_safety(void)
{
    const char *a0 = "20240115_221000";
    const char *a1 = "20240115_221014";
    const char *wave = "20240115_221019";
    char dir[300], source[700], manifest[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    snprintf(manifest, sizeof(manifest), "%s/%s/%s_session.json",
             SD_STREAMS_DIR, DAY, a0);
    int units;
    edf_import_ctx_t *c;
    edf_import_unit_t t;

    fresh_tree();
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    build_session_dir(dir, wave, a1, true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, wave);
    CHECK(t.sessions_imported == 0 && file_exists(source) && !file_exists(manifest),
          "competing annotation stems and wave remain staged");

    fresh_tree();
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, wave, "BRP");
    remove_fixture_kind(dir, wave, "PLD");
    remove_fixture_kind(dir, wave, "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1 && file_exists(manifest),
          "annotation-only cohort may be published independently");
    char *before = read_text(manifest);
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "EVE");
    remove_fixture_kind(dir, a0, "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    char *after = read_text(manifest);
    CHECK(t.sessions_imported == 0 && file_exists(source) && before && after &&
          !strcmp(before, after),
          "later waveform is not timing-joined to earlier annotation");
    free(after);
    build_session_dir(dir, wave, a1, true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    after = read_text(manifest);
    CHECK(t.sessions_imported == 0 && file_exists(source) && before && after &&
          !strcmp(before, after),
          "later competing annotation leaves existing ownership unchanged");
    free(before);
    free(after);

    fresh_tree();
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "EVE");
    remove_fixture_kind(dir, a0, "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    char wave_manifest[700];
    snprintf(wave_manifest, sizeof(wave_manifest), "%s/%s/%s_session.json",
             SD_STREAMS_DIR, DAY, wave);
    CHECK(t.sessions_imported == 1 && file_exists(wave_manifest),
          "waveform-only cohort may be published independently");
    before = read_text(wave_manifest);
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, wave, "BRP");
    remove_fixture_kind(dir, wave, "PLD");
    remove_fixture_kind(dir, wave, "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_EVE.edf", dir, a0);
    after = read_text(wave_manifest);
    CHECK(t.sessions_imported == 0 && file_exists(source) && before && after &&
          !strcmp(before, after),
          "waveform-first arrival does not accept a timing-only annotation");
    free(before);
    free(after);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    cJSON *m = parse_json_file(manifest);
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(m, "import_grouping_version");
    CHECK(t.sessions_imported == 1 && cJSON_IsNumber(v) && v->valueint == 2,
          "verified same-stem sources publish a versioned cohort");
    cJSON_Delete(m);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "BRP");
    remove_fixture_kind(dir, a0, "PLD");
    remove_fixture_kind(dir, a0, "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "same-stem annotation-only cohort imports");
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "EVE");
    remove_fixture_kind(dir, a0, "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(manifest);
    v = cJSON_GetObjectItemCaseSensitive(m, "brp_samples");
    CHECK(t.sessions_imported == 1 && cJSON_IsNumber(v) && v->valueint == 75,
          "verified same-stem late waveform augments the new cohort");
    cJSON_Delete(m);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "BRP");
    remove_fixture_kind(dir, a0, "PLD");
    remove_fixture_kind(dir, a0, "SA2");
    remove_fixture_kind(dir, a0, "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "EVE can arrive before CSL");
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "BRP");
    remove_fixture_kind(dir, a0, "PLD");
    remove_fixture_kind(dir, a0, "SA2");
    remove_fixture_kind(dir, a0, "EVE");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    char events_path[700];
    snprintf(events_path, sizeof(events_path), "%s/%s/%s_events.snt",
             SD_STREAMS_DIR, DAY, a0);
    char *events = read_events_text(events_path);
    m = parse_json_file(manifest);
    const cJSON *hashes = cJSON_GetObjectItemCaseSensitive(m, "import_sha256");
    CHECK(t.sessions_imported == 1 && events && strstr(events, "ObstructiveApneaEnd") &&
          strstr(events, "CsrStart") &&
          cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(hashes, "eve")) &&
          cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(hashes, "csl")),
          "late CSL preserves EVE events and both fingerprints");
    free(events);
    cJSON_Delete(m);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "BRP");
    remove_fixture_kind(dir, a0, "PLD");
    remove_fixture_kind(dir, a0, "SA2");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(manifest);
    CHECK(m != NULL, "create synthetic pre-cohort manifest");
    if (m) {
        cJSON_DeleteItemFromObjectCaseSensitive(m, "import_grouping_version");
        char *text = cJSON_PrintUnformatted(m);
        FILE *f = fopen(manifest, "w");
        CHECK(text && f && fputs(text, f) >= 0, "write synthetic legacy manifest");
        if (f) fclose(f);
        free(text);
        cJSON_Delete(m);
    }
    before = read_text(manifest);
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    remove_fixture_kind(dir, a0, "EVE");
    remove_fixture_kind(dir, a0, "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, a0);
    after = read_text(manifest);
    CHECK(t.sessions_imported == 0 && file_exists(source) && before && after &&
          !strcmp(before, after),
          "late complementary source cannot mutate a pre-cohort session");
    free(before);
    free(after);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    char other_dir[300], old_manifest[700], other_manifest[700];
    snprintf(other_dir, sizeof(other_dir), "%s/20240117", DATALOG_DAY);
    build_session_dir(other_dir, "20240117_221000", "20240117_221000",
                      true, 2024, 1, 17);
    snprintf(old_manifest, sizeof(old_manifest), "%s/%s/legacy_session.json",
             SD_STREAMS_DIR, DAY);
    char day_dir[700];
    snprintf(day_dir, sizeof(day_dir), "%s/%s", SD_STREAMS_DIR, DAY);
    mkpath(day_dir);
    FILE *broken = fopen(old_manifest, "w");
    CHECK(broken && fputs("{truncated", broken) >= 0, "create unreadable manifest");
    if (broken) fclose(broken);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, a0);
    snprintf(other_manifest, sizeof(other_manifest),
             "%s/20240117/20240117_221000_session.json", SD_STREAMS_DIR);
    after = read_text(old_manifest);
    CHECK(t.sessions_failed > 0 && t.sessions_imported == 1 && file_exists(source) &&
          !file_exists(manifest) && file_exists(other_manifest) &&
          after && !strcmp(after, "{truncated"),
          "unreadable local manifest blocks only its cohort and preserves all evidence");
    free(after);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    build_session_dir(dir, "20240115_200000", "20240115_200000",
                      true, 2024, 1, 15);
    mkpath(day_dir);
    snprintf(old_manifest, sizeof(old_manifest), "%s/%s/20240115_220955_session.json",
             SD_STREAMS_DIR, DAY);
    broken = fopen(old_manifest, "w");
    CHECK(broken && fputs("{\"state\":\"completed\",\"start_epoch_ms\":1705356595000,"
                          "\"end_epoch_ms\":1705357200000,\"clock_drift_ms\":0,"
                          "\"clock_drift_valid\":true}", broken) >= 0,
          "create source-unattested historical session");
    if (broken) fclose(broken);
    before = read_text(old_manifest);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, a0);
    snprintf(other_manifest, sizeof(other_manifest),
             "%s/%s/20240115_200000_session.json", SD_STREAMS_DIR, DAY);
    after = read_text(old_manifest);
    CHECK(t.deferred_frozen > 0 && t.sessions_imported == 1 &&
          file_exists(source) && !file_exists(manifest) && file_exists(other_manifest) &&
          before && after && !strcmp(before, after),
          "possible source for frozen session is staged; independent session imports");
    free(before);
    free(after);

    fresh_tree();
    build_session_dir(dir, a0, a0, true, 2024, 1, 15);
    mkpath(day_dir);
    broken = fopen(old_manifest, "w");
    CHECK(broken && fputs("{\"state\":\"completed\",\"start_epoch_ms\":1705348800000,"
                          "\"end_epoch_ms\":1705349400000,\"clock_drift_ms\":0,"
                          "\"clock_drift_valid\":false}", broken) >= 0,
          "create historical session without usable drift evidence");
    if (broken) fclose(broken);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.deferred_frozen > 0 && t.sessions_imported == 0 &&
          file_exists(source) && !file_exists(manifest),
          "unknown historical drift cannot prove nearby-day independence");

    /* Verified machine, MaskOn 19 s after TherapyStart, and no usable STR
     * coverage — the normal state of a same-day bridge import, whose STR
     * snapshot is written only after the sessions it could prove.  The
     * legacy one-minute pairing still applies; committed sources consume. */
    fresh_tree();
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, wave);
    CHECK(t.sessions_imported == 1 && file_exists(manifest) && !file_exists(source) &&
          t.files_consumed == 5,
          "verified one-minute gap pairs without STR evidence; sources consumed");

    /* The reverse order cannot be the same session — a wave cannot precede
     * its own TherapyStart, so the pair is no longer a pairing candidate.
     * The wave publishes independently; the orphan annotation then contests
     * the committed nearby wave session and stays staged for evidence. */
    fresh_tree();
    build_session_dir(dir, a0, wave, true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, a0);
    snprintf(wave_manifest, sizeof(wave_manifest),
             "%s/%s/%s_session.json", SD_STREAMS_DIR, DAY, wave);
    char ann_source[700];
    snprintf(ann_source, sizeof(ann_source), "%s/%s_EVE.edf", dir, wave);
    CHECK(t.sessions_imported == 1 && t.deferred_association == 0 &&
          t.deferred_conflict > 0 && file_exists(manifest) &&
          !file_exists(wave_manifest) && file_exists(ann_source),
          "wave before TherapyStart is no pairing candidate — wave publishes, "
          "contesting annotation stays staged");

    /* Even a one-second backward stem is excluded: device clocks do not
     * run backward, so it is provably another session's wave.  The wave
     * publishes alone; the later annotation contests it and stays staged. */
    fresh_tree();
    build_session_dir(dir, "20240115_220959", a0, true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    char jitter_manifest[700], jitter_source[700];
    snprintf(jitter_manifest, sizeof(jitter_manifest),
             "%s/%s/20240115_220959_session.json", SD_STREAMS_DIR, DAY);
    snprintf(jitter_source, sizeof(jitter_source), "%s/%s_EVE.edf", dir, a0);
    CHECK(t.sessions_imported == 1 && t.deferred_association == 0 &&
          t.deferred_conflict > 0 && file_exists(jitter_manifest) &&
          !file_exists(manifest) && file_exists(jitter_source),
          "wave one second before TherapyStart is not a candidate either");

    /* AS10 mask-bounce interlock: an earlier session's wave stem sits inside
     * the next session's one-minute window on the wrong side.  The provably
     * impossible backward claim must not register — otherwise both clusters
     * end multi-claimed and every involved source stages forever. */
    fresh_tree();
    build_session_dir(dir, "20240115_221006", "20240115_221000", true, 2024, 1, 15);
    build_session_dir(dir, "20240115_221101", "20240115_221056", true, 2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    char stub_manifest[700], big_manifest[700];
    snprintf(stub_manifest, sizeof(stub_manifest),
             "%s/%s/20240115_221000_session.json", SD_STREAMS_DIR, DAY);
    snprintf(big_manifest, sizeof(big_manifest),
             "%s/%s/20240115_221056_session.json", SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 2 && t.deferred_association == 0 &&
          file_exists(stub_manifest) && file_exists(big_manifest),
          "backward-adjacent stub cannot wedge the next session's pairing");

    /* A one-minute gap earns the pairing only for a verified machine —
     * unverifiable identity stays staged. */
    fresh_tree();
    build_session_dir(dir, wave, a0, true, 2024, 1, 15);
    set_fixture_recording_id(dir, "X X X X");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(source, sizeof(source), "%s/%s_BRP.edf", dir, wave);
    CHECK(t.sessions_imported == 0 && file_exists(source) && !file_exists(manifest),
          "unverifiable machine keeps a one-minute gap staged");
}

static void phase_grouping_capacity(void)
{
    fresh_tree();
    char dir[300], first[700], last[700], path[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    mkpath(dir);
    first[0] = last[0] = '\0';
    for (int i = 0; i < 193; i++) {
        snprintf(path, sizeof(path), "%s/20240115_22%02d%02d_EVE.edf",
                 dir, i / 60, i % 60);
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL, "create synthetic capacity input");
        if (f) fclose(f);
        if (!i) snprintf(first, sizeof(first), "%s", path);
        if (i == 192) snprintf(last, sizeof(last), "%s", path);
    }
    int units;
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 0 && t.sessions_failed > 0 &&
          t.files_consumed == 0 && file_exists(first) && file_exists(last),
          "over-capacity group retains all offered sources");
}

static void phase_stale_part_does_not_block(void)
{
    fresh_tree();
    char dir[300], stale[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", true,
                      2024, 1, 15);
    snprintf(stale, sizeof(stale), "%s/old-transfer.part", dir);
    FILE *f = fopen(stale, "wb");
    CHECK(f != NULL, "create synthetic stale part");
    if (f) fclose(f);
    int units;
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_ctx_set_quiesce(c, 0);
    edf_import_unit_t t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1 && file_exists(stale),
          "explicit import ignores but preserves an unrelated stale part");
}

static void phase_stub_write_failure(void)
{
    fresh_tree();
    char dir[300], source[700], manifest[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", true, 2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221000", "BRP");
    remove_fixture_kind(dir, "20240115_221000", "PLD");
    remove_fixture_kind(dir, "20240115_221000", "SA2");
    snprintf(source, sizeof(source), "%s/20240115_221000_EVE.edf", dir);
    snprintf(manifest, sizeof(manifest), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    int units;
    fail_empty_flow_open = true;
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t t = drain(c, &units);
    edf_import_ctx_destroy(c);
    fail_empty_flow_open = false;
    CHECK(t.sessions_failed > 0 && file_exists(source) && !file_exists(manifest),
          "failed empty-stream write keeps sources and publishes no manifest");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1 && file_exists(manifest),
          "empty-stream write failure retries successfully");
}

static void fx_set_edf_start_time(const char *path, int h, int mi, int s)
{
    FILE *f = fopen(path, "r+b");
    CHECK(f != NULL, "open fixture EDF starttime");
    if (!f) return;
    char tm[16];
    snprintf(tm, sizeof(tm), "%02d.%02d.%02d", h, mi, s);
    CHECK(fseek(f, 176, SEEK_SET) == 0 && fwrite(tm, 1, 8, f) == 8,
          "write fixture EDF starttime");
    fclose(f);
}

static uint64_t fx_dir_signature(const char *dir)
{
    uint64_t sig = 0;
    DIR *d = opendir(dir);
    struct dirent *ent;
    while (d && (ent = readdir(d)) != NULL) {
        size_t nl = strlen(ent->d_name);
        if (nl < 4 || strcasecmp(ent->d_name + nl - 4, ".edf")) continue;
        char path[700];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        char rec[360];
        int n = snprintf(rec, sizeof(rec), "%s|%lld|%lld|%lld", ent->d_name,
                         (long long)st.st_size, (long long)st.st_mtime,
                         (long long)st.st_ctime);
        uint64_t h = 1469598103934665603ULL;
        for (int j = 0; j < n; j++) {
            h ^= (uint8_t)rec[j];
            h *= 1099511628211ULL;
        }
        sig += h;
    }
    if (d) closedir(d);
    return sig;
}

/* AS10 header +1..2s skew, BRP vs PLD/SAD +1s stem split, and v2 state upgrade. */
static void phase_as10_timestamp_skew(void)
{
    char dir[300], p0[700], p1[700], mp[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    snprintf(mp, sizeof(mp), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    int units;
    edf_import_ctx_t *c;
    edf_import_unit_t t;

    /* 1. Full AS10 session: +1..2s header skew + 1s BRP/PLD/SAD stem split,
     *    6s EVE->BRP gap, no STR.edf (bridge same-day import case). */
    fresh_tree();
    build_session_dir(dir, "20240115_221007", "20240115_221000", true,
                      2024, 1, 15);
    snprintf(p0, sizeof(p0), "%s/20240115_221007_BRP.edf", dir);
    snprintf(p1, sizeof(p1), "%s/20240115_221006_BRP.edf", dir);
    CHECK(rename(p0, p1) == 0, "split AS10 BRP stem 1s before PLD");
    snprintf(p0, sizeof(p0), "%s/20240115_221007_SA2.edf", dir);
    snprintf(p1, sizeof(p1), "%s/20240115_221007_SAD.edf", dir);
    CHECK(rename(p0, p1) == 0, "use AS10 SAD filename");
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p0, sizeof(p0), "%s/20240115_221000_EVE.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 1);
    snprintf(p0, sizeof(p0), "%s/20240115_221000_CSL.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 3);
    snprintf(p0, sizeof(p0), "%s/20240115_221006_BRP.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 7);
    snprintf(p0, sizeof(p0), "%s/20240115_221007_PLD.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 8);
    snprintf(p0, sizeof(p0), "%s/20240115_221007_SAD.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 9);

    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1 && t.sessions_skipped == 0 &&
          t.deferred_identity == 0 && t.deferred_association == 0 &&
          t.files_consumed == 5 && file_exists(mp),
          "AS10 +1..3s header skew and 1s wave split import completely");
    cJSON *m = parse_json_file(mp);
    CHECK(m != NULL, "AS10 session manifest parses");
    if (m) {
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
                  m, "source_identity_verified")),
              "AS10 identity verified within IMP_HDR_SKEW_MS");
        const cJSON *fam = cJSON_GetObjectItemCaseSensitive(
            m, "source_device_family");
        CHECK(cJSON_IsString(fam) && fam->valuestring &&
              !strcmp(fam->valuestring, "AS10"), "AS10 family recorded");
        const cJSON *srcs = cJSON_GetObjectItemCaseSensitive(m, "import_sources");
        CHECK(cJSON_IsObject(srcs) &&
              cJSON_GetObjectItemCaseSensitive(srcs, "brp") &&
              cJSON_GetObjectItemCaseSensitive(srcs, "pld") &&
              cJSON_GetObjectItemCaseSensitive(srcs, "sa2") &&
              cJSON_GetObjectItemCaseSensitive(srcs, "eve") &&
              cJSON_GetObjectItemCaseSensitive(srcs, "csl"),
              "all 5 AS10 sources recorded");
    }
    cJSON_Delete(m);
    snprintf(p0, sizeof(p0), "%s/%s/20240115_221000_flow.snt", SD_STREAMS_DIR, DAY);
    CHECK(file_exists(p0), "AS10 flow.snt written");
    snprintf(p0, sizeof(p0), "%s/%s/20240115_221000_overview.snt", SD_STREAMS_DIR, DAY);
    CHECK(file_exists(p0), "AS10 overview.snt written");
    {
        snt_header_t h; int16_t *d = NULL;
        snprintf(p0, sizeof(p0), "%s/%s/20240115_221000_pld.snt", SD_STREAMS_DIR, DAY);
        CHECK(snt_read(p0, &h, &d), "AS10 pld stream written"); free(d);
        snprintf(p0, sizeof(p0), "%s/%s/20240115_221000_sa2.snt", SD_STREAMS_DIR, DAY);
        CHECK(snt_read(p0, &h, &d), "AS10 sa2 stream written"); free(d);
    }
    snprintf(p0, sizeof(p0), "%s/%s/20240115_221000_events.snt", SD_STREAMS_DIR, DAY);
    { char *ev = read_events_text(p0); CHECK(ev != NULL, "AS10 events written"); free(ev); }

    /* 2. Header skew > IMP_HDR_SKEW_MS (+6s) is still rejected:
     *    staggered ann+wave defers in association, wave+pld cluster defers identity. */
    fresh_tree();
    build_session_dir(dir, "20240115_221006", "20240115_221000", false,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p0, sizeof(p0), "%s/20240115_221006_BRP.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 12);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 0 && t.deferred_association > 0 &&
          file_exists(p0) && !file_exists(mp),
          "header skew >5s fails staggered association identity check");

    remove_fixture_kind(dir, "20240115_221000", "EVE");
    remove_fixture_kind(dir, "20240115_221000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p1, sizeof(p1), "%s/%s/20240115_221006_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 0 && t.deferred_identity > 0 &&
          file_exists(p0) && !file_exists(p1),
          "header skew >5s still fails cluster identity verification");

    /* 3. Verified AS10 BRP-first session augmented by +1s PLD+SAD cohort. */
    fresh_tree();
    build_session_dir(dir, "20240115_230000", "20240115_230000", false,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_230000", "PLD");
    remove_fixture_kind(dir, "20240115_230000", "EVE");
    remove_fixture_kind(dir, "20240115_230000", "CSL");
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p0, sizeof(p0), "%s/20240115_230000_BRP.edf", dir);
    fx_set_edf_start_time(p0, 23, 0, 1);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/%s/20240115_230000_session.json",
             SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 1 && file_exists(p0),
          "verified AS10 BRP-only session imports");

    build_session_dir(dir, "20240115_230001", "20240115_230000", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_230001", "BRP");
    remove_fixture_kind(dir, "20240115_230000", "EVE");
    remove_fixture_kind(dir, "20240115_230000", "CSL");
    snprintf(p1, sizeof(p1), "%s/20240115_230001_SA2.edf", dir);
    char sad_path[700];
    snprintf(sad_path, sizeof(sad_path), "%s/20240115_230001_SAD.edf", dir);
    CHECK(rename(p1, sad_path) == 0, "rename late SA2 to SAD");
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p1, sizeof(p1), "%s/20240115_230001_PLD.edf", dir);
    fx_set_edf_start_time(p1, 23, 0, 2);
    fx_set_edf_start_time(sad_path, 23, 0, 2);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p1, sizeof(p1), "%s/%s/20240115_230001_session.json",
             SD_STREAMS_DIR, DAY);
    m = parse_json_file(p0);
    CHECK(t.sessions_imported == 1 && t.files_consumed == 2 &&
          !file_exists(p1) && m != NULL,
          "late +1s PLD+SAD augments verified AS10 BRP session");
    if (m) {
        const cJSON *srcs = cJSON_GetObjectItemCaseSensitive(m, "import_sources");
        const cJSON *pld_n = cJSON_GetObjectItemCaseSensitive(m, "pld_samples");
        CHECK(cJSON_IsObject(srcs) &&
              cJSON_GetObjectItemCaseSensitive(srcs, "brp") &&
              cJSON_GetObjectItemCaseSensitive(srcs, "pld") &&
              cJSON_GetObjectItemCaseSensitive(srcs, "sa2") &&
              cJSON_IsNumber(pld_n) && pld_n->valueint == 3,
              "augmented AS10 manifest records brp/pld/sa2");
    }
    cJSON_Delete(m);

    /* 4. Stale v2 .import_state marker re-evaluates after upgrade to v3. */
    fresh_tree();
    build_session_dir(dir, "20240115_221006", "20240115_221000", false,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    uint64_t sig = fx_dir_signature(dir);
    unsigned long epoch = 1;
    snprintf(p0, sizeof(p0), "%s/.import_epoch", IMPORT_DIR);
    cJSON *ej = parse_json_file(p0);
    if (ej) {
        const cJSON *ev = cJSON_GetObjectItemCaseSensitive(ej, "epoch");
        if (cJSON_IsNumber(ev) && ev->valuedouble > 0)
            epoch = (unsigned long)ev->valuedouble;
        cJSON_Delete(ej);
    }
    snprintf(p0, sizeof(p0), "%s/.import_state", dir);
    FILE *sf = fopen(p0, "w");
    CHECK(sf != NULL, "write synthetic v2 .import_state");
    if (sf) {
        fprintf(sf, "{\"v\":2,\"sig\":\"%llx\",\"epoch\":%lu,\"seen\":2,\"skipped\":3}",
                (unsigned long long)sig, epoch);
        fclose(sf);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1 && !file_exists(p0),
          "v2 .import_state re-evaluates and drains cleanly under v3");

    /* 5. Exact-stem duplicate kind (SA2 + SAD) still fails clustering. */
    fresh_tree();
    build_session_dir(dir, "20240115_221000", "20240115_221000", true,
                      2024, 1, 15);
    snprintf(p0, sizeof(p0), "%s/20240115_221000_SAD.edf", dir);
    snprintf(p1, sizeof(p1), "%s/20240115_221000_BRP.edf", dir);
    /* Write a minimal valid EDF as SAD colliding with SA2 at the same stem. */
    fx_write_edf(p0, "SRN=22161122334 MID=24 VID=1",
                 2024, 1, 15, 22, 10, 0, "", "1", 0, 0, NULL, 0, 0);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 0 && t.sessions_failed > 0 && file_exists(p1),
          "exact-stem SA2+SAD duplicate kind still rejected");

    printf("AS10 timestamp skew & clustering OK (%d checks)\n", g_checks);
}

static void fx_write_empty_ann_pair(const char *dir, const char *prefix,
                                    int y, int mo, int d, int h, int mi, int s,
                                    bool write_eve, bool write_csl)
{
    static const char s0[] = "+0\x15" "0\x14" "Recording starts\x14\x00";
    const char *const anns[] = { s0 };
    const int lens[] = { (int)sizeof(s0) - 1 };
    char p[700];
    mkpath(dir);
    if (write_eve) {
        snprintf(p, sizeof(p), "%s/%s_EVE.edf", dir, prefix);
        fx_write_real_ann(p, y, mo, d, h, mi, s, anns, lens, 1);
    }
    if (write_csl) {
        snprintf(p, sizeof(p), "%s/%s_CSL.edf", dir, prefix);
        fx_write_real_ann(p, y, mo, d, h, mi, s, anns, lens, 1);
    }
}

/* Aborted empty TherapyStart stubs, <60 s forward bounces, and v4 state. */
static void phase_aborted_stub_and_bounce(void)
{
    char dir[300], p0[700], p1[700], mp0[700], mp1[700];
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    snprintf(mp0, sizeof(mp0), "%s/%s/20240115_221000_session.json",
             SD_STREAMS_DIR, DAY);
    snprintf(mp1, sizeof(mp1), "%s/%s/20240115_221002_session.json",
             SD_STREAMS_DIR, DAY);
    int units;
    edf_import_ctx_t *c;
    edf_import_unit_t t;
    cJSON *m;

    /* 1. AS11 aborted empty stub (+2 s) + real session (20261130 pattern),
     *    first without STR.EDF, then with same-minute STR.EDF. */
    for (int with_str = 0; with_str < 2; with_str++) {
        fresh_tree();
        if (with_str) fixture_mask_2210("22199999999", "AS11");
        build_session_dir(dir, "20240115_221009", "20240115_221002", true,
                          2024, 1, 15);
        fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                                true, true);
        c = edf_import_ctx_create();
        t = drain(c, &units);
        edf_import_ctx_destroy(c);
        CHECK(t.sessions_imported == 2 && t.deferred_association == 0 &&
              t.deferred_conflict == 0 && t.files_consumed == 7 &&
              file_exists(mp0) && file_exists(mp1),
              "aborted empty stub + real session both import cleanly");
        m = parse_json_file(mp0);
        CHECK(m && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "import_ann_empty")) &&
              cJSON_GetObjectItemCaseSensitive(m, "brp_samples")->valueint == 0,
              "aborted stub manifest marked empty with zero waveform samples");
        cJSON_Delete(m);
        m = parse_json_file(mp1);
        CHECK(m && !cJSON_GetObjectItemCaseSensitive(m, "import_ann_empty") &&
              cJSON_GetObjectItemCaseSensitive(m, "brp_samples")->valueint == 75 &&
              cJSON_GetObjectItemCaseSensitive(m, "waveform_offset_ms")->valueint == 7000,
              "real session owns waveforms and expected MaskOn offset");
        cJSON_Delete(m);
        snprintf(p0, sizeof(p0), "%s/%s/20240115_221002_events.snt",
                 SD_STREAMS_DIR, DAY);
        char *ev = read_events_text(p0);
        CHECK(ev && strstr(ev, "ObstructiveApneaEnd"),
              "real session preserves respiratory events");
        free(ev);
    }

    /* 2. Double empty stubs + wave (15 s gap, 20261127 pattern). */
    fresh_tree();
    build_session_dir(dir, "20240115_221018", "20240115_221015", true,
                      2024, 1, 15);
    fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                            true, true);
    fx_write_empty_ann_pair(dir, "20240115_221015", 2024, 1, 15, 22, 10, 15,
                            true, true);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/%s/20240115_221015_session.json",
             SD_STREAMS_DIR, DAY);
    m = parse_json_file(p0);
    CHECK(t.sessions_imported == 2 && t.deferred_association == 0 && m &&
          cJSON_GetObjectItemCaseSensitive(m, "brp_samples")->valueint == 75 &&
          !cJSON_GetObjectItemCaseSensitive(m, "import_ann_empty"),
          "double empty stubs assign waveforms to the latest start");
    cJSON_Delete(m);

    /* 3. Staggered arrival: committed empty stub still blocks a bare late
     *    waveform (no new TherapyStart), but permits a bundled TherapyStart+wave. */
    fresh_tree();
    fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                            true, true);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp0);
    CHECK(t.sessions_imported == 1 && m &&
          cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "import_ann_empty")),
          "standalone empty stub commits with import_ann_empty");
    cJSON_Delete(m);

    build_session_dir(dir, "20240115_221009", "20240115_221002", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221002", "EVE");
    remove_fixture_kind(dir, "20240115_221002", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/20240115_221009_BRP.edf", dir);
    CHECK(t.sessions_imported == 0 && t.deferred_conflict > 0 && file_exists(p0),
          "bare late waveform after empty stub still defers conflict");

    build_session_dir(dir, "20240115_221009", "20240115_221002", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp1);
    CHECK(t.sessions_imported == 1 && t.deferred_conflict == 0 &&
          !file_exists(p0) && m &&
          cJSON_GetObjectItemCaseSensitive(m, "brp_samples")->valueint == 75,
          "bundled newer TherapyStart+wave supersedes prior empty stub");
    cJSON_Delete(m);

    /* 4. AS10 disjoint {EVE} + {CSL} (>2 s split) must NOT supersede. */
    fresh_tree();
    build_session_dir(dir, "20240115_221008", "20240115_221003", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221003", "EVE");
    fx_write_empty_ann_pair(dir, "20240115_221003", 2024, 1, 15, 22, 10, 3,
                            false, true);
    fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                            true, false);
    snprintf(p0, sizeof(p0), "%s/20240115_221008_SA2.edf", dir);
    snprintf(p1, sizeof(p1), "%s/20240115_221008_SAD.edf", dir);
    CHECK(rename(p0, p1) == 0, "rename AS10 SA2 to SAD for disjoint split test");
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/20240115_221008_BRP.edf", dir);
    CHECK(t.sessions_imported == 0 && t.deferred_association > 0 && file_exists(p0),
          "AS10 disjoint EVE and CSL >2s apart never supersede");

    /* 5. AS10 aborted empty stub + real session with header skew and +1 s wave split. */
    fresh_tree();
    build_session_dir(dir, "20240115_221009", "20240115_221002", true,
                      2024, 1, 15);
    snprintf(p0, sizeof(p0), "%s/20240115_221009_BRP.edf", dir);
    snprintf(p1, sizeof(p1), "%s/20240115_221008_BRP.edf", dir);
    CHECK(rename(p0, p1) == 0, "split AS10 BRP 1s before PLD/SAD");
    snprintf(p0, sizeof(p0), "%s/20240115_221009_SA2.edf", dir);
    snprintf(p1, sizeof(p1), "%s/20240115_221009_SAD.edf", dir);
    CHECK(rename(p0, p1) == 0, "use AS10 SAD name with empty stub");
    fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                            true, true);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p0, sizeof(p0), "%s/20240115_221000_EVE.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 1);
    snprintf(p0, sizeof(p0), "%s/20240115_221000_CSL.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 2);
    snprintf(p0, sizeof(p0), "%s/20240115_221002_EVE.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 3);
    snprintf(p0, sizeof(p0), "%s/20240115_221002_CSL.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 4);
    snprintf(p0, sizeof(p0), "%s/20240115_221008_BRP.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 9);
    snprintf(p0, sizeof(p0), "%s/20240115_221009_PLD.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 10);
    snprintf(p0, sizeof(p0), "%s/20240115_221009_SAD.edf", dir);
    fx_set_edf_start_time(p0, 22, 10, 11);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp1);
    CHECK(t.sessions_imported == 2 && t.deferred_association == 0 &&
          t.deferred_identity == 0 && t.files_consumed == 7 && m &&
          !strcmp(cJSON_GetObjectItemCaseSensitive(m, "source_device_family")->valuestring, "AS10") &&
          cJSON_GetObjectItemCaseSensitive(m, "brp_samples")->valueint == 75,
          "AS10 aborted empty stub + real split session import cleanly");
    cJSON_Delete(m);

    /* 6. Forward mask-bounce interlock within <60 s (W2 - A1 = 52 s). */
    fresh_tree();
    build_session_dir(dir, "20240115_221006", "20240115_221000", true,
                      2024, 1, 15);
    build_session_dir(dir, "20240115_221052", "20240115_221045", true,
                      2024, 1, 15);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/%s/20240115_221045_session.json",
             SD_STREAMS_DIR, DAY);
    m = parse_json_file(mp0);
    cJSON *m2 = parse_json_file(p0);
    CHECK(t.sessions_imported == 2 && t.deferred_association == 0 && m && m2 &&
          !strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "import_sources"), "brp")->valuestring, "20240115_221006") &&
          !strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m2, "import_sources"), "brp")->valuestring, "20240115_221052"),
          "forward mask-bounce within 60s resolves both sessions unambiguously");
    cJSON_Delete(m);
    cJSON_Delete(m2);

    /* 7. Two-pass cluster_files() prevents stealing 221002_CSL into 221000_EVE. */
    fresh_tree();
    build_session_dir(dir, "20240115_221009", "20240115_221002", true,
                      2024, 1, 15);
    fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                            true, false);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    m = parse_json_file(mp0);
    m2 = parse_json_file(mp1);
    const cJSON *s0 = m ? cJSON_GetObjectItemCaseSensitive(m, "import_sources") : NULL;
    const cJSON *s1 = m2 ? cJSON_GetObjectItemCaseSensitive(m2, "import_sources") : NULL;
    CHECK(t.sessions_imported == 2 && t.deferred_association == 0 && s0 && s1 &&
          cJSON_GetObjectItemCaseSensitive(s0, "eve") &&
          !cJSON_GetObjectItemCaseSensitive(s0, "csl") &&
          !strcmp(cJSON_GetObjectItemCaseSensitive(s1, "eve")->valuestring, "20240115_221002") &&
          !strcmp(cJSON_GetObjectItemCaseSensitive(s1, "csl")->valuestring, "20240115_221002") &&
          !strcmp(cJSON_GetObjectItemCaseSensitive(s1, "brp")->valuestring, "20240115_221009"),
          "two-pass cluster_files prevents fuzzy CSL theft across +2s sessions");
    cJSON_Delete(m);
    cJSON_Delete(m2);

    /* 8. Stale v3 .import_state marker re-evaluates after upgrade to v4. */
    fresh_tree();
    build_session_dir(dir, "20240115_221009", "20240115_221002", true,
                      2024, 1, 15);
    fx_write_empty_ann_pair(dir, "20240115_221000", 2024, 1, 15, 22, 10, 0,
                            true, true);
    uint64_t sig = fx_dir_signature(dir);
    unsigned long epoch = 1;
    snprintf(p0, sizeof(p0), "%s/.import_epoch", IMPORT_DIR);
    cJSON *ej = parse_json_file(p0);
    if (ej) {
        const cJSON *ev = cJSON_GetObjectItemCaseSensitive(ej, "epoch");
        if (cJSON_IsNumber(ev) && ev->valuedouble > 0)
            epoch = (unsigned long)ev->valuedouble;
        cJSON_Delete(ej);
    }
    snprintf(p0, sizeof(p0), "%s/.import_state", dir);
    FILE *sf = fopen(p0, "w");
    CHECK(sf != NULL, "write synthetic v3 .import_state");
    if (sf) {
        fprintf(sf, "{\"v\":3,\"sig\":\"%llx\",\"epoch\":%lu,\"seen\":2,\"skipped\":3}",
                (unsigned long long)sig, epoch);
        fclose(sf);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 2 && !file_exists(p0),
          "v3 .import_state re-evaluates and drains cleanly under v4");

    printf("Aborted stub & bounce association OK (%d checks)\n", g_checks);
}

static void phase_as10_and_cross_noon_fixes(void)
{
    char dir[256], dir2[256], p0[700], p1[700];
    int units;

    /* 1. AS10 + SomnoBridge "UTC0" under CST6CDT with +6h 36.445s raw drift:
     *    imp_parse_tz_offset("UTC0") compensates -6h, leaving real UTC epoch and
     *    device_tz_delta_ms == 0 so Dashboard displays +36.4s instead of +6h 36s. */
    fresh_tree();
    setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1);
    tzset();
    snprintf(dir, sizeof(dir), "%s/20261206", DATALOG_DAY);
    build_session_dir(dir, "20261206_213657", "20261206_213650", true,
                      2026, 12, 6);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p0, sizeof(p0), "%s/_bridge_drift.json", dir);
    FILE *df = fopen(p0, "w");
    CHECK(df != NULL, "write AS10 UTC0 bridge drift sidecar");
    if (df) {
        fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
              "\"clock_drift_ms\":\"21636445\",\"accuracy_half_ms\":198,"
              "\"timezone_rule\":\"UTC0\",\"timezone_confirmed\":true}}", df);
        fclose(df);
    }
    edf_import_ctx_t *c = edf_import_ctx_create();
    edf_import_unit_t t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p1, sizeof(p1), "%s/20261206/20261206_213726_session.json",
             SD_STREAMS_DIR);
    cJSON *m = parse_json_file(p1);
    CHECK(t.sessions_imported == 1 && m != NULL,
          "AS10 UTC0 session lands at real CST time (no +6h shift)");
    if (m) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(m, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 36445,
              "AS10 UTC0 cancels -6h host offset leaving +36445ms RTC drift");
        v = cJSON_GetObjectItemCaseSensitive(m, "device_tz_delta_ms");
        CHECK(v && (int64_t)v->valuedouble == 0,
              "AS10 UTC0 sets device_tz_delta_ms=0 for Dashboard readout");
        v = cJSON_GetObjectItemCaseSensitive(m, "device_tz_rule");
        CHECK(v && cJSON_IsString(v) && !strcmp(v->valuestring, "UTC0"),
              "AS10 UTC0 device rule recorded");
        cJSON_Delete(m);
    }

    /* 1b. Companion SomnoBridge local-mtime sidecar (timezone_rule="UTC+6",
     *     mtime_local=true, clock_drift_ms=36445) under CST6CDT also yields
     *     +36445 ms shift and device_tz_delta_ms == 0. */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/20261206", DATALOG_DAY);
    build_session_dir(dir, "20261206_213657", "20261206_213650", true,
                      2026, 12, 6);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    snprintf(p0, sizeof(p0), "%s/_bridge_drift.json", dir);
    df = fopen(p0, "w");
    CHECK(df != NULL, "write AS10 UTC+6 local-mtime bridge drift sidecar");
    if (df) {
        fputs("{\"estimate\":{\"estimate_state\":\"provisional\","
              "\"clock_drift_ms\":36445,\"accuracy_half_ms\":198,"
              "\"timezone_rule\":\"UTC+6\",\"timezone_confirmed\":true,"
              "\"mtime_local\":true}}", df);
        fclose(df);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p1, sizeof(p1), "%s/20261206/20261206_213726_session.json",
             SD_STREAMS_DIR);
    m = parse_json_file(p1);
    CHECK(t.sessions_imported == 1 && m != NULL,
          "AS10 UTC+6 local-mtime session imports at real CST time");
    if (m) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(m, "clock_drift_ms");
        CHECK(v && (int64_t)v->valuedouble == 36445,
              "AS10 UTC+6 local-mtime preserves +36445ms true RTC drift");
        v = cJSON_GetObjectItemCaseSensitive(m, "device_tz_delta_ms");
        CHECK(v && (int64_t)v->valuedouble == 0,
              "AS10 UTC+6 local-mtime sets device_tz_delta_ms=0");
        v = cJSON_GetObjectItemCaseSensitive(m, "device_tz_rule");
        CHECK(v && cJSON_IsString(v) && !strcmp(v->valuestring, "UTC+6"),
              "AS10 UTC+6 device rule recorded");
        cJSON_Delete(m);
    }
    setenv("TZ", "UTC", 1);
    tzset();

    /* 2. Pass C: 1 EVE+CSL + 2 full BRP+PLD+SAD wave clusters in one MaskOn..MaskOff
     *    interval (exact 8-file / 3-cluster AS10 deadlock pattern) imports both. */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221012", "20240115_221000", true,
                      2024, 1, 15);
    build_session_dir(dir, "20240115_221830", "20240115_221830", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221830", "EVE");
    remove_fixture_kind(dir, "20240115_221830", "CSL");
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    {
        static int16_t date[] = {19737}, mode[] = {3};
        int16_t on[] = {610, -1}, off[] = {700, -1};
        const fx_sig_t sig[] = {
            { "Date", "d", 0, 32767, 0, 32767, 1, date, NULL, 0 },
            { "Mode", "", 0, 32, 0, 32, 1, mode, NULL, 0 },
            { "MaskOn", "min", 0, 1440, 0, 1440, 2, on, NULL, 0 },
            { "MaskOff", "min", 0, 1440, 0, 1440, 2, off, NULL, 0 },
        };
        snprintf(p0, sizeof(p0), "%s/STR.edf", IMPORT_DIR);
        fx_write_edf(p0, "SRN=22161122334 MID=24 VID=1",
                     2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, sig, 4, 0);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/%s/20240115_221000_session.json", SD_STREAMS_DIR, DAY);
    snprintf(p1, sizeof(p1), "%s/%s/20240115_221830_session.json", SD_STREAMS_DIR, DAY);
    CHECK(t.sessions_imported == 2 && t.deferred_association == 0 &&
          t.files_consumed == 8 && file_exists(p0) && file_exists(p1),
          "1 EVE+CSL + 2 wave clusters in one STR interval both import cleanly");

    /* Verify non-overlapping wave split ({BRP} then {PLD+SAD} >2 s) still defers. */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221012", "20240115_221000", true,
                      2024, 1, 15);
    build_session_dir(dir, "20240115_221020", "20240115_221020", true,
                      2024, 1, 15);
    remove_fixture_kind(dir, "20240115_221012", "PLD");
    remove_fixture_kind(dir, "20240115_221012", "SA2");
    remove_fixture_kind(dir, "20240115_221020", "BRP");
    remove_fixture_kind(dir, "20240115_221020", "EVE");
    remove_fixture_kind(dir, "20240115_221020", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/20240115_221012_BRP.edf", dir);
    CHECK(t.sessions_imported == 0 && t.deferred_association > 0 && file_exists(p0),
          "disjoint >2s wave split ({BRP} vs {PLD+SA2}) still defers safely");

    /* 3. Cross-noon false match: prior day's wave-only session (2024-01-14 23:30)
     *    must NOT block today's afternoon annotation-only cluster (2024-01-15 13:00). */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/20240114", DATALOG_DAY);
    build_session_dir(dir, "20240114_233000", "20240114_233000", false,
                      2024, 1, 14);
    remove_fixture_kind(dir, "20240114_233000", "EVE");
    remove_fixture_kind(dir, "20240114_233000", "CSL");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    CHECK(t.sessions_imported == 1, "prior day wave-only commits cleanly");

    snprintf(dir2, sizeof(dir2), "%s/20240115", DATALOG_DAY);
    build_session_dir(dir2, "20240115_130000", "20240115_130000", false,
                      2024, 1, 15);
    remove_fixture_kind(dir2, "20240115_130000", "BRP");
    remove_fixture_kind(dir2, "20240115_130000", "PLD");
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/20240115/20240115_130000_session.json",
             SD_STREAMS_DIR);
    CHECK(t.sessions_imported == 1 && file_exists(p0),
          "earlier wave-only session never blocks later day annotation-only cluster");

    /* 4. DST noon-day poisoning: active -06:00 winter as11_time offset must NOT
     *    shift Oct 16 12:00:04 CDT under CST6CDT into day 20261015. */
    fresh_tree();
    setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1);
    tzset();
    as11_time_set_offset(-21600, "test");
    snprintf(dir, sizeof(dir), "%s/20261016", DATALOG_DAY);
    build_session_dir(dir, "20261016_120004", "20261016_120004", false,
                      2026, 10, 16);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/20261016/20261016_120004_session.json",
             SD_STREAMS_DIR);
    snprintf(p1, sizeof(p1), "%s/20261015/20261016_120004_session.json",
             SD_STREAMS_DIR);
    CHECK(t.sessions_imported == 1 && file_exists(p0) && !file_exists(p1),
          "Oct 16 12:00:04 CDT lands in 20261016 despite -06:00 as11_time offset");
    as11_time_set_offset(0, "reset");
    setenv("TZ", "UTC", 1);
    tzset();

    /* 5. AirBreak-plus STR.edf: S.LeakAlert, S.ExternalHum, and S.Temp with "°C"
     *    unit parse cleanly into native settings, and v4 .import_state re-evaluates. */
    fresh_tree();
    snprintf(dir, sizeof(dir), "%s/%s", DATALOG_DAY, DAY);
    build_session_dir(dir, "20240115_221000", "20240115_221000", false,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    uint64_t sig4 = fx_dir_signature(dir);
    static int16_t k_date[] = {19737}, k_mode[] = {1}, k_temp[] = {240},
                   k_alr[] = {1}, k_hme[] = {0};
    const fx_sig_t ab_str[] = {
        { "Date", "d", 0, 40000, 0, 40000, 1, k_date, NULL, 0 },
        { "Mode", "", 0, 32, 0, 32, 1, k_mode, NULL, 0 },
        { "S.LeakAlert", "", 0, 16, 0, 16, 1, k_alr, NULL, 0 },
        { "S.ExternalHum", "", 0, 16, 0, 16, 1, k_hme, NULL, 0 },
        { "S.Temp", "\xC2\xB0" "C", 15.6, 30.0, 156, 300, 1, k_temp, NULL, 0 },
    };
    snprintf(p0, sizeof(p0), "%s/STR.edf", IMPORT_DIR);
    fx_write_edf(p0, "SRN=22161122334 MID=24 VID=1",
                 2024, 1, 15, 0, 0, 0, "", "86400", 1, 1, ab_str, 5, 0);
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    unsigned long ep = 1;
    snprintf(p1, sizeof(p1), "%s/.import_epoch", IMPORT_DIR);
    cJSON *ej = parse_json_file(p1);
    if (ej) {
        const cJSON *ev = cJSON_GetObjectItemCaseSensitive(ej, "epoch");
        if (cJSON_IsNumber(ev) && ev->valuedouble > 0) ep = (unsigned long)ev->valuedouble;
        cJSON_Delete(ej);
    }
    /* Re-verify v4 .import_state gets re-evaluated under v5. */
    build_session_dir(dir, "20240115_231000", "20240115_231000", false,
                      2024, 1, 15);
    set_fixture_recording_id(dir, "SRN=22161122334 MID=24 VID=1");
    sig4 = fx_dir_signature(dir);
    snprintf(p1, sizeof(p1), "%s/.import_state", dir);
    FILE *sf = fopen(p1, "w");
    CHECK(sf != NULL, "write synthetic v4 .import_state");
    if (sf) {
        fprintf(sf, "{\"v\":4,\"sig\":\"%llx\",\"epoch\":%lu,\"seen\":2,\"skipped\":3}",
                (unsigned long long)sig4, ep);
        fclose(sf);
    }
    c = edf_import_ctx_create();
    t = drain(c, &units);
    edf_import_ctx_destroy(c);
    snprintf(p0, sizeof(p0), "%s/20240115.native.settings.json", SD_SUMMARIES_DIR);
    m = parse_json_file(p0);
    const cJSON *ab_fields = m ? cJSON_GetObjectItemCaseSensitive(m, "_as10_edf_settings") : NULL;
    const cJSON *ab_temp = ab_fields ? cJSON_GetObjectItemCaseSensitive(ab_fields, "S.Temp") : NULL;
    CHECK(t.sessions_imported == 1 && !file_exists(p1) &&
          cJSON_IsNumber(ab_temp) && fabs(ab_temp->valuedouble - 24.0) < 0.01,
          "AirBreak-plus STR S.Temp (°C) decoded and v4 .import_state re-evaluated under v5");
    cJSON_Delete(m);

    printf("AS10 & cross-noon fixes OK (%d checks)\n", g_checks);
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    snprintf(DATALOG_DAY, sizeof(DATALOG_DAY), "%s/DATALOG", IMPORT_DIR);
    mkpath(DATALOG_DAY);
    if (getenv("EDF_IMPORT_PHASE_A")) {
        phase_a();
        rmtree(SD_MOUNT_POINT);
        printf("edf_import_test: %d checks, %d failures\n", g_checks, g_fail);
        return g_fail ? 1 : 0;
    }
    if (getenv("EDF_IMPORT_GROUPING_ONLY")) {
        phase_h();
        phase_grouping_arrival_safety();
        phase_grouping_capacity();
        phase_stale_part_does_not_block();
        phase_as10_timestamp_skew();
        phase_aborted_stub_and_bounce();
        phase_as10_and_cross_noon_fixes();
        rmtree(SD_MOUNT_POINT);
        printf("edf_import_test: %d checks, %d failures\n", g_checks, g_fail);
        return g_fail ? 1 : 0;
    }
    phase_a();
    phase_b();
    phase_c();
    phase_d();
    phase_e();
    phase_f();
    phase_g();
    phase_h();
    phase_i();
    phase_j();
    phase_k();
    phase_l();
    phase_m();
    phase_n();
    phase_o();
    phase_p();
    phase_q();
    phase_r();
    phase_s();
    phase_native_corruption();
    phase_store_budget();
    phase_incremental_sources();
    phase_str_regrowth();
    phase_grouping_arrival_safety();
    phase_grouping_capacity();
    phase_stale_part_does_not_block();
    phase_stub_write_failure();
    phase_as10_timestamp_skew();
    phase_aborted_stub_and_bounce();
    phase_as10_and_cross_noon_fixes();

    rmtree(SD_MOUNT_POINT);
    printf("edf_import_test: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
