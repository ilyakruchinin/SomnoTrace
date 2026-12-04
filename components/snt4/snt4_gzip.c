/*
 * SomnoTrace - SNTv4 mutex-guarded RFC 1952 concatenated gzip transport & recovery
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

#include "snt4_gzip.h"
#include "snt4_codec.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef SNT4_HOST
#include <zlib.h>
#else
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "miniz.h"
#endif

static void *snt4_alloc(size_t sz)
{
#ifdef SNT4_HOST
    return calloc(1, sz);
#else
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(1, sz);
#endif
}

static uint32_t snt4_crc32(uint32_t crc, const uint8_t *buf, size_t len)
{
#ifdef SNT4_HOST
    return (uint32_t)crc32((uLong)crc, buf, (uInt)len);
#else
    return esp_rom_crc32_le(crc, buf, (uint32_t)len);
#endif
}

/* ── Shared mutex-guarded compressor ──────────────────────────────── */

#ifndef SNT4_HOST
static StaticSemaphore_t s_comp_mutex_buf;
static SemaphoreHandle_t s_comp_mutex = NULL;
static portMUX_TYPE s_comp_init_mux = portMUX_INITIALIZER_UNLOCKED;
static tdefl_compressor *s_tdefl = NULL;

static void comp_lock(void)
{
    if (!s_comp_mutex) {
        taskENTER_CRITICAL(&s_comp_init_mux);
        if (!s_comp_mutex) s_comp_mutex = xSemaphoreCreateMutexStatic(&s_comp_mutex_buf);
        taskEXIT_CRITICAL(&s_comp_init_mux);
    }
    if (s_comp_mutex) xSemaphoreTake(s_comp_mutex, portMAX_DELAY);
}

static void comp_unlock(void)
{
    if (s_comp_mutex) xSemaphoreGive(s_comp_mutex);
}

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    bool     overflow;
} tdefl_sink_t;

static mz_bool snt4_tdefl_sink(const void *pBuf, int len, void *pUser)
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

static uint8_t *s_shared_comp_buf = NULL;
static size_t s_shared_comp_cap = 0;

static bool compress_member_unlocked(const uint8_t *raw, size_t raw_len,
                                     uint8_t *out, size_t out_cap, size_t *out_len)
{
    static const uint8_t gz_hdr[10] = {
        0x1Fu, 0x8Bu, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x04u, 0xFFu
    };
    if (!raw || raw_len == 0 || raw_len > UINT32_MAX || !out || out_cap < 24u || !out_len)
        return false;

    memcpy(out, gz_hdr, 10);
    size_t max_deflate = out_cap - 18u;
    size_t defl_len = 0;

#ifdef SNT4_HOST
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
    zs.next_in = (Bytef *)raw;
    zs.avail_in = (uInt)raw_len;
    zs.next_out = (Bytef *)(out + 10);
    zs.avail_out = (uInt)max_deflate;
    int rc = deflate(&zs, Z_FINISH);
    defl_len = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END)
        return false;
#else
    if (!s_tdefl) {
        s_tdefl = (tdefl_compressor *)snt4_alloc(sizeof(tdefl_compressor));
        if (!s_tdefl) return false;
    }
    tdefl_sink_t sink = {
        .buf = out + 10,
        .cap = max_deflate,
        .len = 0,
        .overflow = false,
    };
    if (tdefl_init(s_tdefl, snt4_tdefl_sink, &sink,
                   TDEFL_GREEDY_PARSING_FLAG | 4) != TDEFL_STATUS_OKAY)
        return false;
    if (tdefl_compress_buffer(s_tdefl, raw, raw_len, TDEFL_FINISH) != TDEFL_STATUS_DONE ||
        sink.overflow)
        return false;
    defl_len = sink.len;
#endif

    uint32_t crc = snt4_crc32(0u, raw, raw_len);
    uint8_t *trailer = out + 10u + defl_len;
    snt4_write_u32_le(trailer + 0, crc);
    snt4_write_u32_le(trailer + 4, (uint32_t)raw_len);
    *out_len = 18u + defl_len;
    return true;
}

