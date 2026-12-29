/*
 * SomnoTrace - SNT to EDF waveform conversion (BRP, PLD, SA2)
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

#include "edf_waveform.h"
#include "session_gap.h"

static const char *TAG = "edf_wav";

/* ── SNT Reading Helpers ────────────────────────────────────────────── */

uint32_t snt_available_samples(FILE *f, int channels_in_file)
{
    if (!f || channels_in_file <= 0) return UINT32_MAX;

    long cur = ftell(f);
    if (cur < 0) return UINT32_MAX;
    if (fseek(f, 0, SEEK_END) != 0) return UINT32_MAX;
    long end = ftell(f);
    if (fseek(f, cur, SEEK_SET) != 0 || end < 0) return UINT32_MAX;

    if (end <= (long)sizeof(snt_header_t)) return 0;
    long data_bytes = end - (long)sizeof(snt_header_t);
    long frame = (long)channels_in_file * (long)sizeof(int16_t);
    return (uint32_t)(data_bytes / frame);
}

/* ── Event Analysis & Gating ────────────────────────────────────────── */

static void wav_resolve_events_path(const char *path, char *out, size_t cap)
{
    snprintf(out, cap, "%s", path ? path : "");
    size_t pl = strlen(out);
    if (pl > 11 && strcmp(out + pl - 11, "_events.snt") == 0) {
        struct stat st;
        if (stat(out, &st) != 0) {
            snprintf(out + pl - 11, cap - (pl - 11), "_overview.snt");
        }
    }
}

typedef void (*wav_ev_cb_t)(const cJSON *msg, void *ctx);

