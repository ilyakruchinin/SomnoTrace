/*
 * SomnoTrace - SNTv4 streaming container reader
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

#include "snt4_reader.h"
#include "snt4_codec.h"
#include "snt4_gzip.h"

#include "cJSON.h"

#include <stdlib.h>
#include <string.h>

#ifndef SNT4_HOST
#include "esp_heap_caps.h"
#endif

#define SNT4_READER_INIT_CAP 16384u
#define SNT4_READER_MAX_REC  (4u * 1024u * 1024u)

struct snt4_reader {
    snt4_gz_stream_t   *gz;
    uint8_t            *payload;
    size_t              payload_cap;
    bool                had_error;

    snt4_stream_info_t  streams[SNT4_MAX_STREAMS];
    int                 n_streams;

    snt4_time_adj_t     adjs[SNT4_MAX_TIME_ADJUSTMENTS];
    int                 n_adjs;
};

static void *reader_alloc(size_t sz)
{
#ifdef SNT4_HOST
    return calloc(1, sz);
#else
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(1, sz);
#endif
}

static void *reader_realloc(void *ptr, size_t sz)
{
#ifdef SNT4_HOST
    return realloc(ptr, sz);
#else
    void *p = heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, sz);
#endif
}

static bool gz_read_exact_stream(snt4_gz_stream_t *gz, uint8_t *dst, size_t n, bool *eof_clean)
{
    size_t got = 0;
    while (got < n) {
        int r = snt4_gz_read(gz, dst + got, n - got);
        if (r < 0) return false;
        if (r == 0) {
            if (got == 0 && eof_clean && !snt4_gz_had_error(gz)) *eof_clean = true;
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

snt4_reader_t *snt4_reader_open(const char *path)
{
    snt4_gz_stream_t *gz = snt4_gz_open(path);
    if (!gz) return NULL;

    uint8_t pre[SNT4_PREAMBLE_SIZE];
    if (!gz_read_exact_stream(gz, pre, sizeof(pre), NULL) ||
        snt4_read_u32_le(pre + 0) != SNT4_MAGIC_U32 ||
        snt4_read_u16_le(pre + 4) != SNT4_VERSION) {
        snt4_gz_close(gz);
        return NULL;
    }

    snt4_reader_t *r = (snt4_reader_t *)reader_alloc(sizeof(*r));
    if (!r) { snt4_gz_close(gz); return NULL; }
    r->payload = (uint8_t *)reader_alloc(SNT4_READER_INIT_CAP);
    if (!r->payload) { free(r); snt4_gz_close(gz); return NULL; }
    r->gz = gz;
    r->payload_cap = SNT4_READER_INIT_CAP;
    return r;
}

void snt4_reader_close(snt4_reader_t *r)
{
    if (!r) return;
    if (r->gz) snt4_gz_close(r->gz);
    for (int i = 0; i < r->n_streams; i++)
        free(r->streams[i].raw_json);
    free(r->payload);
    free(r);
}

static snt4_stream_info_t *get_or_alloc_stream(snt4_reader_t *r, uint16_t stream_id)
{
    for (int i = 0; i < r->n_streams; i++) {
        if (r->streams[i].stream_id == stream_id)
            return &r->streams[i];
    }
    if (r->n_streams >= SNT4_MAX_STREAMS) return NULL;
    snt4_stream_info_t *s = &r->streams[r->n_streams++];
    memset(s, 0, sizeof(*s));
    s->stream_id = stream_id;
    return s;
}

static void str_copy_trim(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1u;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static bool parse_schema_json(snt4_reader_t *r, uint16_t stream_id, uint8_t flags,
                              const char *json, size_t json_len)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return false;

    snt4_stream_info_t *s = get_or_alloc_stream(r, stream_id);
    if (!s) { cJSON_Delete(root); return false; }

    if (flags & SNT4_SCHEMA_FLAG_REPLACE)
        s->replace_gen++;

    free(s->raw_json);
    s->raw_json = (char *)reader_alloc(json_len + 1u);
    if (s->raw_json) {
        memcpy(s->raw_json, json, json_len);
        s->raw_json[json_len] = '\0';
    }

    cJSON *st = cJSON_GetObjectItem(root, "stream_type");
    str_copy_trim(s->stream_type, sizeof(s->stream_type), cJSON_IsString(st) ? st->valuestring : "");

    cJSON *src = cJSON_GetObjectItem(root, "source");
    str_copy_trim(s->source, sizeof(s->source), cJSON_IsString(src) ? src->valuestring : "");

    cJSON *knd = cJSON_GetObjectItem(root, "kind");
    s->is_sparse = cJSON_IsString(knd) && strcmp(knd->valuestring, "sparse") == 0;

    cJSON *enc = cJSON_GetObjectItem(root, "default_encoding");
    s->default_encoding = cJSON_IsNumber(enc) ? (uint8_t)enc->valueint : SNT4_ENC_RAW;

    s->period_num_us = 0;
    s->period_den = 1;
    cJSON *per = cJSON_GetObjectItem(root, "period_us");
    if (cJSON_IsArray(per)) {
        cJSON *p0 = cJSON_GetArrayItem(per, 0);
        cJSON *p1 = cJSON_GetArrayItem(per, 1);
        if (cJSON_IsNumber(p0)) s->period_num_us = (int64_t)p0->valuedouble;
        if (cJSON_IsNumber(p1) && (int64_t)p1->valuedouble > 0)
            s->period_den = (int64_t)p1->valuedouble;
    }

    s->n_channels = 0;
    cJSON *chs = cJSON_GetObjectItem(root, "channels");
    if (cJSON_IsArray(chs)) {
        cJSON *ch = NULL;
        cJSON_ArrayForEach(ch, chs) {
            if (s->n_channels >= SNT4_MAX_CHANNELS) break;
            snt4_channel_desc_t *cd = &s->channels[s->n_channels];
            memset(cd, 0, sizeof(*cd));
            cd->scale = 1.0;
            cd->encoding_override = -1;

            cJSON *cn = cJSON_GetObjectItem(ch, "name");
            cJSON *cu = cJSON_GetObjectItem(ch, "unit");
            cJSON *cdt = cJSON_GetObjectItem(ch, "dtype");
            cJSON *cs = cJSON_GetObjectItem(ch, "scale");
            cJSON *co = cJSON_GetObjectItem(ch, "offset");
            cJSON *cm = cJSON_GetObjectItem(ch, "missing");
            cJSON *ce = cJSON_GetObjectItem(ch, "encoding");

            str_copy_trim(cd->name, sizeof(cd->name), cJSON_IsString(cn) ? cn->valuestring : "");
            str_copy_trim(cd->unit, sizeof(cd->unit), cJSON_IsString(cu) ? cu->valuestring : "");
            if (!cJSON_IsString(cdt) || !snt4_dtype_from_name(cdt->valuestring, &cd->dtype)) {
                cJSON_Delete(root);
                return false;
            }
            if (cJSON_IsNumber(cs)) cd->scale = cs->valuedouble;
            if (cJSON_IsNumber(co)) cd->offset = co->valuedouble;
            if (cJSON_IsNumber(cm)) {
                cd->missing = (int64_t)cm->valuedouble;
                cd->has_missing = true;
            }
            if (cJSON_IsNumber(ce)) cd->encoding_override = (int16_t)ce->valueint;
            s->n_channels++;
        }
    }

    cJSON_Delete(root);
    return true;
}

static void parse_meta_json(snt4_reader_t *r, const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return;
    cJSON *adjs = cJSON_GetObjectItem(root, "time_adjustments");
    if (cJSON_IsArray(adjs)) {
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, adjs) {
            if (r->n_adjs >= SNT4_MAX_TIME_ADJUSTMENTS) break;
            cJSON *fr = cJSON_GetObjectItem(item, "from_us");
            cJSON *to = cJSON_GetObjectItem(item, "to_us");
            cJSON *of = cJSON_GetObjectItem(item, "offset_us");
            if (cJSON_IsNumber(fr) && cJSON_IsNumber(to) && cJSON_IsNumber(of)) {
                r->adjs[r->n_adjs].from_us   = (int64_t)fr->valuedouble;
                r->adjs[r->n_adjs].to_us     = (int64_t)to->valuedouble;
                r->adjs[r->n_adjs].offset_us = (int64_t)of->valuedouble;
                r->n_adjs++;
            }
        }
    }
    cJSON_Delete(root);
}

snt4_iter_status_t snt4_reader_next(snt4_reader_t *r, snt4_record_t *out)
{
    if (!r || !r->gz || !out) return SNT4_ITER_ERR;
    memset(out, 0, sizeof(*out));

    uint8_t hdr[SNT4_TLV_HDR_SIZE];
    bool eof_clean = false;
    if (!gz_read_exact_stream(r->gz, hdr, sizeof(hdr), &eof_clean)) {
        if (eof_clean) return SNT4_ITER_EOF;
        r->had_error = true;
        return SNT4_ITER_ERR;
    }

    out->type        = hdr[0];
    out->flags       = hdr[1];
    out->stream_id   = snt4_read_u16_le(hdr + 2);
    out->payload_len = snt4_read_u32_le(hdr + 4);

    if (out->payload_len > SNT4_READER_MAX_REC) {
        r->had_error = true;
        return SNT4_ITER_ERR;
    }
    if ((size_t)out->payload_len + 1u > r->payload_cap) {
        size_t new_cap = r->payload_cap;
        while (new_cap < (size_t)out->payload_len + 1u) new_cap *= 2u;
        uint8_t *nb = (uint8_t *)reader_realloc(r->payload, new_cap);
        if (!nb) {
            r->had_error = true;
            return SNT4_ITER_ERR;
        }
        r->payload = nb;
        r->payload_cap = new_cap;
    }

    if (out->payload_len > 0) {
        if (!gz_read_exact_stream(r->gz, r->payload, out->payload_len, NULL)) {
            r->had_error = true;
            return SNT4_ITER_ERR;
        }
    }
    r->payload[out->payload_len] = '\0';
    out->payload = r->payload;

    switch (out->type) {
    case SNT4_REC_SCHEMA:
        if (!parse_schema_json(r, out->stream_id, out->flags,
                               (const char *)r->payload, out->payload_len)) {
            r->had_error = true;
            return SNT4_ITER_ERR;
        }
        out->stream = snt4_reader_find_stream(r, out->stream_id);
        return SNT4_ITER_SCHEMA;
    case SNT4_REC_DATA_BLOCK:
        if (snt4_decode_block_header(r->payload, out->payload_len, &out->block) != 0) {
            r->had_error = true;
            return SNT4_ITER_ERR;
        }
        out->stream = snt4_reader_find_stream(r, out->stream_id);
        return SNT4_ITER_DATA_BLOCK;
    case SNT4_REC_EVENT_BLOCK:
        out->stream = snt4_reader_find_stream(r, out->stream_id);
        return SNT4_ITER_EVENT_BLOCK;
    case SNT4_REC_META:
        parse_meta_json(r, (const char *)r->payload);
        return SNT4_ITER_META;
    case SNT4_REC_SUMMARY:
        return SNT4_ITER_SUMMARY;
    default:
        return SNT4_ITER_UNKNOWN;
    }
}

bool snt4_reader_had_error(const snt4_reader_t *r)
{
    return !r || r->had_error || snt4_gz_had_error(r->gz);
}

const snt4_stream_info_t *snt4_reader_find_stream(const snt4_reader_t *r, uint16_t stream_id)
{
    if (!r) return NULL;
    for (int i = 0; i < r->n_streams; i++) {
        if (r->streams[i].stream_id == stream_id) return &r->streams[i];
    }
    return NULL;
}

const snt4_stream_info_t *snt4_reader_find_stream_by_type(const snt4_reader_t *r,
                                                          const char *stream_type)
{
    if (!r || !stream_type) return NULL;
    for (int i = 0; i < r->n_streams; i++) {
        if (strcmp(r->streams[i].stream_type, stream_type) == 0)
            return &r->streams[i];
    }
    return NULL;
}

int snt4_stream_find_channel(const snt4_stream_info_t *s, const char *name)
{
    if (!s || !name) return -1;
    for (int i = 0; i < s->n_channels; i++) {
        if (strcmp(s->channels[i].name, name) == 0) return i;
    }
    return -1;
}

int snt4_reader_time_adjustments(const snt4_reader_t *r, const snt4_time_adj_t **out)
{
    if (!r || !out) return 0;
    *out = r->adjs;
    return r->n_adjs;
}

int64_t snt4_reader_adjust_us(const snt4_reader_t *r, int64_t raw_us)
{
    if (!r) return raw_us;
    int64_t acc = 0;
    for (int i = 0; i < r->n_adjs; i++) {
        if (raw_us >= r->adjs[i].from_us && raw_us <= r->adjs[i].to_us)
            acc += r->adjs[i].offset_us;
    }
    return raw_us + acc;
}

int snt4_reader_decode_channels(const snt4_record_t *rec,
                                const char *const *want_names,
                                void **out_ptrs,
                                int n_want)
{
    if (!rec || rec->type != SNT4_REC_DATA_BLOCK || !rec->stream) return -1;
    const snt4_stream_info_t *s = rec->stream;
    if (s->n_channels <= 0 || s->n_channels > SNT4_MAX_CHANNELS) return -1;

    void *mapped[SNT4_MAX_CHANNELS] = {0};
    for (int i = 0; i < n_want; i++) {
        if (!want_names || !want_names[i] || !out_ptrs || !out_ptrs[i]) continue;
        int idx = snt4_stream_find_channel(s, want_names[i]);
        if (idx < 0) return -1;
        mapped[idx] = out_ptrs[i];
    }
    return snt4_decode_block_payload(rec->payload, rec->payload_len, NULL,
                                     s->channels, mapped, s->n_channels);
}

int snt4_reader_decode_all(const snt4_record_t *rec, void **out_ptrs, int max_channels)
{
    if (!rec || rec->type != SNT4_REC_DATA_BLOCK || !rec->stream) return -1;
    const snt4_stream_info_t *s = rec->stream;
    if (s->n_channels <= 0 || s->n_channels > max_channels) return -1;
    return snt4_decode_block_payload(rec->payload, rec->payload_len, NULL,
                                     s->channels, out_ptrs, s->n_channels);
}