bool snt4_gzip_compress_member(const uint8_t *raw, size_t raw_len,
                               uint8_t *out, size_t out_cap, size_t *out_len)
{
#ifndef SNT4_HOST
    comp_lock();
#endif
    bool ok = compress_member_unlocked(raw, raw_len, out, out_cap, out_len);
#ifndef SNT4_HOST
    comp_unlock();
#endif
    return ok;
}

bool snt4_gzip_write_member(FILE *f, const uint8_t *raw, size_t raw_len)
{
    if (!f || !raw || raw_len == 0) return false;
    /* Worst-case deflate stored blocks add 5 bytes per 65 KB + 18-byte gz framing. */
    size_t need_cap = raw_len + (raw_len >> 12) + 256u;

#ifndef SNT4_HOST
    comp_lock();
#endif
    if (need_cap > s_shared_comp_cap) {
        size_t new_cap = (need_cap < 32768u) ? 32768u : need_cap;
        uint8_t *nb = (uint8_t *)snt4_alloc(new_cap);
        if (!nb) {
#ifndef SNT4_HOST
            comp_unlock();
#endif
            return false;
        }
        free(s_shared_comp_buf);
        s_shared_comp_buf = nb;
        s_shared_comp_cap = new_cap;
    }

    size_t comp_len = 0;
    bool ok = compress_member_unlocked(raw, raw_len, s_shared_comp_buf, s_shared_comp_cap, &comp_len);
    if (ok && fwrite(s_shared_comp_buf, 1, comp_len, f) != comp_len)
        ok = false;
#ifndef SNT4_HOST
    comp_unlock();
#endif
    return ok;
}

/* ── Streaming RFC 1952 concatenated gunzip reader ────────────────── */

#define GZ_IN_BUF_CAP 4096u
#define GZ_DICT_SIZE  32768u

typedef enum {
    GZ_ST_HDR = 0,
    GZ_ST_INFLATE,
    GZ_ST_TRAILER,
    GZ_ST_EOF,
    GZ_ST_ERR,
} gz_state_t;

struct snt4_gz_stream {
    FILE       *f;
    gz_state_t  st;
    bool        had_error;

    uint8_t     in_buf[GZ_IN_BUF_CAP];
    size_t      in_pos;
    size_t      in_len;
    uint8_t     pb_buf[8];
    size_t      pb_pos;
    size_t      pb_len;
    bool        file_eof;
    uint64_t    in_file_pos;      /* total bytes read from file into in_buf */
    uint64_t    last_good_offset; /* end of last CRC+ISIZE verified member  */

    uint8_t    *dict;             /* 32 KB circular ring / output buffer */
    size_t      dict_write;       /* write cursor in [0, GZ_DICT_SIZE)   */
    size_t      dict_read;        /* unread bytes start cursor           */
    size_t      dict_avail;       /* unread decompressed bytes ready     */

    uint32_t    member_crc;
    uint32_t    member_isize;

#ifdef SNT4_HOST
    z_stream    zs;
    bool        zs_init;
#else
    tinfl_decompressor inf;
#endif
};

static uint64_t gz_cursor(const snt4_gz_stream_t *gz)
{
    return gz->in_file_pos
         - (uint64_t)(gz->in_len - gz->in_pos)
         - (uint64_t)(gz->pb_len - gz->pb_pos);
}

#ifndef SNT4_HOST
static void gz_reclaim_bitbuf_bytes(snt4_gz_stream_t *gz, uint64_t bit_buf, uint32_t num_bits)
{
    uint32_t pad_bits = num_bits & 7u;
    uint32_t extra = num_bits >> 3;
    if (extra > sizeof(gz->pb_buf)) extra = sizeof(gz->pb_buf);
    uint64_t rem = bit_buf >> pad_bits;
    gz->pb_pos = 0;
    gz->pb_len = 0;
    for (uint32_t i = 0; i < extra; i++) {
        gz->pb_buf[gz->pb_len++] = (uint8_t)((rem >> (8u * i)) & 0xFFu);
    }
}
#endif