static void wav_foreach_event_json(const char *events_snt_path, wav_ev_cb_t cb, void *ctx)
{
    if (!events_snt_path || !cb) return;
    char path[360];
    wav_resolve_events_path(events_snt_path, path, sizeof(path));

    if (snt4_file_is_gzip(path)) {
        snt4_reader_t *r = snt4_reader_open(path);
        if (!r) return;
        char *line = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t lcap = 1024;
        if (!line) { snt4_reader_close(r); return; }
        snt4_record_t rec;
        while (snt4_reader_next(r, &rec) > 0) {
            if (rec.type != SNT4_REC_EVENT_BLOCK || !rec.payload || rec.payload_len == 0)
                continue;
            const char *p = (const char *)rec.payload;
            const char *end = p + rec.payload_len;
            while (p < end) {
                const char *nl = memchr(p, '\n', (size_t)(end - p));
                size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
                if (llen > 0) {
                    if (llen + 1u > lcap) {
                        char *nb = heap_caps_realloc(line, llen + 1u,
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (!nb) break;
                        line = nb;
                        lcap = llen + 1u;
                    }
                    memcpy(line, p, llen);
                    line[llen] = '\0';
                    cJSON *msg = cJSON_Parse(line);
                    if (msg) {
                        cb(msg, ctx);
                        cJSON_Delete(msg);
                    }
                }
                p = nl ? (nl + 1) : end;
            }
        }
        free(line);
        snt4_reader_close(r);
        return;
    }

    FILE *f = fopen(path, "r");
    if (!f) return;
    char *line = heap_caps_malloc(640, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line) { fclose(f); return; }
    while (fgets(line, 640, f)) {
        cJSON *msg = cJSON_Parse(line);
        if (msg) {
            cb(msg, ctx);
            cJSON_Delete(msg);
        }
    }
    free(line);
    fclose(f);
}

typedef struct {
    const char *want_label;
    bool        stop_on_first;
    int64_t     result_ms;
} wav_mask_ctx_t;

static void wav_mask_item(const cJSON *ev, wav_mask_ctx_t *mc)
{
    if (mc->stop_on_first && mc->result_ms >= 0) return;
    cJSON *label = cJSON_GetObjectItem(ev, "event");
    if (!label || !cJSON_IsString(label)) return;
    if (strcmp(label->valuestring, mc->want_label) == 0) {
        cJSON *rt = cJSON_GetObjectItem(ev, "reportTime");
        if (rt && cJSON_IsString(rt)) {
            mc->result_ms = as11_time_parse_iso8601_ms(rt->valuestring);
        }
    }
}

static void wav_mask_cb(const cJSON *msg, void *arg)
{
    wav_mask_ctx_t *mc = (wav_mask_ctx_t *)arg;
    if (mc->stop_on_first && mc->result_ms >= 0) return;

    cJSON *data = cJSON_GetObjectItem(msg, "data");
    if (data && cJSON_IsObject(data)) {
        cJSON *rt = cJSON_GetObjectItem(data, "reportTime");
        cJSON *ev_type = cJSON_GetObjectItem(msg, "type");
        cJSON *d_ev = cJSON_GetObjectItem(data, "event");
        const char *lbl = cJSON_IsString(d_ev) ? d_ev->valuestring
                        : (cJSON_IsString(ev_type) ? ev_type->valuestring : NULL);
        if (lbl && strcmp(lbl, mc->want_label) == 0 && cJSON_IsString(rt)) {
            mc->result_ms = as11_time_parse_iso8601_ms(rt->valuestring);
        }
        return;
    }

    cJSON *params = cJSON_GetObjectItem(msg, "params");
    cJSON *events = params ? cJSON_GetObjectItem(params, "events") : NULL;
    if (events && cJSON_IsArray(events)) {
        int n = cJSON_GetArraySize(events);
        for (int i = 0; i < n; i++) {
            wav_mask_item(cJSON_GetArrayItem(events, i), mc);
        }
    }
}

int64_t edf_find_mask_on_time(const char *events_snt_path)
{
    wav_mask_ctx_t mc = { .want_label = "MaskOn", .stop_on_first = true, .result_ms = -1 };
    wav_foreach_event_json(events_snt_path, wav_mask_cb, &mc);
    return mc.result_ms;
}

int64_t edf_find_mask_off_time(const char *events_snt_path)
{
    wav_mask_ctx_t mc = { .want_label = "MaskOff", .stop_on_first = false, .result_ms = -1 };
    wav_foreach_event_json(events_snt_path, wav_mask_cb, &mc);
    return mc.result_ms;
}

typedef struct {
    int64_t           drift_ms;
    edf_zle_window_t *out;
    int               max_windows;
    int               count;
    bool              open;
} wav_zle_ctx_t;

static void wav_zle_ev(const cJSON *ev, wav_zle_ctx_t *zc)
{
    cJSON *val = cJSON_GetObjectItem(ev, "value");
    if (!val || !cJSON_IsNumber(val)) return;
    int v = (int)val->valuedouble;
    if (v != 0 && v != 1) return;

    int64_t cand = -1;
    cJSON *rt = cJSON_GetObjectItem(ev, "reportTime");
    if (rt && cJSON_IsString(rt)) {
        int64_t as11_ms = as11_time_parse_iso8601_ms(rt->valuestring);
        if (as11_ms > 0) cand = as11_ms + zc->drift_ms;
    }
    if (cand < 0) {
        cJSON *ntp = cJSON_GetObjectItem(ev, "ntpTimeMs");
        if (ntp && cJSON_IsNumber(ntp)) cand = (int64_t)ntp->valuedouble;
    }
    if (cand <= 0) return;

    if (v == 1) {
        if (!zc->open && zc->count < zc->max_windows) {
            zc->out[zc->count].start_ms = cand;
            zc->out[zc->count].end_ms = 0;
            zc->out[zc->count].last_on_ms = cand;
            zc->open = true;
        }
    } else if (zc->open && cand > zc->out[zc->count].start_ms) {
        zc->out[zc->count].end_ms = cand;
        zc->count++;
        zc->open = false;
    }
}

static void wav_zle_cb(const cJSON *msg, void *arg)
{
    wav_zle_ctx_t *zc = (wav_zle_ctx_t *)arg;
    cJSON *data = cJSON_GetObjectItem(msg, "data");
    if (data && cJSON_IsObject(data)) {
        cJSON *did = cJSON_GetObjectItem(data, "dataId");
        if (did && cJSON_IsString(did) && strcmp(did->valuestring, "_ZLE") == 0) {
            wav_zle_ev(data, zc);
        }
        return;
    }
    cJSON *params = cJSON_GetObjectItem(msg, "params");
    if (!params) return;
    cJSON *data_id = cJSON_GetObjectItem(params, "dataId");
    if (!data_id || !cJSON_IsString(data_id) || strcmp(data_id->valuestring, "_ZLE") != 0)
        return;
    cJSON *events = cJSON_GetObjectItem(params, "events");
    if (events && cJSON_IsArray(events)) {
        int n = cJSON_GetArraySize(events);
        for (int i = 0; i < n; i++) wav_zle_ev(cJSON_GetArrayItem(events, i), zc);
    }
}

int edf_find_zle_windows(const char *events_snt_path, int64_t clock_drift_ms,
                         edf_zle_window_t *out, int max_windows)
{
    if (!events_snt_path || !out || max_windows <= 0) return 0;
    wav_zle_ctx_t zc = {
        .drift_ms = clock_drift_ms, .out = out, .max_windows = max_windows,
        .count = 0, .open = false,
    };
    wav_foreach_event_json(events_snt_path, wav_zle_cb, &zc);
    if (zc.open && zc.count < zc.max_windows) {
        zc.out[zc.count].end_ms = 0;
        zc.count++;
    }
    return zc.count;
}

static bool is_noon_restart(int64_t off_ntp_ms, int64_t on_ntp_ms,
                            int64_t clock_drift_ms, int32_t tz_offset_s)
{
    const int64_t day_ms = 86400000;
    int64_t local_ms = off_ntp_ms - clock_drift_ms + (int64_t)tz_offset_s * 1000;
    int64_t since_noon_ms = (local_ms + day_ms / 2) % day_ms;
    int64_t gap_ms = on_ntp_ms - off_ntp_ms;
    return since_noon_ms < EDF_NOON_OFF_WITHIN_MS &&
           gap_ms > 0 && gap_ms <= EDF_NOON_RESTART_MAX_MS;
}

int edf_join_noon_restarts(edf_zle_window_t *w, int n, int64_t clock_drift_ms,
                           int32_t tz_offset_s)
{
    int kept = 0;
    for (int i = 0; i < n; i++) {
        if (kept > 0 && is_noon_restart(w[kept - 1].end_ms, w[i].start_ms,
                                        clock_drift_ms, tz_offset_s)) {
            w[kept - 1].end_ms = w[i].end_ms;
            w[kept - 1].last_on_ms = w[i].last_on_ms;
        } else {
            w[kept++] = w[i];
        }
    }
    return kept;
}

/* ════════════════════════════════════════════════════════════════════
 *  SNT to EDF Conversion
 * ════════════════════════════════════════════════════════════════════ */

static esp_err_t wav_encode_and_write_record(FILE *edf, const int16_t *raw,
                                             int avail_samples, int snt_channels,
                                             int16_t snt_missing,
                                             const edf_signal_def_t *sig, int n_signals,
                                             int samples_per_record,
                                             const int *channel_map,
                                             int16_t *record_buf)
{
    size_t record_bytes = (size_t)samples_per_record * (size_t)n_signals * sizeof(int16_t);
    for (int ch = 0; ch < n_signals; ch++) {
        int snt_ch = channel_map ? channel_map[ch] : ch;
        double pmin = sig[ch].phys_min;
        double pspan = sig[ch].phys_max - sig[ch].phys_min;
        double dmin = sig[ch].dig_min;
        double dspan = sig[ch].dig_max - sig[ch].dig_min;
        double k = (pspan != 0.0) ? (dspan / pspan) : 0.0;
        bool passthrough = sig[ch].invalid_passthrough;
        for (int s = 0; s < samples_per_record; s++) {
            if (s < avail_samples) {
                int16_t stored = raw[s * snt_channels + snt_ch];
                if (passthrough && stored == snt_missing) {
                    record_buf[ch * samples_per_record + s] = -1;
                    continue;
                }
                double phys = stored / 100.0;
                double dig = dmin + (phys - pmin) * k;
                int idig = (int)(dig < 0 ? dig - 0.5 : dig + 0.5);
                if (!passthrough || sig[ch].clamp_valid) {
                    idig = clamp_i16(idig, sig[ch].dig_min, sig[ch].dig_max);
                } else {
                    idig = clamp_i16(idig, INT16_MIN, INT16_MAX);
                }
                record_buf[ch * samples_per_record + s] = (int16_t)idig;
            } else {
                record_buf[ch * samples_per_record + s] = passthrough ? -1 : 0;
            }
        }
    }
    if (!edf_write_all(edf, record_buf, record_bytes)) return ESP_FAIL;
    uint16_t crc = edf_crc16_ccitt((uint8_t *)record_buf, record_bytes);
    int16_t crc_val = (int16_t)crc;
    if (!edf_write_all(edf, &crc_val, sizeof(crc_val))) return ESP_FAIL;
    return ESP_OK;
}

static const char *const WAV_PLD_NAMES[12] = {
    "mask_press", "therapy_press", "epr_press", "leak",
    "resp_rate", "tid_vol", "min_vent", "tgt_vent",
    "ie_ratio", "snore", "flow_lim", "insp_time",
};

typedef struct {
    snt4_reader_t     *r;
    const char        *stream_type;
    const char *const *ch_names;
    int                n_ch;
    int16_t           *planar;
    int16_t            previous[12];  /* per channel, scoped to this source */
    uint32_t           brp_gap_samples;
    uint32_t           cap;
    uint32_t           len;
    uint32_t           pos;
    bool               eof;
    bool               err;
} wav_v4_cur_t;

static void wav_v4_cur_close(wav_v4_cur_t *c)
{
    if (c->r) { snt4_reader_close(c->r); c->r = NULL; }
    free(c->planar);
    c->planar = NULL;
}

static bool wav_v4_cur_open(wav_v4_cur_t *c, const char *path,
                            const char *stream_type, const char *const *ch_names,
                            int n_ch, uint32_t *out_total_samples, uint16_t *out_hz_x10)
{
    memset(c, 0, sizeof(*c));
    c->stream_type = stream_type;
    c->ch_names = ch_names;
    if (n_ch <= 0 || n_ch > 12) return false;
    c->n_ch = n_ch;
    for (int i = 0; i < n_ch; i++) c->previous[i] = SNT_MISSING;

    if (out_total_samples) {
        snt4_reader_t *scan = snt4_reader_open(path);
        if (!scan) return false;
        uint32_t tot = 0;
        uint16_t hz = 0;
        snt4_record_t rec;
        while (snt4_reader_next(scan, &rec) > 0) {
            if (rec.type == SNT4_REC_SCHEMA && rec.stream &&
                strcmp(rec.stream->stream_type, stream_type) == 0 &&
                rec.stream->period_num_us > 0 && rec.stream->period_den > 0) {
                hz = (uint16_t)((10000000LL * rec.stream->period_den) / rec.stream->period_num_us);
            } else if (rec.type == SNT4_REC_DATA_BLOCK && rec.stream &&
                       strcmp(rec.stream->stream_type, stream_type) == 0) {
                tot += rec.block.n_samples;
            }
        }
        bool bad = snt4_reader_had_error(scan);
        snt4_reader_close(scan);
        if (bad) return false;
        *out_total_samples = tot;
        if (out_hz_x10 && hz > 0) *out_hz_x10 = hz;
    }

    c->r = snt4_reader_open(path);
    if (!c->r) return false;
    c->cap = 512;
    c->planar = heap_caps_malloc((size_t)n_ch * c->cap * sizeof(int16_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!c->planar) { wav_v4_cur_close(c); return false; }
    return true;
}

/* Expand only producer-marked transport gaps, in the temporary EDF
 * planes. Ordinary unavailable channels keep their original encoding.
 * Decode skipped rows too: a mask window may start inside a lost packet. */
static bool wav_v4_next_plane(wav_v4_cur_t *c)
{
    snt4_record_t rec;
    while (true) {
        snt4_iter_status_t st = snt4_reader_next(c->r, &rec);
        if (st == SNT4_ITER_EOF) {
            c->eof = !snt4_reader_had_error(c->r);
            return false;
        }
        if (st < 0) return false;
        if (st == SNT4_ITER_DATA_BLOCK && rec.stream &&
            strcmp(rec.stream->stream_type, c->stream_type) == 0 &&
            rec.block.n_samples > 0) break;
    }
    uint32_t n = rec.block.n_samples;
    if (n > c->cap) {
        int16_t *nb = heap_caps_realloc(c->planar, (size_t)c->n_ch * n * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!nb) return false;
        c->planar = nb;
        c->cap = n;
    }
    void *ptrs[12];
    for (int i = 0; i < c->n_ch; i++) ptrs[i] = c->planar + (size_t)i * c->cap;
    if (snt4_reader_decode_channels(&rec, c->ch_names, ptrs, c->n_ch) != 0) return false;

    bool gap = (rec.block.block_flags & SNT4_BLOCK_TRANSPORT_GAP) != 0;
    bool brp = !strcmp(c->stream_type, "cpap.flow") || !strcmp(c->stream_type, "cpap.press");
    bool sa2 = !strcmp(c->stream_type, "cpap.sa2");
    if (rec.block.block_flags & SNT4_BLOCK_DISCONTINUITY) {
        for (int i = 0; i < c->n_ch; i++) c->previous[i] = SNT_MISSING;
        c->brp_gap_samples = 0;
    }
    if (gap && brp) {
        /* Never turn a leading, corrupt or long gap into a saturated breath. */
        if (c->previous[0] == SNT_MISSING ||
            n >= SW_SPLIT_GAP_MS / 40u - c->brp_gap_samples) return false;
        c->brp_gap_samples += n;
    } else {
        c->brp_gap_samples = 0;
    }
    for (int ch = 0; ch < c->n_ch; ch++) {
        int16_t *values = ptrs[ch];
        if (sa2) {
            /* A later SpO2 reading can share a lost tick's 1 s bin.
             * Retain real readings and hold each available channel independently. */
            for (uint32_t i = 0; i < n; i++) {
                if (values[i] != SNT_MISSING) c->previous[ch] = values[i];
                else if (gap) values[i] = c->previous[ch];
            }
        } else if (gap) {
            for (uint32_t i = 0; i < n; i++) {
                if (values[i] != SNT_MISSING) return false;
                values[i] = c->previous[ch];
            }
        } else {
            c->previous[ch] = values[n - 1];
        }
    }
    c->pos = 0;
    c->len = n;
    return true;
}

static int wav_v4_cur_read(wav_v4_cur_t *c, int16_t *out, int stride, int off, int want)
{
    int got = 0;
    while (got < want && !c->eof && !c->err) {
        if (c->pos >= c->len && !wav_v4_next_plane(c)) {
            c->err = !c->eof;
            break;
        }
        if (!out) {
            uint32_t skip = c->len - c->pos;
            if (skip > (uint32_t)(want - got)) skip = (uint32_t)(want - got);
            c->pos += skip;
            got += (int)skip;
            continue;
        }
        while (got < want && c->pos < c->len) {
            for (int ch = 0; ch < c->n_ch; ch++)
                out[(size_t)got * stride + off + ch] = c->planar[(size_t)ch * c->cap + c->pos];
            c->pos++;
            got++;
        }
    }
    return got;
}

static bool wav_resolve_v4_stream(const char *snt_path, const char *snt_path2,
                                  const edf_signal_def_t *signals, int n_signals,
                                  char *open1, size_t open1_cap,
                                  const char **out_stype, const char *const **out_ch,
                                  int *out_nch, uint16_t *out_hz_x10)
{
    static const char *const k_flow_ch[1] = { "flow" };
    static const char *const k_press_ch[1] = { "press" };
    static const char *const k_sa2_ch[2] = { "pulse", "spo2" };

    snprintf(open1, open1_cap, "%s", snt_path);
    size_t pl = strlen(snt_path);
    if (snt_path2) {
        *out_stype = "cpap.flow";
        *out_ch = k_flow_ch;
        *out_nch = 1;
        *out_hz_x10 = 250;
        return snt4_file_is_gzip(open1);
    }
    if (pl > 9 && strcmp(snt_path + pl - 9, "_flow.snt") == 0) {
        *out_stype = "cpap.flow";
        *out_ch = k_flow_ch;
        *out_nch = 1;
        *out_hz_x10 = 250;
        return snt4_file_is_gzip(open1);
    }
    if (pl > 10 && strcmp(snt_path + pl - 10, "_press.snt") == 0) {
        *out_stype = "cpap.press";
        *out_ch = k_press_ch;
        *out_nch = 1;
        *out_hz_x10 = 250;
        return snt4_file_is_gzip(open1);
    }
    if (pl > 8 && strcmp(snt_path + pl - 8, "_sa2.snt") == 0) {
        if (access(open1, F_OK) != 0)
            snprintf(open1, open1_cap, "%.*s_overview.snt", (int)(pl - 8), snt_path);
        *out_stype = "cpap.sa2";
        *out_ch = k_sa2_ch;
        *out_nch = 2;
        *out_hz_x10 = 10;
        return snt4_file_is_gzip(open1);
    }
    if (pl > 8 && strcmp(snt_path + pl - 8, "_pld.snt") == 0) {
        if (access(open1, F_OK) != 0)
            snprintf(open1, open1_cap, "%.*s_overview.snt", (int)(pl - 8), snt_path);
        *out_stype = "cpap.pld";
        *out_ch = WAV_PLD_NAMES;
        *out_nch = 12;
        *out_hz_x10 = 5;
        return snt4_file_is_gzip(open1);
    }
    if (n_signals == 2 && signals[0].invalid_passthrough) {
        *out_stype = "cpap.sa2";
        *out_ch = k_sa2_ch;
        *out_nch = 2;
        *out_hz_x10 = 10;
    } else {
        *out_stype = "cpap.pld";
        *out_ch = WAV_PLD_NAMES;
        *out_nch = 12;
        *out_hz_x10 = 5;
    }
    return snt4_file_is_gzip(open1);
}

static esp_err_t edf_convert_snt4_to_edf(const char *open1, const char *snt_path2,
                                         const char *stype1, const char *const *ch1,
                                         int n_ch1, uint16_t hz_x10,
                                         const char *edf_path,
                                         const char *patient_id, const char *recording_id,
                                         const char *start_date, const char *start_time,
                                         const edf_signal_def_t *signals, int n_signals,
                                         const char *record_dur, const int *channel_map,
                                         int skip_records, int max_records)
{
    static const char *const k_press_ch[1] = { "press" };
    uint32_t total1 = 0, total2 = 0;
    wav_v4_cur_t c1 = {0}, c2 = {0};
    if (!wav_v4_cur_open(&c1, open1, stype1, ch1, n_ch1, &total1, &hz_x10)) {
        ESP_LOGW(TAG, "cannot open %s", open1);
        return ESP_FAIL;
    }
    if (snt_path2) {
        uint16_t hz2 = hz_x10;
        if (!wav_v4_cur_open(&c2, snt_path2, "cpap.press", k_press_ch, 1, &total2, &hz2)) {
            wav_v4_cur_close(&c1);
            ESP_LOGW(TAG, "cannot open %s", snt_path2);
            return ESP_FAIL;
        }
    }

    int snt_channels = snt_path2 ? (n_ch1 + 1) : n_ch1;
    if (!is_channel_map_valid(channel_map, n_signals, snt_channels)) {
        ESP_LOGE(TAG, "%s: channel mapping invalid: snt_channels=%d n_signals=%d",
                 open1, snt_channels, n_signals);
        wav_v4_cur_close(&c1);
        if (snt_path2) wav_v4_cur_close(&c2);
        return ESP_FAIL;
    }

    int *spr = malloc((size_t)n_signals * sizeof(int));
    edf_signal_def_t *sig = malloc((size_t)n_signals * sizeof(edf_signal_def_t));
    if (!spr || !sig) {
        free(spr); free(sig);
        wav_v4_cur_close(&c1);
        if (snt_path2) wav_v4_cur_close(&c2);
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < n_signals; i++) {
        spr[i] = (hz_x10 * 60) / 10;
        sig[i] = signals[i];
        sig[i].samples_per_record = spr[i];
    }

    uint32_t total_samples = total1;
    if (snt_path2 && total2 < total_samples) total_samples = total2;
    uint32_t skip_samples = (skip_records > 0) ? (uint32_t)skip_records : 0;
    uint32_t max_samples = (max_records > 0) ? (uint32_t)max_records : 0;
    if (skip_samples > total_samples) skip_samples = total_samples;
    total_samples -= skip_samples;
    if (max_samples > 0 && max_samples < total_samples) total_samples = max_samples;
    int total_records = (spr[0] > 0) ? (int)(total_samples / (uint32_t)spr[0]) : 0;
    if (total_records < 0) total_records = 0;

    if (total_records == 0) {
        char tmp_path[380];
        FILE *edf = edf_open_atomic_file(edf_path, tmp_path, sizeof(tmp_path));
        esp_err_t er = edf ? ESP_OK : ESP_FAIL;
        if (edf && (edf_write_header(edf, patient_id, recording_id,
                                     start_date, start_time,
                                     0, record_dur, "EDF", sig, n_signals) < 0 ||
                    edf_finalize_atomic_file(edf, tmp_path, edf_path) != ESP_OK)) {
            er = ESP_FAIL;
        }
        free(spr); free(sig);
        wav_v4_cur_close(&c1);
        if (snt_path2) wav_v4_cur_close(&c2);
        return er;
    }

    if (skip_samples > 0) {
        wav_v4_cur_read(&c1, NULL, 0, 0, skip_samples);
        if (snt_path2) wav_v4_cur_read(&c2, NULL, 0, 0, skip_samples);
    }

    char tmp_path[380];
    FILE *edf = edf_open_atomic_file(edf_path, tmp_path, sizeof(tmp_path));
    if (!edf || edf_write_header(edf, patient_id, recording_id,
                                 start_date, start_time, total_records, record_dur,
                                 "EDF", sig, n_signals) < 0) {
        if (edf) edf_discard_atomic_file(edf, tmp_path);
        free(spr); free(sig);
        wav_v4_cur_close(&c1);
        if (snt_path2) wav_v4_cur_close(&c2);
        return ESP_FAIL;
    }

    int samples_per_record = spr[0];
    size_t record_bytes = (size_t)samples_per_record * (size_t)n_signals * sizeof(int16_t);
    size_t raw_record_bytes = (size_t)samples_per_record * (size_t)snt_channels * sizeof(int16_t);
    int16_t *raw = heap_caps_malloc(raw_record_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *record_buf = heap_caps_malloc(record_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw || !record_buf) {
        free(raw); free(record_buf); free(spr); free(sig);
        edf_discard_atomic_file(edf, tmp_path);
        wav_v4_cur_close(&c1);
        if (snt_path2) wav_v4_cur_close(&c2);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = ESP_OK;
    for (int rec = 0; rec < total_records && ret == ESP_OK; rec++) {
        memset(raw, 0, raw_record_bytes);
        int g1 = wav_v4_cur_read(&c1, raw, snt_channels, 0, samples_per_record);
        int g2 = snt_path2 ? wav_v4_cur_read(&c2, raw, snt_channels, n_ch1, samples_per_record) : g1;
        int avail_samples = g1 < g2 ? g1 : g2;
        if (c1.err || (snt_path2 && c2.err) || avail_samples < samples_per_record) {
            ret = ESP_FAIL;
            break;
        }
        ret = wav_encode_and_write_record(edf, raw, avail_samples, snt_channels,
                                          SNT_MISSING, sig, n_signals,
                                          samples_per_record, channel_map, record_buf);
    }

    free(raw);
    free(record_buf);
    free(spr);
    free(sig);
    if (ret != ESP_OK) {
        edf_discard_atomic_file(edf, tmp_path);
    } else if (edf_finalize_atomic_file(edf, tmp_path, edf_path) != ESP_OK) {
        ret = ESP_FAIL;
    }
    wav_v4_cur_close(&c1);
    if (snt_path2) wav_v4_cur_close(&c2);
    return ret;
}

esp_err_t edf_convert_snt_to_edf(const char *snt_path, const char *edf_path,
                                 const char *patient_id, const char *recording_id,
                                 const char *start_date, const char *start_time,
                                 const edf_signal_def_t *signals, int n_signals,
                                 const char *record_dur,
                                 const int *channel_map,
                                 int skip_records, int max_records,
                                 const char *second_snt_path)
{
    char open1[360];
    const char *stype1 = NULL;
    const char *const *ch1 = NULL;
    int n_ch1 = 0;
    uint16_t v4_hz_x10 = 10;
    if (wav_resolve_v4_stream(snt_path, second_snt_path, signals, n_signals,
                              open1, sizeof(open1), &stype1, &ch1, &n_ch1, &v4_hz_x10)) {
        return edf_convert_snt4_to_edf(open1, second_snt_path, stype1, ch1, n_ch1, v4_hz_x10,
                                       edf_path, patient_id, recording_id,
                                       start_date, start_time, signals, n_signals,
                                       record_dur, channel_map, skip_records, max_records);
    }

    uint32_t skip_samples = (uint32_t)skip_records;
    uint32_t max_samples = (uint32_t)max_records;
    const char *snt_path2 = second_snt_path;

    FILE *snt = fopen(snt_path, "rb");
    if (!snt) {
        ESP_LOGW(TAG, "cannot open %s: %s", snt_path, strerror(errno));
        return ESP_FAIL;
    }

    FILE *snt2 = NULL;
    if (snt_path2) {
        snt2 = fopen(snt_path2, "rb");
        if (!snt2) {
            ESP_LOGW(TAG, "cannot open %s: %s", snt_path2, strerror(errno));
            fclose(snt);
            return ESP_FAIL;
        }
    }

    snt_header_t hdr;
    if (snt_read_header(snt, &hdr) != ESP_OK) {
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_FAIL;
    }

    if (snt2) {
        snt_header_t hdr2;
        if (snt_read_header(snt2, &hdr2) != ESP_OK) {
            ESP_LOGW(TAG, "cannot read header from %s", snt_path2);
            fclose(snt); fclose(snt2);
            return ESP_FAIL;
        }
        if (hdr.n_channels != 1 || hdr2.n_channels != 1) {
            ESP_LOGE(TAG, "v2 pair mode requires 1-ch files: %s has %d ch, %s has %d ch",
                     snt_path, hdr.n_channels, snt_path2, hdr2.n_channels);
            fclose(snt); fclose(snt2);
            return ESP_FAIL;
        }
        hdr.n_channels = 2;
    }

    int snt_channels = hdr.n_channels;
    int16_t snt_missing = snt_missing_for(hdr.version);
    if (!is_channel_map_valid(channel_map, n_signals, snt_channels)) {
        ESP_LOGE(TAG, "%s: channel mapping invalid: snt_channels=%d n_signals=%d",
                 snt_path, snt_channels, n_signals);
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_FAIL;
    }

    int hz_x10 = hdr.sample_hz_x10;
    int *spr = malloc(n_signals * sizeof(int));
    edf_signal_def_t *sig = malloc(n_signals * sizeof(edf_signal_def_t));
    if (!spr || !sig) {
        ESP_LOGE(TAG, "malloc spr/sig failed");
        free(spr); free(sig);
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < n_signals; i++) {
        spr[i] = (hz_x10 * 60) / 10;
        sig[i] = signals[i];
        sig[i].samples_per_record = spr[i];
    }

    uint32_t total_samples = hdr.sample_count;
    {
        uint32_t avail = snt_available_samples(snt, snt2 ? 1 : snt_channels);
        if (snt2) {
            uint32_t avail2 = snt_available_samples(snt2, 1);
            if (avail2 < avail) avail = avail2;
        }
        if (avail < total_samples) {
            ESP_LOGW(TAG, "%s: header claims %u samples but only %u are on disk "
                     "(torn tail from an interrupted session) — exporting %u",
                     snt_path, (unsigned)total_samples, (unsigned)avail, (unsigned)avail);
            total_samples = avail;
        }
    }

    if (skip_samples > total_samples) {
        ESP_LOGW(TAG, "%s: skip_samples (%u) > sample_count (%u), clamping",
                 snt_path, (unsigned)skip_samples, (unsigned)total_samples);
        skip_samples = total_samples;
    }
    total_samples -= skip_samples;

    if (max_samples > 0 && max_samples < total_samples) {
        ESP_LOGI(TAG, "%s: truncating %u → %u samples (MaskOff end-trim)",
                 snt_path, (unsigned)total_samples, (unsigned)max_samples);
        total_samples = max_samples;
    }
    int total_records = (int)(total_samples / spr[0]);
    if (total_records < 0) total_records = 0;

    if (total_records == 0) {
        ESP_LOGI(TAG, "%s: short session (%u samples < %d spr), writing header-only EDF",
                 snt_path, (unsigned)total_samples, spr[0]);
        char tmp_path[380];
        FILE *edf = edf_open_atomic_file(edf_path, tmp_path, sizeof(tmp_path));
        if (!edf) {
            ESP_LOGE(TAG, "cannot create %s: %s", edf_path, strerror(errno));
            free(spr); free(sig);
            fclose(snt);
            if (snt2) fclose(snt2);
            return ESP_FAIL;
        }
        if (edf_write_header(edf, patient_id, recording_id,
                             start_date, start_time,
                             0, record_dur, "EDF", sig, n_signals) < 0 ||
            edf_finalize_atomic_file(edf, tmp_path, edf_path) != ESP_OK) {
            ESP_LOGE(TAG, "cannot write %s: %s", edf_path, strerror(errno));
            free(spr); free(sig);
            fclose(snt);
            if (snt2) fclose(snt2);
            return ESP_FAIL;
        }
        free(spr); free(sig);
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "converting %s → %s: %u samples (skip %u), %d records, %d ch",
             snt_path, edf_path, (unsigned)total_samples, (unsigned)skip_samples,
             total_records, n_signals);

    if (skip_samples > 0) {
        int primary_channels = snt2 ? 1 : snt_channels;
        long skip_bytes = (long)skip_samples * primary_channels * sizeof(int16_t);
        if (fseek(snt, sizeof(snt_header_t) + skip_bytes, SEEK_SET) != 0) {
            ESP_LOGW(TAG, "%s: fseek skip failed, starting from beginning", snt_path);
            fseek(snt, sizeof(snt_header_t), SEEK_SET);
        }
        if (snt2) {
            long skip2 = (long)skip_samples * sizeof(int16_t);
            if (fseek(snt2, sizeof(snt_header_t) + skip2, SEEK_SET) != 0) {
                ESP_LOGW(TAG, "%s: fseek skip failed, starting from beginning", snt_path2);
                fseek(snt2, sizeof(snt_header_t), SEEK_SET);
            }
        }
    }

    char tmp_path[380];
    FILE *edf = edf_open_atomic_file(edf_path, tmp_path, sizeof(tmp_path));
    if (!edf) {
        ESP_LOGE(TAG, "cannot create %s: %s", edf_path, strerror(errno));
        fclose(snt);
        if (snt2) fclose(snt2);
        free(spr); free(sig);
        return ESP_FAIL;
    }

    int header_bytes = edf_write_header(edf, patient_id, recording_id,
                                        start_date, start_time,
                                        total_records, record_dur,
                                        "EDF", sig, n_signals);
    if (header_bytes < 0) {
        ESP_LOGE(TAG, "edf_write_header failed for %s", edf_path);
        free(spr); free(sig);
        edf_discard_atomic_file(edf, tmp_path);
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_FAIL;
    }

    int samples_per_record = spr[0];
    int record_data_samples = samples_per_record * n_signals;
    size_t record_bytes = record_data_samples * sizeof(int16_t);
    size_t raw_record_bytes = samples_per_record * snt_channels * sizeof(int16_t);

    int16_t *raw = heap_caps_malloc(raw_record_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *record_buf = heap_caps_malloc(record_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw || !record_buf) {
        ESP_LOGE(TAG, "malloc record buffers failed");
        free(raw); free(record_buf); free(spr); free(sig);
        edf_discard_atomic_file(edf, tmp_path);
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_ERR_NO_MEM;
    }

    for (int rec = 0; rec < total_records; rec++) {
        memset(raw, 0, raw_record_bytes);
        size_t avail = raw_record_bytes;
        if (rec == total_records - 1) {
            uint32_t remaining = total_samples - (uint32_t)rec * spr[0];
            if (remaining < (uint32_t)samples_per_record) {
                avail = remaining * snt_channels * sizeof(int16_t);
            }
        }
        if (avail > 0) {
            if (snt2) {
                int n_samp = (int)(avail / (snt_channels * sizeof(int16_t)));
                size_t ch_bytes = (size_t)n_samp * sizeof(int16_t);
                int16_t *flow_buf = heap_caps_malloc(ch_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                int16_t *press_buf = heap_caps_malloc(ch_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!flow_buf || !press_buf) {
                    ESP_LOGW(TAG, "v2 interleave malloc failed at record %d", rec);
                    free(flow_buf); free(press_buf);
                    free(raw); free(record_buf); free(spr); free(sig);
                    edf_discard_atomic_file(edf, tmp_path);
                    fclose(snt); fclose(snt2);
                    return ESP_ERR_NO_MEM;
                }
                if (fread(flow_buf, 1, ch_bytes, snt) != ch_bytes ||
                    fread(press_buf, 1, ch_bytes, snt2) != ch_bytes) {
                    ESP_LOGW(TAG, "v2 short read at record %d", rec);
                    free(flow_buf); free(press_buf);
                    free(raw); free(record_buf); free(spr); free(sig);
                    edf_discard_atomic_file(edf, tmp_path);
                    fclose(snt); fclose(snt2);
                    return ESP_FAIL;
                }
                for (int s = 0; s < n_samp; s++) {
                    raw[s * 2]     = flow_buf[s];
                    raw[s * 2 + 1] = press_buf[s];
                }
                free(flow_buf); free(press_buf);
            } else {
                if (fread(raw, 1, avail, snt) != avail) {
                    ESP_LOGW(TAG, "short read at record %d", rec);
                    free(raw); free(record_buf); free(spr); free(sig);
                    edf_discard_atomic_file(edf, tmp_path);
                    fclose(snt);
                    return ESP_FAIL;
                }
            }
        }

        int avail_samples = (int)(avail / (snt_channels * sizeof(int16_t)));
        for (int ch = 0; ch < n_signals; ch++) {
            int snt_ch = channel_map ? channel_map[ch] : ch;
            double pmin = sig[ch].phys_min;
            double pspan = sig[ch].phys_max - sig[ch].phys_min;
            double dmin = sig[ch].dig_min;
            double dspan = sig[ch].dig_max - sig[ch].dig_min;
            double k = (pspan != 0.0) ? (dspan / pspan) : 0.0;
            bool passthrough = sig[ch].invalid_passthrough;
            for (int s = 0; s < samples_per_record; s++) {
                if (s < avail_samples) {
                    int16_t stored = raw[s * snt_channels + snt_ch];
                    if (passthrough && stored == snt_missing) {
                        record_buf[ch * samples_per_record + s] = -1;
                        continue;
                    }
                    double phys = stored / 100.0;
                    double dig = dmin + (phys - pmin) * k;
                    int idig = (int)(dig < 0 ? dig - 0.5 : dig + 0.5);
                    if (!passthrough || sig[ch].clamp_valid) {
                        idig = clamp_i16(idig, sig[ch].dig_min, sig[ch].dig_max);
                    } else {
                        idig = clamp_i16(idig, INT16_MIN, INT16_MAX);
                    }
                    record_buf[ch * samples_per_record + s] = (int16_t)idig;
                } else {
                    record_buf[ch * samples_per_record + s] = passthrough ? -1 : 0;
                }
            }
        }

        if (!edf_write_all(edf, record_buf, record_bytes)) {
            free(raw); free(record_buf); free(spr); free(sig);
            edf_discard_atomic_file(edf, tmp_path);
            fclose(snt);
            if (snt2) fclose(snt2);
            return ESP_FAIL;
        }

        uint16_t crc = edf_crc16_ccitt((uint8_t *)record_buf, record_bytes);
        int16_t crc_val = (int16_t)crc;
        if (!edf_write_all(edf, &crc_val, sizeof(crc_val))) {
            free(raw); free(record_buf); free(spr); free(sig);
            edf_discard_atomic_file(edf, tmp_path);
            fclose(snt);
            if (snt2) fclose(snt2);
            return ESP_FAIL;
        }
    }

    free(raw);
    free(record_buf);
    free(spr);
    free(sig);

    if (edf_finalize_atomic_file(edf, tmp_path, edf_path) != ESP_OK) {
        ESP_LOGE(TAG, "cannot finalize %s: %s", edf_path, strerror(errno));
        fclose(snt);
        if (snt2) fclose(snt2);
        return ESP_FAIL;
    }
    fclose(snt);
    if (snt2) fclose(snt2);
    ESP_LOGI(TAG, "EDF conversion complete: %s", edf_path);
    return ESP_OK;
}
