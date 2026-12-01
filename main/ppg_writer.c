/*
 * SomnoTrace - Lossless chunked multi-member .ppg.gz binary stream writer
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

#include "ppg_writer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef PPG_WRITER_HOST
#include <zlib.h>
#else
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "miniz.h"
#endif

/* Worst-case uncompressed PPG1 chunk: 24B hdr + 2*(4B seed + 749*5B) + 750B. */
#define PPG_RAW_BUF_CAP   8400u
#define PPG_COMP_BUF_CAP 16384u

/* Time gap > 1.5 s or backwards jump starts a new discontinuous chunk. */
#define PPG_GAP_THRESHOLD_US 1500000LL

struct ppg_writer {
    FILE    *f;
#ifndef PPG_WRITER_HOST
    tdefl_compressor comp;
#endif
    uint8_t  codec;
    uint16_t base_flags;
    uint16_t nominal_hz_x10;
    uint32_t chunks_written;

    /* Staging buffer for the currently accumulating PPG1 chunk */
    uint32_t ch1[PPG_CHUNK_MAX_SAMPLES];
    uint32_t ch2[PPG_CHUNK_MAX_SAMPLES];
    uint8_t  sflags[PPG_CHUNK_MAX_SAMPLES];
    uint16_t count;
    uint16_t chunk_flags;
    bool     next_discont;
    int64_t  chunk_start_us;
    int64_t  last_batch_end_us;

    /* Staging buffer for currently accumulating ACC1 chunk */
    int16_t  acc_x[PPG_ACC_MAX_SAMPLES];
    int16_t  acc_y[PPG_ACC_MAX_SAMPLES];
    int16_t  acc_z[PPG_ACC_MAX_SAMPLES];
    uint16_t acc_count;
    uint16_t acc_chunk_flags;
    bool     acc_next_discont;
    int64_t  acc_chunk_start_us;
    int64_t  acc_last_batch_end_us;

    uint8_t  raw_buf[PPG_RAW_BUF_CAP];
    uint8_t  comp_buf[PPG_COMP_BUF_CAP];
};

static void *ppg_alloc(size_t sz)
{
#ifdef PPG_WRITER_HOST
    return calloc(1, sz);
#else
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM);
    return p ? p : calloc(1, sz);
#endif
}

/* ── Little-endian integer & ZigZag-varint helpers ─────────────────── */

static inline void put_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void put_i64_le(uint8_t *p, int64_t v)
{
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)((u >> (8 * i)) & 0xFFu);
}

static inline uint16_t get_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int64_t get_i64_le(const uint8_t *p)
{
    uint64_t u = 0;
    for (int i = 0; i < 8; i++)
        u |= ((uint64_t)p[i] << (8 * i));
    return (int64_t)u;
}

/* Modular 32-bit ZigZag preserves full uint32_t range without signed UB. */
static inline uint32_t zz32_encode(uint32_t diff)
{
    uint32_t mask = (diff & 0x80000000u) ? 0xFFFFFFFFu : 0u;
    return (diff << 1) ^ mask;
}

static inline uint32_t zz32_decode(uint32_t zz)
{
    return (zz >> 1) ^ (0u - (zz & 1u));
}