static bool gz_fill(snt4_gz_stream_t *gz)
{
    if (gz->in_pos < gz->in_len) return true;
    if (gz->file_eof) return false;
    gz->in_pos = 0;
    gz->in_len = fread(gz->in_buf, 1, sizeof(gz->in_buf), gz->f);
    if (gz->in_len == 0) {
        if (ferror(gz->f)) gz->had_error = true;
        gz->file_eof = true;
        return false;
    }
    gz->in_file_pos += (uint64_t)gz->in_len;
    return true;
}

static int gz_read_byte(snt4_gz_stream_t *gz, uint8_t *b)
{
    if (gz->pb_pos < gz->pb_len) {
        *b = gz->pb_buf[gz->pb_pos++];
        return 1;
    }
    if (!gz_fill(gz)) return gz->had_error ? -1 : 0; /* 0 = EOF */
    *b = gz->in_buf[gz->in_pos++];
    return 1;
}

static bool gz_read_exact(snt4_gz_stream_t *gz, uint8_t *dst, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (gz_read_byte(gz, dst + i) != 1) return false;
    }
    return true;
}

static bool gz_skip_cstring(snt4_gz_stream_t *gz)
{
    uint8_t b = 1;
    while (b != 0) {
        if (gz_read_byte(gz, &b) != 1) return false;
    }
    return true;
}

static int gz_parse_member_header(snt4_gz_stream_t *gz)
{
    uint8_t hdr[10];
    int first = gz_read_byte(gz, &hdr[0]);
    if (first == 0) return 0; /* clean EOF at member boundary */
    if (first < 0) return -1;
    if (!gz_read_exact(gz, hdr + 1, 9)) return -1;

    if (hdr[0] != 0x1Fu || hdr[1] != 0x8Bu || hdr[2] != 0x08u || (hdr[3] & 0xE0u) != 0)
        return -1;

    uint8_t flg = hdr[3];
    if (flg & 0x04u) { /* FEXTRA */
        uint8_t xlen_b[2];
        if (!gz_read_exact(gz, xlen_b, 2)) return -1;
        uint16_t xlen = snt4_read_u16_le(xlen_b);
        for (uint16_t i = 0; i < xlen; i++) {
            uint8_t dummy;
            if (gz_read_byte(gz, &dummy) != 1) return -1;
        }
    }
    if ((flg & 0x08u) && !gz_skip_cstring(gz)) return -1; /* FNAME */
    if ((flg & 0x10u) && !gz_skip_cstring(gz)) return -1; /* FCOMMENT */
    if (flg & 0x02u) { /* FHCRC */
        uint8_t hcrc[2];
        if (!gz_read_exact(gz, hcrc, 2)) return -1;
    }

    gz->member_crc = 0;
    gz->member_isize = 0;
    gz->dict_write = 0;
    gz->dict_read = 0;
    gz->dict_avail = 0;

#ifdef SNT4_HOST
    if (gz->zs_init) inflateEnd(&gz->zs);
    memset(&gz->zs, 0, sizeof(gz->zs));
    if (inflateInit2(&gz->zs, -15) != Z_OK) return -1;
    gz->zs_init = true;
#else
    tinfl_init(&gz->inf);
#endif
    return 1;
}

snt4_gz_stream_t *snt4_gz_open(const char *path)
{
    if (!path || !path[0]) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    snt4_gz_stream_t *gz = (snt4_gz_stream_t *)snt4_alloc(sizeof(*gz));
    if (!gz) { fclose(f); return NULL; }
    gz->dict = (uint8_t *)snt4_alloc(GZ_DICT_SIZE);
    if (!gz->dict) { fclose(f); free(gz); return NULL; }
    gz->f = f;
    gz->st = GZ_ST_HDR;
    return gz;
}

