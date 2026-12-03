/*
 * SomnoTrace - SNTv4 lossless planar block encodings (raw, delta, shuffle, delta2)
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

#include "snt4_codec.h"

#include <string.h>

size_t snt4_dtype_size(snt4_dtype_t dt)
{
    switch (dt) {
    case SNT4_DTYPE_I8:
    case SNT4_DTYPE_U8:  return 1;
    case SNT4_DTYPE_I16:
    case SNT4_DTYPE_U16: return 2;
    case SNT4_DTYPE_I32:
    case SNT4_DTYPE_U32:
    case SNT4_DTYPE_F32: return 4;
    case SNT4_DTYPE_I64:
    case SNT4_DTYPE_U64: return 8;
    default:             return 0;
    }
}

const char *snt4_dtype_name(snt4_dtype_t dt)
{
    switch (dt) {
    case SNT4_DTYPE_I8:  return "i8";
    case SNT4_DTYPE_U8:  return "u8";
    case SNT4_DTYPE_I16: return "i16";
    case SNT4_DTYPE_U16: return "u16";
    case SNT4_DTYPE_I32: return "i32";
    case SNT4_DTYPE_U32: return "u32";
    case SNT4_DTYPE_I64: return "i64";
    case SNT4_DTYPE_U64: return "u64";
    case SNT4_DTYPE_F32: return "f32";
    default:             return NULL;
    }
}

bool snt4_dtype_from_name(const char *name, snt4_dtype_t *out)
{
    if (!name || !out) return false;
    static const struct { const char *name; snt4_dtype_t dt; } k_map[] = {
        { "i8",  SNT4_DTYPE_I8  },
        { "u8",  SNT4_DTYPE_U8  },
        { "i16", SNT4_DTYPE_I16 },
        { "u16", SNT4_DTYPE_U16 },
        { "i32", SNT4_DTYPE_I32 },
        { "u32", SNT4_DTYPE_U32 },
        { "i64", SNT4_DTYPE_I64 },
        { "u64", SNT4_DTYPE_U64 },
        { "f32", SNT4_DTYPE_F32 },
    };
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
        if (strcmp(name, k_map[i].name) == 0) {
            *out = k_map[i].dt;
            return true;
        }
    }
    return false;
}

void snt4_write_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

void snt4_write_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void snt4_write_u64_le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
}

void snt4_write_i64_le(uint8_t *p, int64_t v)
{
    snt4_write_u64_le(p, (uint64_t)v);
}

uint16_t snt4_read_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

uint32_t snt4_read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint64_t snt4_read_u64_le(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= ((uint64_t)p[i]) << (8 * i);
    return v;
}

int64_t snt4_read_i64_le(const uint8_t *p)
{
    return (int64_t)snt4_read_u64_le(p);
}

static uint64_t read_elem_le(const uint8_t *p, size_t wbytes)
{
    uint64_t v = 0;
    for (size_t b = 0; b < wbytes; b++)
        v |= ((uint64_t)p[b]) << (8u * b);
    return v;
}

static void write_elem_le(uint8_t *p, size_t wbytes, uint64_t v)
{
    for (size_t b = 0; b < wbytes; b++)
        p[b] = (uint8_t)((v >> (8u * b)) & 0xFFu);
}

static uint64_t width_mask(size_t wbytes)
{
    if (wbytes == 8) return ~0ULL;
    return (1ULL << (wbytes * 8u)) - 1ULL;
}

static size_t write_leb128(uint8_t *out, size_t cap, size_t pos, uint64_t v)
{
    do {
        if (pos >= cap) return 0;
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v != 0) byte |= 0x80u;
        out[pos++] = byte;
    } while (v != 0);
    return pos;
}

static int read_leb128(const uint8_t *in, size_t len, size_t *pos, size_t max_bytes, uint64_t *out)
{
    uint64_t res = 0;
    unsigned shift = 0;
    size_t p = *pos;
    for (size_t n = 0; n < max_bytes; n++) {
        if (p >= len) return -1;
        uint8_t byte = in[p++];
        res |= ((uint64_t)(byte & 0x7Fu)) << shift;
        if ((byte & 0x80u) == 0) {
            *pos = p;
            *out = res;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static uint64_t zigzag_encode_w(uint64_t d, size_t wbytes)
{
    uint64_t mask = width_mask(wbytes);
    uint64_t sbit = 1ULL << (wbytes * 8u - 1u);
    d &= mask;
    return ((d << 1) ^ ((d & sbit) ? mask : 0ULL)) & mask;
}

static uint64_t zigzag_decode_w(uint64_t zz, size_t wbytes)
{
    uint64_t mask = width_mask(wbytes);
    zz &= mask;
    return ((zz >> 1) ^ ((zz & 1ULL) ? mask : 0ULL)) & mask;
}

static size_t max_varint_bytes(size_t wbytes)
{
    switch (wbytes) {
    case 1: return 2;
    case 2: return 3;
    case 4: return 5;
    case 8: return 10;
    default: return 0;
    }
}

size_t snt4_plane_max_bytes(uint8_t enc, snt4_dtype_t dt, uint32_t n_samples)
{
    size_t w = snt4_dtype_size(dt);
    if (w == 0) return 0;
    if (n_samples == 0) return 0;
    if (enc == SNT4_ENC_RAW || enc == SNT4_ENC_PLANAR_DELTA_SHUFFLE)
        return w * (size_t)n_samples;
    if (enc == SNT4_ENC_PLANAR_DELTA_VARINT || enc == SNT4_ENC_PLANAR_DELTA2_VARINT)
        return w + max_varint_bytes(w) * (size_t)(n_samples - 1u);
    return 0;
}

size_t snt4_encode_plane(uint8_t *out, size_t out_cap,
                         uint8_t enc, snt4_dtype_t dt,
                         const void *samples, uint32_t n_samples)
{
    size_t w = snt4_dtype_size(dt);
    if (w == 0 || !out) return 0;
    if (n_samples == 0) return 0;
    if (!samples) return 0;
    if (dt == SNT4_DTYPE_F32 && enc != SNT4_ENC_RAW) return 0;

    const uint8_t *src = (const uint8_t *)samples;

    if (enc == SNT4_ENC_RAW) {
        size_t need = w * (size_t)n_samples;
        if (out_cap < need) return 0;
        memcpy(out, src, need);
        return need;
    }

    if (enc == SNT4_ENC_PLANAR_DELTA_SHUFFLE) {
        size_t need = w * (size_t)n_samples;
        if (out_cap < need) return 0;
        uint64_t mask = width_mask(w);
        uint64_t prev = read_elem_le(src, w) & mask;
        write_elem_le(out, w, prev);
        size_t n_rem = (size_t)n_samples - 1u;
        for (size_t i = 1; i < (size_t)n_samples; i++) {
            uint64_t x = read_elem_le(src + i * w, w) & mask;
            uint64_t zz = zigzag_encode_w((x - prev) & mask, w);
            for (size_t b = 0; b < w; b++)
                out[w + b * n_rem + (i - 1u)] = (uint8_t)((zz >> (8u * b)) & 0xFFu);
            prev = x;
        }
        return need;
    }

    if (enc == SNT4_ENC_PLANAR_DELTA_VARINT || enc == SNT4_ENC_PLANAR_DELTA2_VARINT) {
        if (out_cap < w) return 0;
        uint64_t mask = width_mask(w);
        uint64_t prev = read_elem_le(src, w) & mask;
        write_elem_le(out, w, prev);
        size_t pos = w;
        uint64_t prev_d1 = 0;
        for (uint32_t i = 1; i < n_samples; i++) {
            uint64_t x = read_elem_le(src + (size_t)i * w, w) & mask;
            uint64_t d1 = (x - prev) & mask;
            uint64_t val = (enc == SNT4_ENC_PLANAR_DELTA2_VARINT && i >= 2u)
                         ? ((d1 - prev_d1) & mask)
                         : d1;
            prev_d1 = d1;
            prev = x;
            pos = write_leb128(out, out_cap, pos, zigzag_encode_w(val, w));
            if (pos == 0) return 0;
        }
        return pos;
    }

    return 0;
}

int snt4_decode_plane(const uint8_t *in, size_t in_len, size_t *consumed_out,
                      uint8_t enc, snt4_dtype_t dt,
                      void *samples_out, uint32_t n_samples)
{
    size_t w = snt4_dtype_size(dt);
    if (w == 0 || !in || !consumed_out) return -1;
    if (n_samples == 0) {
        *consumed_out = 0;
        return 0;
    }
    if (dt == SNT4_DTYPE_F32 && enc != SNT4_ENC_RAW) return -1;

    uint8_t *dst = (uint8_t *)samples_out;

    if (enc == SNT4_ENC_RAW) {
        size_t need = w * (size_t)n_samples;
        if (in_len < need) return -1;
        if (dst) memcpy(dst, in, need);
        *consumed_out = need;
        return 0;
    }

    if (enc == SNT4_ENC_PLANAR_DELTA_SHUFFLE) {
        size_t need = w * (size_t)n_samples;
        if (in_len < need) return -1;
        uint64_t mask = width_mask(w);
        uint64_t prev = read_elem_le(in, w) & mask;
        if (dst) write_elem_le(dst, w, prev);
        size_t n_rem = (size_t)n_samples - 1u;
        for (size_t i = 1; i < (size_t)n_samples; i++) {
            uint64_t zz = 0;
            for (size_t b = 0; b < w; b++)
                zz |= ((uint64_t)in[w + b * n_rem + (i - 1u)]) << (8u * b);
            uint64_t d = zigzag_decode_w(zz, w);
            prev = (prev + d) & mask;
            if (dst) write_elem_le(dst + i * w, w, prev);
        }
        *consumed_out = need;
        return 0;
    }

    if (enc == SNT4_ENC_PLANAR_DELTA_VARINT || enc == SNT4_ENC_PLANAR_DELTA2_VARINT) {
        if (in_len < w) return -1;
        uint64_t mask = width_mask(w);
        size_t vmax = max_varint_bytes(w);
        uint64_t prev = read_elem_le(in, w) & mask;
        if (dst) write_elem_le(dst, w, prev);
        size_t pos = w;
        uint64_t prev_d1 = 0;
        for (uint32_t i = 1; i < n_samples; i++) {
            uint64_t zz = 0;
            if (read_leb128(in, in_len, &pos, vmax, &zz) != 0)
                return -1;
            uint64_t d = zigzag_decode_w(zz, w);
            uint64_t d1 = (enc == SNT4_ENC_PLANAR_DELTA2_VARINT && i >= 2u)
                        ? ((prev_d1 + d) & mask)
                        : d;
            prev_d1 = d1;
            prev = (prev + d1) & mask;
            if (dst) write_elem_le(dst + (size_t)i * w, w, prev);
        }
        *consumed_out = pos;
        return 0;
    }

    return -1;
}

size_t snt4_encode_block_payload(uint8_t *out, size_t out_cap,
                                 int64_t start_epoch_us, uint64_t duration_us,
                                 uint32_t n_samples, uint16_t block_flags,
                                 uint8_t default_enc,
                                 const snt4_channel_desc_t *channels,
                                 const void *const *ch_ptrs, int n_channels)
{
    if (!out || out_cap < SNT4_DATA_HDR_SIZE || !channels || !ch_ptrs || n_channels <= 0)
        return 0;

    snt4_write_i64_le(out + 0, start_epoch_us);
    snt4_write_u64_le(out + 8, duration_us);
    snt4_write_u32_le(out + 16, n_samples);
    snt4_write_u16_le(out + 20, block_flags);
    out[22] = default_enc;
    out[23] = 0u;

    size_t pos = SNT4_DATA_HDR_SIZE;
    for (int c = 0; c < n_channels; c++) {
        uint8_t ch_enc = channels[c].encoding_override >= 0
                       ? (uint8_t)channels[c].encoding_override
                       : default_enc;
        size_t written = snt4_encode_plane(out + pos, out_cap - pos,
                                           ch_enc, channels[c].dtype,
                                           ch_ptrs[c], n_samples);
        if (written == 0 && n_samples > 0) return 0;
        pos += written;
    }
    return pos;
}

int snt4_decode_block_header(const uint8_t *payload, size_t payload_len,
                             snt4_data_block_hdr_t *hdr_out)
{
    if (!payload || payload_len < SNT4_DATA_HDR_SIZE || !hdr_out) return -1;
    hdr_out->start_epoch_us = snt4_read_i64_le(payload + 0);
    hdr_out->duration_us    = snt4_read_u64_le(payload + 8);
    hdr_out->n_samples      = snt4_read_u32_le(payload + 16);
    hdr_out->block_flags    = snt4_read_u16_le(payload + 20);
    hdr_out->encoding       = payload[22];
    hdr_out->reserved       = payload[23];
    return 0;
}

int snt4_decode_block_payload(const uint8_t *payload, size_t payload_len,
                              snt4_data_block_hdr_t *hdr_out,
                              const snt4_channel_desc_t *channels,
                              void **out_ptrs, int n_channels)
{
    if (!channels || n_channels <= 0) return -1;
    snt4_data_block_hdr_t hdr;
    if (snt4_decode_block_header(payload, payload_len, &hdr) != 0) return -1;
    if (hdr_out) *hdr_out = hdr;

    size_t pos = SNT4_DATA_HDR_SIZE;
    for (int c = 0; c < n_channels; c++) {
        uint8_t ch_enc = channels[c].encoding_override >= 0
                       ? (uint8_t)channels[c].encoding_override
                       : hdr.encoding;
        size_t consumed = 0;
        void *dst = out_ptrs ? out_ptrs[c] : NULL;
        if (snt4_decode_plane(payload + pos, payload_len - pos, &consumed,
                              ch_enc, channels[c].dtype,
                              dst, hdr.n_samples) != 0)
            return -1;
        pos += consumed;
    }
    return (pos == payload_len) ? 0 : -1;
}