static bool write_uvarint32(uint8_t *out, size_t cap, size_t *pos, uint32_t v)
{
    while (v >= 0x80u) {
        if (*pos >= cap) return false;
        out[(*pos)++] = (uint8_t)((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    if (*pos >= cap) return false;
    out[(*pos)++] = (uint8_t)v;
    return true;
}

static bool read_uvarint32(const uint8_t *in, size_t len, size_t *pos, uint32_t *out)
{
    uint32_t v = 0;
    for (int shift = 0; shift < 35; shift += 7) {
        if (*pos >= len) return false;
        uint8_t b = in[(*pos)++];
        /* Reject 5th byte overflow beyond 32 bits. */
        if (shift == 28 && (b & 0xF0u) != 0u) return false;
        v |= ((uint32_t)(b & 0x7Fu) << shift);
        if ((b & 0x80u) == 0u) {
            *out = v;
            return true;
        }
    }
    return false;
}

static bool encode_channel(uint8_t *out, size_t cap, size_t *pos,
                           uint8_t codec, const uint32_t *vals, uint16_t count)
{
    if (*pos + 4u > cap) return false;
    put_u32_le(out + *pos, vals[0]);
    *pos += 4u;

    uint32_t prev = vals[0];
    uint32_t prev_d1 = 0;
    for (uint16_t i = 1; i < count; i++) {
        uint32_t d1 = vals[i] - prev;
        prev = vals[i];
        uint32_t sym;
        if (codec == PPG_CODEC_DELTA2 && i >= 2u) {
            uint32_t d2 = d1 - prev_d1;
            sym = zz32_encode(d2);
        } else {
            sym = zz32_encode(d1);
        }
        prev_d1 = d1;
        if (!write_uvarint32(out, cap, pos, sym))
            return false;
    }
    return true;
}

static bool decode_channel(const uint8_t *in, size_t len, size_t *pos,
                           uint8_t codec, uint32_t *out, uint16_t count)
{
    if (*pos + 4u > len) return false;
    uint32_t prev = get_u32_le(in + *pos);
    *pos += 4u;
    out[0] = prev;

    uint32_t prev_d1 = 0;
    for (uint16_t i = 1; i < count; i++) {
        uint32_t zz = 0;
        if (!read_uvarint32(in, len, pos, &zz))
            return false;
        uint32_t diff = zz32_decode(zz);
        uint32_t d1 = (codec == PPG_CODEC_DELTA2 && i >= 2u)
                          ? (prev_d1 + diff)
                          : diff;
        prev += d1;
        out[i] = prev;
        prev_d1 = d1;
    }
    return true;
}

static bool encode_acc_channel(uint8_t *out, size_t cap, size_t *pos,
                               const int16_t *vals, uint16_t count)
{
    if (*pos + 2u > cap) return false;
    put_u16_le(out + *pos, (uint16_t)vals[0]);
    *pos += 2u;

    int32_t prev = (int32_t)vals[0];
    for (uint16_t i = 1; i < count; i++) {
        int32_t cur = (int32_t)vals[i];
        uint32_t diff = (uint32_t)(cur - prev);
        prev = cur;
        if (!write_uvarint32(out, cap, pos, zz32_encode(diff)))
            return false;
    }
    return true;
}

static bool decode_acc_channel(const uint8_t *in, size_t len, size_t *pos,
                               int16_t *out, uint16_t count)
{
    if (*pos + 2u > len) return false;
    int32_t prev = (int32_t)(int16_t)get_u16_le(in + *pos);
    *pos += 2u;
    out[0] = (int16_t)prev;

    for (uint16_t i = 1; i < count; i++) {
        uint32_t zz = 0;
        if (!read_uvarint32(in, len, pos, &zz))
            return false;
        int32_t diff = (int32_t)zz32_decode(zz);
        int32_t val = prev + diff;
        if (val < INT16_MIN || val > INT16_MAX) return false;
        prev = val;
        out[i] = (int16_t)val;
    }
    return true;
}

static void write_chunk_hdr(uint8_t *out, const char magic[4],
                            uint8_t codec, uint16_t flags,
                            int64_t start_epoch_us, uint32_t duration_us,
                            uint16_t count, uint16_t nominal_hz_x10)
{
    memcpy(out, magic, 4);
    out[4] = (uint8_t)PPG_CHUNK_VERSION;
    out[5] = codec;
    put_u16_le(out + 6, flags);
    put_i64_le(out + 8, start_epoch_us);
    put_u32_le(out + 16, duration_us);
    put_u16_le(out + 20, count);
    put_u16_le(out + 22, nominal_hz_x10);
}

static void read_chunk_hdr(const uint8_t *in, ppg_chunk_hdr_t *hdr)
{
    memcpy(hdr->magic, in, 4);
    hdr->version = in[4];
    hdr->codec = in[5];
    hdr->flags = get_u16_le(in + 6);
    hdr->start_epoch_us = get_i64_le(in + 8);
    hdr->duration_us = get_u32_le(in + 16);
    hdr->sample_count = get_u16_le(in + 20);
    hdr->nominal_hz_x10 = get_u16_le(in + 22);
}

/* ── Pure chunk codec ──────────────────────────────────────────────── */

size_t ppg_encode_chunk(uint8_t *out, size_t out_cap,
                        uint8_t codec, uint16_t flags,
                        int64_t start_epoch_us, uint32_t duration_us,
                        uint16_t nominal_hz_x10,
                        const uint32_t *ch1, const uint32_t *ch2,
                        const uint8_t *sample_flags, uint16_t count)
{
    if (!out || !ch1 || !ch2 || !sample_flags ||
        count == 0 || count > PPG_CHUNK_MAX_SAMPLES ||
        (codec != PPG_CODEC_DELTA1 && codec != PPG_CODEC_DELTA2) ||
        out_cap < PPG_CHUNK_HDR_SIZE)
        return 0;

    static const char magic[4] = {
        PPG_CHUNK_MAGIC_0, PPG_CHUNK_MAGIC_1, PPG_CHUNK_MAGIC_2, PPG_CHUNK_MAGIC_3
    };
    write_chunk_hdr(out, magic, codec, flags, start_epoch_us,
                    duration_us, count, nominal_hz_x10);

    size_t pos = PPG_CHUNK_HDR_SIZE;
    if (!encode_channel(out, out_cap, &pos, codec, ch1, count)) return 0;
    if (!encode_channel(out, out_cap, &pos, codec, ch2, count)) return 0;
    if (pos + count > out_cap) return 0;
    memcpy(out + pos, sample_flags, count);
    pos += count;
    return pos;
}

int ppg_decode_chunk(const uint8_t *in, size_t in_len,
                     ppg_chunk_hdr_t *hdr_out,
                     uint32_t *ch1_out, uint32_t *ch2_out,
                     uint8_t *flags_out, uint16_t max_samples)
{
    if (!in || in_len < PPG_CHUNK_HDR_SIZE || !hdr_out ||
        !ch1_out || !ch2_out || !flags_out)
        return -1;

    if (in[0] != PPG_CHUNK_MAGIC_0 || in[1] != PPG_CHUNK_MAGIC_1 ||
        in[2] != PPG_CHUNK_MAGIC_2 || in[3] != PPG_CHUNK_MAGIC_3)
        return -1;

    ppg_chunk_hdr_t hdr;
    read_chunk_hdr(in, &hdr);

    if (hdr.version != PPG_CHUNK_VERSION ||
        (hdr.codec != PPG_CODEC_DELTA1 && hdr.codec != PPG_CODEC_DELTA2) ||
        hdr.sample_count == 0 ||
        hdr.sample_count > PPG_CHUNK_MAX_SAMPLES ||
        hdr.sample_count > max_samples)
        return -1;

    size_t pos = PPG_CHUNK_HDR_SIZE;
    if (!decode_channel(in, in_len, &pos, hdr.codec, ch1_out, hdr.sample_count))
        return -1;
    if (!decode_channel(in, in_len, &pos, hdr.codec, ch2_out, hdr.sample_count))
        return -1;
    if (pos + hdr.sample_count > in_len)
        return -1;

    memcpy(flags_out, in + pos, hdr.sample_count);
    pos += hdr.sample_count;
    *hdr_out = hdr;
    return (int)pos;
}

size_t ppg_encode_acc_chunk(uint8_t *out, size_t out_cap,
                            uint16_t flags,
                            int64_t start_epoch_us, uint32_t duration_us,
                            uint16_t nominal_hz_x10,
                            const int16_t *ax, const int16_t *ay, const int16_t *az,
                            uint16_t count)
{
    if (!out || !ax || !ay || !az ||
        count == 0 || count > PPG_ACC_MAX_SAMPLES ||
        out_cap < PPG_CHUNK_HDR_SIZE)
        return 0;

    static const char magic[4] = {
        PPG_ACC_MAGIC_0, PPG_ACC_MAGIC_1, PPG_ACC_MAGIC_2, PPG_ACC_MAGIC_3
    };
    write_chunk_hdr(out, magic, PPG_CODEC_DELTA1, flags, start_epoch_us,
                    duration_us, count, nominal_hz_x10);

    size_t pos = PPG_CHUNK_HDR_SIZE;
    if (!encode_acc_channel(out, out_cap, &pos, ax, count)) return 0;
    if (!encode_acc_channel(out, out_cap, &pos, ay, count)) return 0;
    if (!encode_acc_channel(out, out_cap, &pos, az, count)) return 0;
    return pos;
}

int ppg_decode_acc_chunk(const uint8_t *in, size_t in_len,
                         ppg_chunk_hdr_t *hdr_out,
                         int16_t *ax_out, int16_t *ay_out, int16_t *az_out,
                         uint16_t max_samples)
{
    if (!in || in_len < PPG_CHUNK_HDR_SIZE || !hdr_out ||
        !ax_out || !ay_out || !az_out)
        return -1;

    if (in[0] != PPG_ACC_MAGIC_0 || in[1] != PPG_ACC_MAGIC_1 ||
        in[2] != PPG_ACC_MAGIC_2 || in[3] != PPG_ACC_MAGIC_3)
        return -1;

    ppg_chunk_hdr_t hdr;
    read_chunk_hdr(in, &hdr);

    if (hdr.version != PPG_CHUNK_VERSION ||
        hdr.codec != PPG_CODEC_DELTA1 ||
        hdr.sample_count == 0 ||
        hdr.sample_count > PPG_ACC_MAX_SAMPLES ||
        hdr.sample_count > max_samples)
        return -1;

    size_t pos = PPG_CHUNK_HDR_SIZE;
    if (!decode_acc_channel(in, in_len, &pos, ax_out, hdr.sample_count))
        return -1;
    if (!decode_acc_channel(in, in_len, &pos, ay_out, hdr.sample_count))
        return -1;
    if (!decode_acc_channel(in, in_len, &pos, az_out, hdr.sample_count))
        return -1;
    *hdr_out = hdr;
    return (int)pos;
}

/* ── RFC 1952 single-member gzip emitter ───────────────────────────── */

#ifndef PPG_WRITER_HOST
typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    bool     overflow;
} tdefl_sink_t;

static mz_bool tdefl_sink_cb(const void *pBuf, int len, void *pUser)
{
    tdefl_sink_t *s = (tdefl_sink_t *)pUser;
    if (len <= 0) return MZ_TRUE;
    if (s->len + (size_t)len > s->cap) {
        s->overflow = true;
        return MZ_FALSE;
    }
    memcpy(s->buf + s->len, pBuf, (size_t)len);
    s->len += (size_t)len;
    return MZ_TRUE;
}
#endif

static int write_gzip_member(ppg_writer_t *w, const uint8_t *raw, size_t raw_len)
{
    if (!w || !w->f || !raw || raw_len == 0 || raw_len > UINT32_MAX)
        return -1;

    /* RFC 1952 header: ID1 ID2 CM FLG MTIME(4) XFL(4=fastest) OS(255=unknown) */
    static const uint8_t gz_hdr[10] = {
        0x1Fu, 0x8Bu, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x04u, 0xFFu
    };

    size_t deflate_len = 0;
    uint32_t crc = 0;

#ifdef PPG_WRITER_HOST
    crc = (uint32_t)crc32(0L, raw, (uInt)raw_len);
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return -1;
    zs.next_in = (Bytef *)raw;
    zs.avail_in = (uInt)raw_len;
    zs.next_out = (Bytef *)w->comp_buf;
    zs.avail_out = (uInt)PPG_COMP_BUF_CAP;
    int rc = deflate(&zs, Z_FINISH);
    deflate_len = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END)
        return -1;
#else
    crc = esp_rom_crc32_le(0, raw, (uint32_t)raw_len);
    tdefl_sink_t sink = {
        .buf = w->comp_buf,
        .cap = PPG_COMP_BUF_CAP,
        .len = 0,
        .overflow = false,
    };
    /* Raw DEFLATE (no TDEFL_WRITE_ZLIB_HEADER), fast greedy mode. */
    if (tdefl_init(&w->comp, tdefl_sink_cb, &sink,
                   TDEFL_GREEDY_PARSING_FLAG | 4) != TDEFL_STATUS_OKAY)
        return -1;
    if (tdefl_compress_buffer(&w->comp, raw, raw_len, TDEFL_FINISH) != TDEFL_STATUS_DONE ||
        sink.overflow)
        return -1;
    deflate_len = sink.len;
#endif

    uint8_t trailer[8];
    put_u32_le(trailer + 0, crc);
    put_u32_le(trailer + 4, (uint32_t)raw_len);

    if (fwrite(gz_hdr, 1, sizeof(gz_hdr), w->f) != sizeof(gz_hdr) ||
        fwrite(w->comp_buf, 1, deflate_len, w->f) != deflate_len ||
        fwrite(trailer, 1, sizeof(trailer), w->f) != sizeof(trailer))
        return -1;

    return 0;
}

/* ── Streaming writer lifecycle ────────────────────────────────────── */

ppg_writer_t *ppg_writer_create(void)
{
    ppg_writer_t *w = (ppg_writer_t *)ppg_alloc(sizeof(*w));
    if (!w) return NULL;
    w->codec = PPG_CODEC_DELTA2;
    return w;
}

void ppg_writer_destroy(ppg_writer_t *w)
{
    if (!w) return;
    ppg_writer_close(w);
    free(w);
}

int ppg_writer_open(ppg_writer_t *w, const char *path, bool append,
                    uint16_t base_flags, uint16_t nominal_hz_x10)
{
    if (!w || !path || !path[0]) return -1;
    if (w->f) ppg_writer_close(w);

    FILE *f = fopen(path, append ? "ab" : "wb");
    if (!f) return -1;

    w->f = f;
    w->codec = PPG_CODEC_DELTA2;
    w->base_flags = base_flags;
    w->nominal_hz_x10 = nominal_hz_x10 ? nominal_hz_x10 : 1500u;
    w->chunks_written = 0;
    w->count = 0;
    w->chunk_flags = 0;
    w->next_discont = true;
    w->chunk_start_us = 0;
    w->last_batch_end_us = 0;
    w->acc_count = 0;
    w->acc_chunk_flags = 0;
    w->acc_next_discont = true;
    w->acc_chunk_start_us = 0;
    w->acc_last_batch_end_us = 0;
    return 0;
}

static uint32_t compute_chunk_dur_us(int64_t start_us, int64_t end_us,
                                     uint16_t count, uint16_t nominal_hz_x10)
{
    int64_t span = end_us - start_us;
    if (span <= 0) {
        span = ((int64_t)count * 10000000LL) /
               (int64_t)(nominal_hz_x10 ? nominal_hz_x10 : 1500u);
    }
    return (span > 0 && span <= (int64_t)UINT32_MAX)
               ? (uint32_t)span
               : (uint32_t)UINT32_MAX;
}

static int finish_member_io(ppg_writer_t *w, bool do_fsync)
{
    if (fflush(w->f) != 0) return -1;
    if ((do_fsync || (w->chunks_written % 2u) == 0u) &&
        fsync(fileno(w->f)) != 0)
        return -1;
    return 0;
}

static int flush_ppg_chunk(ppg_writer_t *w, bool do_io)
{
    if (w->count == 0) return 0;

    uint32_t dur_us = compute_chunk_dur_us(w->chunk_start_us,
                                           w->last_batch_end_us,
                                           w->count, w->nominal_hz_x10);
    uint16_t flags = (uint16_t)(w->base_flags | w->chunk_flags);
    size_t raw_len = ppg_encode_chunk(w->raw_buf, PPG_RAW_BUF_CAP,
                                      w->codec, flags,
                                      w->chunk_start_us, dur_us,
                                      w->nominal_hz_x10,
                                      w->ch1, w->ch2, w->sflags, w->count);
    if (raw_len == 0) return -1;
    if (write_gzip_member(w, w->raw_buf, raw_len) != 0) return -1;

    w->chunks_written++;
    w->count = 0;
    w->chunk_flags = 0;
    return do_io ? finish_member_io(w, false) : 0;
}

static int flush_acc_chunk(ppg_writer_t *w, bool do_io)
{
    if (w->acc_count == 0) return 0;

    uint32_t dur_us = compute_chunk_dur_us(w->acc_chunk_start_us,
                                           w->acc_last_batch_end_us,
                                           w->acc_count, 100u);
    uint16_t flags = (uint16_t)(w->base_flags | w->acc_chunk_flags);
    size_t raw_len = ppg_encode_acc_chunk(w->raw_buf, PPG_RAW_BUF_CAP,
                                          flags,
                                          w->acc_chunk_start_us, dur_us,
                                          100u,
                                          w->acc_x, w->acc_y, w->acc_z,
                                          w->acc_count);
    if (raw_len == 0) return -1;
    if (write_gzip_member(w, w->raw_buf, raw_len) != 0) return -1;

    w->chunks_written++;
    w->acc_count = 0;
    w->acc_chunk_flags = 0;
    return do_io ? finish_member_io(w, false) : 0;
}

int ppg_writer_flush(ppg_writer_t *w, bool do_fsync)
{
    if (!w || !w->f) return -1;
    if (w->count == 0 && w->acc_count == 0) {
        if (do_fsync) {
            if (fflush(w->f) != 0 || fsync(fileno(w->f)) != 0)
                return -1;
        }
        return 0;
    }

    if (flush_ppg_chunk(w, false) != 0) return -1;
    if (flush_acc_chunk(w, false) != 0) return -1;
    return finish_member_io(w, do_fsync);
}

int ppg_writer_push_batch(ppg_writer_t *w,
                          int64_t batch_start_us, uint32_t batch_duration_us,
                          const uint32_t *ch1, const uint32_t *ch2,
                          const uint8_t *sample_flags, uint16_t count,
                          uint16_t extra_flags)
{
    if (!w || !w->f || !ch1 || !ch2 || !sample_flags) return -1;
    if (count == 0) return 0;

    int64_t dur = (int64_t)batch_duration_us;
    if (dur <= 0) {
        dur = ((int64_t)count * 10000000LL) /
              (int64_t)(w->nominal_hz_x10 ? w->nominal_hz_x10 : 1500u);
    }

    bool has_prev = (w->last_batch_end_us > 0);
    int64_t gap = has_prev ? (batch_start_us - w->last_batch_end_us) : 0;
    bool time_jump = has_prev &&
                     ((gap < -PPG_GAP_THRESHOLD_US) || (gap > PPG_GAP_THRESHOLD_US));
    bool explicit_break = ((extra_flags &
                            (PPG_FLAG_DISCONTINUITY | PPG_FLAG_FIFO_OVERFLOW)) != 0u);
    if (time_jump || explicit_break) {
        if (w->count > 0 && flush_ppg_chunk(w, true) != 0)
            return -1;
        w->next_discont = true;
    }

    uint16_t off = 0;
    while (off < count) {
        uint16_t avail = (uint16_t)(PPG_CHUNK_MAX_SAMPLES - w->count);
        if (avail == 0) {
            if (flush_ppg_chunk(w, true) != 0) return -1;
            avail = PPG_CHUNK_MAX_SAMPLES;
        }
        uint16_t take = (uint16_t)(count - off);
        if (take > avail) take = avail;

        int64_t slice_start_us = batch_start_us + (dur * (int64_t)off) / (int64_t)count;
        int64_t slice_end_us   = batch_start_us + (dur * (int64_t)(off + take)) / (int64_t)count;

        if (w->count == 0) {
            w->chunk_start_us = slice_start_us;
            w->chunk_flags = w->next_discont ? PPG_FLAG_DISCONTINUITY : 0u;
            w->next_discont = false;
        }
        w->chunk_flags |= (uint16_t)(extra_flags & ~PPG_FLAG_DISCONTINUITY);

        memcpy(w->ch1 + w->count, ch1 + off, take * sizeof(uint32_t));
        memcpy(w->ch2 + w->count, ch2 + off, take * sizeof(uint32_t));
        memcpy(w->sflags + w->count, sample_flags + off, take);
        w->count += take;
        w->last_batch_end_us = slice_end_us;
        off += take;

        /* Only apply initial extra_flags to the first slice of this batch. */
        extra_flags &= (uint16_t)~(PPG_FLAG_DISCONTINUITY | PPG_FLAG_FIFO_OVERFLOW);

        if (w->count == PPG_CHUNK_MAX_SAMPLES) {
            if (flush_ppg_chunk(w, true) != 0) return -1;
        }
    }
    return 0;
}

int ppg_writer_push_acc(ppg_writer_t *w,
                        int64_t batch_start_us, uint32_t batch_duration_us,
                        const int16_t *ax, const int16_t *ay, const int16_t *az,
                        uint16_t count, uint16_t extra_flags)
{
    if (!w || !w->f || !ax || !ay || !az) return -1;
    if (count == 0) return 0;

    int64_t dur = (int64_t)batch_duration_us;
    if (dur <= 0) {
        dur = ((int64_t)count * 10000000LL) / 100LL; /* nominal 10 Hz */
    }

    bool has_prev = (w->acc_last_batch_end_us > 0);
    int64_t gap = has_prev ? (batch_start_us - w->acc_last_batch_end_us) : 0;
    bool time_jump = has_prev &&
                     ((gap < -PPG_GAP_THRESHOLD_US) || (gap > PPG_GAP_THRESHOLD_US));
    bool explicit_break = ((extra_flags &
                            (PPG_FLAG_DISCONTINUITY | PPG_FLAG_FIFO_OVERFLOW)) != 0u);
    if (time_jump || explicit_break) {
        if (w->acc_count > 0 && flush_acc_chunk(w, true) != 0)
            return -1;
        w->acc_next_discont = true;
    }

    uint16_t off = 0;
    while (off < count) {
        uint16_t avail = (uint16_t)(PPG_ACC_MAX_SAMPLES - w->acc_count);
        if (avail == 0) {
            if (flush_acc_chunk(w, true) != 0) return -1;
            avail = PPG_ACC_MAX_SAMPLES;
        }
        uint16_t take = (uint16_t)(count - off);
        if (take > avail) take = avail;

        int64_t slice_start_us = batch_start_us + (dur * (int64_t)off) / (int64_t)count;
        int64_t slice_end_us   = batch_start_us + (dur * (int64_t)(off + take)) / (int64_t)count;

        if (w->acc_count == 0) {
            w->acc_chunk_start_us = slice_start_us;
            w->acc_chunk_flags = w->acc_next_discont ? PPG_FLAG_DISCONTINUITY : 0u;
            w->acc_next_discont = false;
        }
        w->acc_chunk_flags |= (uint16_t)(extra_flags & ~PPG_FLAG_DISCONTINUITY);

        memcpy(w->acc_x + w->acc_count, ax + off, take * sizeof(int16_t));
        memcpy(w->acc_y + w->acc_count, ay + off, take * sizeof(int16_t));
        memcpy(w->acc_z + w->acc_count, az + off, take * sizeof(int16_t));
        w->acc_count += take;
        w->acc_last_batch_end_us = slice_end_us;
        off += take;

        extra_flags &= (uint16_t)~(PPG_FLAG_DISCONTINUITY | PPG_FLAG_FIFO_OVERFLOW);

        if (w->acc_count == PPG_ACC_MAX_SAMPLES) {
            if (flush_acc_chunk(w, true) != 0) return -1;
        }
    }
    return 0;
}

int ppg_writer_close(ppg_writer_t *w)
{
    if (!w) return -1;
    if (!w->f) return 0;

    int rc = ppg_writer_flush(w, true);
    if (fclose(w->f) != 0) rc = -1;
    w->f = NULL;
    w->count = 0;
    w->chunk_flags = 0;
    w->next_discont = true;
    w->acc_count = 0;
    w->acc_chunk_flags = 0;
    w->acc_next_discont = true;
    return rc;
}

bool ppg_writer_is_open(const ppg_writer_t *w)
{
    return w && w->f != NULL;
}

uint32_t ppg_writer_chunks_written(const ppg_writer_t *w)
{
    return w ? w->chunks_written : 0u;
}