static int gz_step(snt4_gz_stream_t *gz)
{
    if (gz->st == GZ_ST_HDR) {
        int r = gz_parse_member_header(gz);
        if (r == 0) { gz->st = GZ_ST_EOF; return 0; }
        if (r < 0)  { gz->st = GZ_ST_ERR; gz->had_error = true; return -1; }
        gz->st = GZ_ST_INFLATE;
    }

    if (gz->st == GZ_ST_INFLATE) {
        if (gz->dict_avail > 0) return 1;
        if (gz->in_pos >= gz->in_len && !gz->file_eof) {
            gz_fill(gz);
            if (gz->had_error) {
                gz->st = GZ_ST_ERR;
                return -1;
            }
        }
        size_t in_avail = gz->in_len - gz->in_pos;
        size_t space = GZ_DICT_SIZE - gz->dict_write;

#ifdef SNT4_HOST
        gz->zs.next_in = (Bytef *)(gz->in_buf + gz->in_pos);
        gz->zs.avail_in = (uInt)in_avail;
        gz->zs.next_out = (Bytef *)(gz->dict + gz->dict_write);
        gz->zs.avail_out = (uInt)space;
        int zrc = inflate(&gz->zs, Z_NO_FLUSH);
        size_t in_used = in_avail - (size_t)gz->zs.avail_in;
        size_t out_prod = space - (size_t)gz->zs.avail_out;
        gz->in_pos += in_used;
        if (out_prod > 0) {
            gz->member_crc = snt4_crc32(gz->member_crc, gz->dict + gz->dict_write, out_prod);
            gz->member_isize += (uint32_t)out_prod;
            gz->dict_read = gz->dict_write;
            gz->dict_avail = out_prod;
            gz->dict_write = (gz->dict_write + out_prod) & (GZ_DICT_SIZE - 1u);
        }
        if (zrc == Z_STREAM_END) {
            gz->st = GZ_ST_TRAILER;
            return 1;
        }
        if ((zrc != Z_OK && zrc != Z_BUF_ERROR) ||
            (in_avail == 0 && out_prod == 0)) {
            gz->st = GZ_ST_ERR;
            gz->had_error = true;
            return -1;
        }
        return 1;
#else
        size_t in_bytes = in_avail;
        size_t out_bytes = space;
        uint32_t flags = gz->file_eof ? 0u : TINFL_FLAG_HAS_MORE_INPUT;
        tinfl_status status = tinfl_decompress(
            &gz->inf,
            (const mz_uint8 *)(gz->in_buf + gz->in_pos), &in_bytes,
            (mz_uint8 *)gz->dict, (mz_uint8 *)(gz->dict + gz->dict_write),
            &out_bytes, flags);
        gz->in_pos += in_bytes;
        if (out_bytes > 0) {
            gz->member_crc = snt4_crc32(gz->member_crc, gz->dict + gz->dict_write, out_bytes);
            gz->member_isize += (uint32_t)out_bytes;
            gz->dict_read = gz->dict_write;
            gz->dict_avail = out_bytes;
            gz->dict_write = (gz->dict_write + out_bytes) & (GZ_DICT_SIZE - 1u);
        }
        if (status == TINFL_STATUS_DONE) {
            /* tinfl prefetches lookahead bytes into m_bit_buf; restore whole
             * unconsumed bytes so GZ_ST_TRAILER reads the 8-byte gzip footer. */
            gz_reclaim_bitbuf_bytes(gz, (uint64_t)gz->inf.m_bit_buf,
                                    (uint32_t)gz->inf.m_num_bits);
            gz->st = GZ_ST_TRAILER;
            return 1;
        }
        if (status < 0 ||
            (status == TINFL_STATUS_NEEDS_MORE_INPUT &&
             in_bytes == 0 && out_bytes == 0 && gz->file_eof)) {
            gz->st = GZ_ST_ERR;
            gz->had_error = true;
            return -1;
        }
        return 1;
#endif
    }

    if (gz->st == GZ_ST_TRAILER) {
        if (gz->dict_avail > 0) return 1;
        uint8_t tr[8];
        if (!gz_read_exact(gz, tr, 8)) {
            gz->st = GZ_ST_ERR;
            gz->had_error = true;
            return -1;
        }
        uint32_t exp_crc   = snt4_read_u32_le(tr + 0);
        uint32_t exp_isize = snt4_read_u32_le(tr + 4);
        if (exp_crc != gz->member_crc || exp_isize != gz->member_isize) {
            gz->st = GZ_ST_ERR;
            gz->had_error = true;
            return -1;
        }
        gz->last_good_offset = gz_cursor(gz);
        gz->st = GZ_ST_HDR;
        return 1;
    }

    if (gz->st == GZ_ST_EOF) return 0;
    return -1;
}

