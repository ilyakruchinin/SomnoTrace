/*
 * SomnoTrace - SNTv4 append-only streaming container writer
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

#include "snt4_writer.h"
#include "snt4_codec.h"
#include "snt4_gzip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SNT4_HOST
#include "esp_heap_caps.h"
#endif

#define SNT4_WRITER_INIT_CAP 32768u

struct snt4_writer {
    FILE    *f;
    uint8_t *staged;
    size_t   staged_len;
    size_t   staged_cap;
    bool     fresh;
    bool     has_tlv;      /* true if staged contains at least one TLV beyond preamble */
    bool     failed;
};

static void *writer_alloc(size_t sz)
{
#ifdef SNT4_HOST
    return malloc(sz);
#else
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
#endif
}

static void *writer_realloc(void *ptr, size_t sz)
{
#ifdef SNT4_HOST
    return realloc(ptr, sz);
#else
    void *p = heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, sz);
#endif
}

snt4_writer_t *snt4_writer_open(const char *path, bool append)
{
    if (!path || !path[0]) return NULL;

    bool write_preamble = true;
    FILE *f = NULL;

    if (append) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            if (snt4_truncate_torn_tail(path, NULL) == 0 &&
                stat(path, &st) == 0 && st.st_size > 0) {
                write_preamble = false;
                f = fopen(path, "ab");
            }
        }
    }
    if (!f) {
        write_preamble = true;
        f = fopen(path, "wb");
    }
    if (!f) return NULL;

    snt4_writer_t *w = (snt4_writer_t *)writer_alloc(sizeof(*w));
    if (!w) { fclose(f); return NULL; }
    memset(w, 0, sizeof(*w));

    w->staged = (uint8_t *)writer_alloc(SNT4_WRITER_INIT_CAP);
    if (!w->staged) { fclose(f); free(w); return NULL; }
    w->f = f;
    w->staged_cap = SNT4_WRITER_INIT_CAP;
    w->fresh = write_preamble;

    if (write_preamble) {
        snt4_write_u32_le(w->staged + 0, SNT4_MAGIC_U32);
        snt4_write_u16_le(w->staged + 4, SNT4_VERSION);
        snt4_write_u16_le(w->staged + 6, 0u);
        w->staged_len = SNT4_PREAMBLE_SIZE;
    }
    return w;
}

bool snt4_writer_is_fresh(const snt4_writer_t *w)
{
    return w && w->fresh;
}

static int ensure_space(snt4_writer_t *w, size_t extra)
{
    size_t need = w->staged_len + extra;
    if (need <= w->staged_cap) return 0;
    size_t new_cap = w->staged_cap;
    while (new_cap < need) new_cap *= 2u;
    uint8_t *nb = (uint8_t *)writer_realloc(w->staged, new_cap);
    if (!nb) return -1;
    w->staged = nb;
    w->staged_cap = new_cap;
    return 0;
}

static int append_tlv_raw(snt4_writer_t *w, uint8_t type, uint8_t flags,
                          uint16_t stream_id, const uint8_t *payload,
                          uint32_t payload_len)
{
    if (!w || w->failed || (!payload && payload_len > 0)) return -1;
    size_t rec_len = SNT4_TLV_HDR_SIZE + (size_t)payload_len;

    if (w->has_tlv && (w->staged_len + rec_len > SNT4_FLUSH_TARGET_BYTES)) {
        if (snt4_writer_flush(w, false) != 0) return -1;
    }
    if (ensure_space(w, rec_len) != 0) {
        w->failed = true;
        return -1;
    }

    uint8_t *dst = w->staged + w->staged_len;
    dst[0] = type;
    dst[1] = flags;
    snt4_write_u16_le(dst + 2, stream_id);
    snt4_write_u32_le(dst + 4, payload_len);
    if (payload_len > 0) memcpy(dst + SNT4_TLV_HDR_SIZE, payload, payload_len);
    w->staged_len += rec_len;
    w->has_tlv = true;
    return 0;
}

int snt4_writer_write_schema(snt4_writer_t *w, uint16_t stream_id, uint8_t flags,
                             const char *schema_json)
{
    if (!schema_json) return -1;
    return append_tlv_raw(w, SNT4_REC_SCHEMA, flags, stream_id,
                          (const uint8_t *)schema_json, (uint32_t)strlen(schema_json));
}

