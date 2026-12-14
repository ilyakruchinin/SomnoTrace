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
#include "snt4_writer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PPG_WRITER_HOST
#include "esp_heap_caps.h"
#endif

/* Time gap > 1.5 s or backwards jump starts a new discontinuous chunk. */
#define PPG_GAP_THRESHOLD_US 1500000LL

struct ppg_writer {
    snt4_writer_t *w4;
    uint8_t  codec;
    uint16_t base_flags;
    uint16_t nominal_hz_x10;
    uint32_t chunks_written;

    /* Staging buffer for the currently accumulating ppg.raw block */
    uint32_t ch1[PPG_CHUNK_MAX_SAMPLES];
    uint32_t ch2[PPG_CHUNK_MAX_SAMPLES];
    uint8_t  sflags[PPG_CHUNK_MAX_SAMPLES];
    uint16_t count;
    uint16_t chunk_flags;
    bool     next_discont;
    int64_t  chunk_start_us;
    int64_t  last_batch_end_us;

    /* Staging buffer for currently accumulating imu.acc block */
    int16_t  acc_x[PPG_ACC_MAX_SAMPLES];
    int16_t  acc_y[PPG_ACC_MAX_SAMPLES];
    int16_t  acc_z[PPG_ACC_MAX_SAMPLES];
    uint16_t acc_count;
    uint16_t acc_chunk_flags;
    bool     acc_next_discont;
    int64_t  acc_chunk_start_us;
    int64_t  acc_last_batch_end_us;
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

/* ── SNTv4 streaming writer lifecycle ──────────────────────────────── */

static uint16_t map_snt4_block_flags(uint16_t ppg_flags)
{
    uint16_t f = 0;
    if (ppg_flags & PPG_FLAG_DISCONTINUITY)  f |= SNT4_BLOCK_DISCONTINUITY;
    if (ppg_flags & PPG_FLAG_FIFO_OVERFLOW)  f |= SNT4_BLOCK_FIFO_OVERFLOW;
    if (ppg_flags & PPG_FLAG_CLOCK_UNSYNCED) f |= SNT4_BLOCK_CLOCK_UNSYNCED;
    return f;
}

ppg_writer_t *ppg_writer_create(void)
{
    ppg_writer_t *w = (ppg_writer_t *)ppg_alloc(sizeof(*w));
    if (!w) return NULL;
    w->codec = SNT4_ENC_PLANAR_DELTA2_VARINT;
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
    if (w->w4) ppg_writer_close(w);

    snt4_writer_t *w4 = snt4_writer_open(path, append);
    if (!w4) return -1;

    uint16_t hz10 = nominal_hz_x10 ? nominal_hz_x10 : 1500u;
    if (snt4_writer_is_fresh(w4)) {
        const char *src = (base_flags & PPG_FLAG_GEN1_OXY) ? "wellue_gen1" : "wellue_oxyii";
        int64_t p_num = (hz10 == 1500u) ? 20000LL : 10000000LL;
        int64_t p_den = (hz10 == 1500u) ? 3LL : (int64_t)hz10;

        char schema_ppg[420];
        snprintf(schema_ppg, sizeof(schema_ppg),
                 "{\"stream_type\":\"ppg.raw\",\"source\":\"%s\",\"kind\":\"periodic\","
                 "\"period_us\":[%lld,%lld],\"default_encoding\":%u,"
                 "\"channels\":["
                 "{\"name\":\"ir_raw\",\"unit\":\"adc\",\"dtype\":\"u32\",\"scale\":1},"
                 "{\"name\":\"red_raw\",\"unit\":\"adc\",\"dtype\":\"u32\",\"scale\":1},"
                 "{\"name\":\"sample_flags\",\"unit\":\"mask\",\"dtype\":\"u8\",\"encoding\":0}"
                 "]}",
                 src, (long long)p_num, (long long)p_den,
                 (unsigned)SNT4_ENC_PLANAR_DELTA2_VARINT);
        char schema_acc[360];
        snprintf(schema_acc, sizeof(schema_acc),
                 "{\"stream_type\":\"imu.acc\",\"source\":\"%s\",\"kind\":\"periodic\","
                 "\"period_us\":[100000,1],\"default_encoding\":%u,"
                 "\"channels\":["
                 "{\"name\":\"ax\",\"unit\":\"lsb\",\"dtype\":\"i16\",\"scale\":1},"
                 "{\"name\":\"ay\",\"unit\":\"lsb\",\"dtype\":\"i16\",\"scale\":1},"
                 "{\"name\":\"az\",\"unit\":\"lsb\",\"dtype\":\"i16\",\"scale\":1}"
                 "]}",
                 src, (unsigned)SNT4_ENC_PLANAR_DELTA_VARINT);
        if (snt4_writer_write_schema(w4, 1u, 0u, schema_ppg) != 0 ||
            snt4_writer_write_schema(w4, 2u, 0u, schema_acc) != 0) {
            snt4_writer_close(w4);
            return -1;
        }
    }

    w->w4 = w4;
    w->codec = SNT4_ENC_PLANAR_DELTA2_VARINT;
    w->base_flags = base_flags;
    w->nominal_hz_x10 = hz10;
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

static int flush_ppg_chunk(ppg_writer_t *w, bool do_io)
{
    if (w->count == 0) return 0;

    static const snt4_channel_desc_t k_ppg_chs[3] = {
        { .name = "ir_raw",       .dtype = SNT4_DTYPE_U32, .encoding_override = -1 },
        { .name = "red_raw",      .dtype = SNT4_DTYPE_U32, .encoding_override = -1 },
        { .name = "sample_flags", .dtype = SNT4_DTYPE_U8,  .encoding_override = SNT4_ENC_RAW },
    };
    const void *ptrs[3] = { w->ch1, w->ch2, w->sflags };
    uint32_t dur_us = compute_chunk_dur_us(w->chunk_start_us,
                                           w->last_batch_end_us,
                                           w->count, w->nominal_hz_x10);
    uint16_t bflags = map_snt4_block_flags((uint16_t)(w->base_flags | w->chunk_flags));
    if (snt4_writer_write_block(w->w4, 1u, w->chunk_start_us, (uint64_t)dur_us,
                                w->count, bflags, w->codec, k_ppg_chs, ptrs, 3) != 0)
        return -1;

    w->chunks_written++;
    w->count = 0;
    w->chunk_flags = 0;
    /* Let snt4_writer_write_block() batch blocks up to SNT4_FLUSH_TARGET_BYTES (~24 KB,
     * ~25-30 s of PPG+IMU); fsync once whenever a batched member flushes. */
    if (do_io && snt4_writer_staged_len(w->w4) == 0u) {
        if (snt4_writer_flush(w->w4, true) != 0)
            return -1;
    }
    return 0;
}

static int flush_acc_chunk(ppg_writer_t *w, bool do_io)
{
    if (w->acc_count == 0) return 0;

    static const snt4_channel_desc_t k_acc_chs[3] = {
        { .name = "ax", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "ay", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "az", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    };
    const void *ptrs[3] = { w->acc_x, w->acc_y, w->acc_z };
    uint32_t dur_us = compute_chunk_dur_us(w->acc_chunk_start_us,
                                           w->acc_last_batch_end_us,
                                           w->acc_count, 100u);
    uint16_t bflags = map_snt4_block_flags((uint16_t)(w->base_flags | w->acc_chunk_flags));
    if (snt4_writer_write_block(w->w4, 2u, w->acc_chunk_start_us, (uint64_t)dur_us,
                                w->acc_count, bflags, SNT4_ENC_PLANAR_DELTA_VARINT,
                                k_acc_chs, ptrs, 3) != 0)
        return -1;

    w->chunks_written++;
    w->acc_count = 0;
    w->acc_chunk_flags = 0;
    if (do_io && snt4_writer_staged_len(w->w4) == 0u) {
        if (snt4_writer_flush(w->w4, true) != 0)
            return -1;
    }
    return 0;
}

int ppg_writer_flush(ppg_writer_t *w, bool do_fsync)
{
    if (!w || !w->w4) return -1;
    if (flush_ppg_chunk(w, false) != 0) return -1;
    if (flush_acc_chunk(w, false) != 0) return -1;
    return snt4_writer_flush(w->w4, do_fsync);
}

int ppg_writer_push_batch(ppg_writer_t *w,
                          int64_t batch_start_us, uint32_t batch_duration_us,
                          const uint32_t *ch1, const uint32_t *ch2,
                          const uint8_t *sample_flags, uint16_t count,
                          uint16_t extra_flags)
{
    if (!w || !w->w4 || !ch1 || !ch2 || !sample_flags) return -1;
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
    if (!w || !w->w4 || !ax || !ay || !az) return -1;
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
    if (!w->w4) return 0;

    int rc = ppg_writer_flush(w, true);
    if (snt4_writer_close(w->w4) != 0) rc = -1;
    w->w4 = NULL;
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
    return w && w->w4 != NULL;
}

uint32_t ppg_writer_chunks_written(const ppg_writer_t *w)
{
    return w ? w->chunks_written : 0u;
}