int snt4_gz_read(snt4_gz_stream_t *gz, void *buf, size_t len)
{
    if (!gz || (!buf && len > 0)) return -1;
    if (len == 0) return 0;

    uint8_t *dst = (uint8_t *)buf;
    size_t total = 0;

    while (total < len) {
        if (gz->dict_avail > 0) {
            size_t take = len - total;
            if (take > gz->dict_avail) take = gz->dict_avail;
            memcpy(dst + total, gz->dict + gz->dict_read, take);
            gz->dict_read += take;
            gz->dict_avail -= take;
            total += take;
            continue;
        }
        int step = gz_step(gz);
        if (step < 0) return (total > 0) ? (int)total : -1;
        if (step == 0) break;
    }
    return (int)total;
}

bool snt4_gz_had_error(const snt4_gz_stream_t *gz)
{
    return !gz || gz->had_error;
}

void snt4_gz_close(snt4_gz_stream_t *gz)
{
    if (!gz) return;
#ifdef SNT4_HOST
    if (gz->zs_init) inflateEnd(&gz->zs);
#endif
    if (gz->f) fclose(gz->f);
    free(gz->dict);
    free(gz);
}

int snt4_truncate_torn_tail(const char *path, uint64_t *bytes_trimmed_out)
{
    if (bytes_trimmed_out) *bytes_trimmed_out = 0;
    if (!path || !path[0]) return -1;

    snt4_gz_stream_t *gz = snt4_gz_open(path);
    if (!gz) return -1;

    uint64_t good_off = 0;
    bool err = false;
    for (;;) {
        gz->dict_avail = 0;
        int s = gz_step(gz);
        good_off = gz->last_good_offset;
        if (s == 0) break;
        if (s < 0) { err = true; break; }
    }
    fseek(gz->f, 0, SEEK_END);
    long file_len = ftell(gz->f);
    snt4_gz_close(gz);

    if (file_len < 0) return -1;
    if (!err && (uint64_t)file_len == good_off) return 0;

    if ((uint64_t)file_len > good_off) {
        if (truncate(path, (off_t)good_off) != 0)
            return -1;
        if (bytes_trimmed_out)
            *bytes_trimmed_out = (uint64_t)file_len - good_off;
        return 0;
    }
    return err ? -1 : 0;
}

bool snt4_file_is_gzip(const char *path)
{
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t b[2] = {0, 0};
    size_t n = fread(b, 1, 2, f);
    fclose(f);
    return n == 2 && b[0] == 0x1Fu && b[1] == 0x8Bu;
}

snt_file_fmt_t snt4_detect_file_format(const char *path)
{
    if (!path || !path[0]) return SNT_FILE_UNKNOWN;
    FILE *f = fopen(path, "rb");
    if (!f) return SNT_FILE_UNKNOWN;
    uint8_t hdr[8];
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (n < 4) return SNT_FILE_UNKNOWN;

    uint32_t m = snt4_read_u32_le(hdr);
    if (m == SNT3_MAGIC_U32) return SNT_FILE_V3;
    if (m == SNT2_MAGIC_U32) {
        if (n >= 5 && hdr[4] <= 1u) return SNT_FILE_V1;
        return SNT_FILE_V2;
    }
    if (m == SNT4_SST1_MAGIC_U32) return SNT_FILE_SST1;

    if (hdr[0] == 0x1Fu && hdr[1] == 0x8Bu) {
        snt4_gz_stream_t *gz = snt4_gz_open(path);
        if (!gz) return SNT_FILE_UNKNOWN;
        uint8_t pre[SNT4_PREAMBLE_SIZE];
        int r = snt4_gz_read(gz, pre, sizeof(pre));
        snt4_gz_close(gz);
        if (r == SNT4_PREAMBLE_SIZE && snt4_read_u32_le(pre) == SNT4_MAGIC_U32)
            return SNT_FILE_V4;
    }
    return SNT_FILE_UNKNOWN;
}