int snt4_writer_write_block(snt4_writer_t *w, uint16_t stream_id,
                            int64_t start_epoch_us, uint64_t duration_us,
                            uint32_t n_samples, uint16_t block_flags,
                            uint8_t default_enc,
                            const snt4_channel_desc_t *channels,
                            const void *const *ch_ptrs, int n_channels)
{
    if (!w || w->failed || !channels || !ch_ptrs || n_channels <= 0 || n_channels > SNT4_MAX_CHANNELS)
        return -1;

    size_t max_payload = SNT4_DATA_HDR_SIZE;
    for (int c = 0; c < n_channels; c++) {
        uint8_t enc = channels[c].encoding_override >= 0
                    ? (uint8_t)channels[c].encoding_override
                    : default_enc;
        size_t b = snt4_plane_max_bytes(enc, channels[c].dtype, n_samples);
        if (b == 0 && n_samples > 0) return -1;
        max_payload += b;
    }

    size_t worst_rec = SNT4_TLV_HDR_SIZE + max_payload;
    if (w->has_tlv && (w->staged_len >= SNT4_FLUSH_TARGET_BYTES ||
                       w->staged_len + worst_rec > SNT4_WRITER_INIT_CAP)) {
        if (snt4_writer_flush(w, false) != 0) return -1;
    }
    if (ensure_space(w, worst_rec) != 0) {
        w->failed = true;
        return -1;
    }

    uint8_t *dst = w->staged + w->staged_len;
    size_t payload_len = snt4_encode_block_payload(
        dst + SNT4_TLV_HDR_SIZE, max_payload,
        start_epoch_us, duration_us, n_samples, block_flags, default_enc,
        channels, ch_ptrs, n_channels);
    if (payload_len == 0) {
        w->failed = true;
        return -1;
    }

    dst[0] = SNT4_REC_DATA_BLOCK;
    dst[1] = 0u;
    snt4_write_u16_le(dst + 2, stream_id);
    snt4_write_u32_le(dst + 4, (uint32_t)payload_len);
    w->staged_len += SNT4_TLV_HDR_SIZE + payload_len;
    w->has_tlv = true;
    if (w->staged_len >= SNT4_FLUSH_TARGET_BYTES) {
        if (snt4_writer_flush(w, false) != 0) return -1;
    }
    return 0;
}

int snt4_writer_write_events(snt4_writer_t *w, uint16_t stream_id,
                             const char *jsonl, size_t len)
{
    return append_tlv_raw(w, SNT4_REC_EVENT_BLOCK, 0u, stream_id,
                          (const uint8_t *)jsonl, (uint32_t)len);
}

int snt4_writer_write_meta(snt4_writer_t *w, const char *meta_json)
{
    if (!meta_json) return -1;
    return append_tlv_raw(w, SNT4_REC_META, 0u, 0u,
                          (const uint8_t *)meta_json, (uint32_t)strlen(meta_json));
}

int snt4_writer_write_summary(snt4_writer_t *w, const char *summary_json)
{
    if (!summary_json) return -1;
    return append_tlv_raw(w, SNT4_REC_SUMMARY, 0u, 0u,
                          (const uint8_t *)summary_json, (uint32_t)strlen(summary_json));
}

size_t snt4_writer_staged_len(const snt4_writer_t *w)
{
    return w ? w->staged_len : 0u;
}

int snt4_writer_flush(snt4_writer_t *w, bool do_fsync)
{
    if (!w || !w->f || w->failed) return -1;
    if (w->staged_len > 0) {
        if (!snt4_gzip_write_member(w->f, w->staged, w->staged_len)) {
            w->failed = true;
            return -1;
        }
        w->staged_len = 0;
        w->has_tlv = false;
    }
    if (fflush(w->f) != 0) {
        w->failed = true;
        return -1;
    }
    if (do_fsync && fsync(fileno(w->f)) != 0) {
        w->failed = true;
        return -1;
    }
    return 0;
}

int snt4_writer_close(snt4_writer_t *w)
{
    if (!w) return 0;
    int rc = 0;
    if (w->f) {
        if (!w->failed && snt4_writer_flush(w, true) != 0) rc = -1;
        if (fclose(w->f) != 0) rc = -1;
        w->f = NULL;
    }
    free(w->staged);
    free(w);
    return rc;
}
