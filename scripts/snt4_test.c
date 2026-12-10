/*
 * SomnoTrace - Host unit tests for SNTv4 container codec, gzip, writer & reader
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

#include "snt4.h"
#include "snt4_codec.h"
#include "snt4_gzip.h"
#include "snt4_writer.h"
#include "snt4_reader.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fails = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg)); \
        g_fails++; \
    } \
} while (0)

static void test_plane_roundtrip_all_codecs(void)
{
    const size_t enc_cap = 4096;
    uint8_t *enc_buf = malloc(enc_cap);
    assert(enc_buf != NULL);

    /* i16 with INT16_MIN sentinel jumps across codecs 0, 1, 2 */
    const int16_t src_i16[16] = {
        0, 15, -30, INT16_MIN, INT16_MIN, 32767, -32767, 100,
        102, 105, 110, 0, -1, 1, INT16_MIN, 42
    };
    const uint8_t codecs[] = {
        SNT4_ENC_RAW,
        SNT4_ENC_PLANAR_DELTA_VARINT,
        SNT4_ENC_PLANAR_DELTA_SHUFFLE,
        SNT4_ENC_PLANAR_DELTA2_VARINT,
    };
    for (size_t ci = 0; ci < sizeof(codecs); ci++) {
        size_t n_bytes = snt4_encode_plane(enc_buf, enc_cap,
                                           codecs[ci], SNT4_DTYPE_I16,
                                           src_i16, 16);
        CHECK(n_bytes > 0, "i16 encode nonzero");
        int16_t dec[16] = {0};
        size_t consumed = 0;
        CHECK(snt4_decode_plane(enc_buf, n_bytes, &consumed,
                                codecs[ci], SNT4_DTYPE_I16, dec, 16) == 0,
              "i16 decode ok");
        CHECK(consumed == n_bytes, "i16 exact consumed");
        CHECK(memcmp(dec, src_i16, sizeof(src_i16)) == 0, "i16 bit-exact match");
    }

    /* u32 wraparound + smooth PPG-like curve with DELTA2 */
    uint32_t src_u32[32];
    for (int i = 0; i < 32; i++) {
        src_u32[i] = 0xFFFFFFF0u + (uint32_t)(i * 7 + (i * i));
    }
    size_t n_u32 = snt4_encode_plane(enc_buf, enc_cap,
                                     SNT4_ENC_PLANAR_DELTA2_VARINT, SNT4_DTYPE_U32,
                                     src_u32, 32);
    CHECK(n_u32 > 0, "u32 delta2 encode nonzero");
    uint32_t dec_u32[32] = {0};
    size_t cons_u32 = 0;
    CHECK(snt4_decode_plane(enc_buf, n_u32, &cons_u32,
                            SNT4_ENC_PLANAR_DELTA2_VARINT, SNT4_DTYPE_U32,
                            dec_u32, 32) == 0, "u32 delta2 decode ok");
    CHECK(cons_u32 == n_u32, "u32 delta2 exact consumed");
    CHECK(memcmp(dec_u32, src_u32, sizeof(src_u32)) == 0, "u32 wrap bit-exact");

    /* f32 RAW allowed, DELTA rejected */
    float src_f32[4] = { 1.25f, -3.5f, 0.0f, 100.5f };
    CHECK(snt4_encode_plane(enc_buf, enc_cap, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_F32, src_f32, 4) == 0, "f32 delta rejected");
    size_t nf = snt4_encode_plane(enc_buf, enc_cap, SNT4_ENC_RAW,
                                  SNT4_DTYPE_F32, src_f32, 4);
    CHECK(nf == 16, "f32 raw size");
    float dec_f32[4] = {0};
    size_t cf = 0;
    CHECK(snt4_decode_plane(enc_buf, nf, &cf, SNT4_ENC_RAW, SNT4_DTYPE_F32,
                            dec_f32, 4) == 0 && memcmp(dec_f32, src_f32, 16) == 0,
          "f32 raw roundtrip");
    free(enc_buf);
}

static void test_writer_reader_append_replace_and_torn_tail(void)
{
    const char *path = "/tmp/snt4_test_multi.snt";
    unlink(path);

    snt4_writer_t *w = snt4_writer_open(path, false);
    CHECK(w != NULL, "writer open new");

    /* Intentionally declare channels in non-sorted order: red_raw, sample_flags, ir_raw */
    const char *schema1 =
        "{\"stream_type\":\"ppg.raw\",\"source\":\"wellue_oxyii\",\"kind\":\"periodic\","
        "\"period_us\":[20000,3],\"default_encoding\":3,"
        "\"channels\":["
        "{\"name\":\"red_raw\",\"unit\":\"adc\",\"dtype\":\"u32\",\"scale\":1},"
        "{\"name\":\"sample_flags\",\"unit\":\"mask\",\"dtype\":\"u8\",\"encoding\":0},"
        "{\"name\":\"ir_raw\",\"unit\":\"adc\",\"dtype\":\"u32\",\"scale\":1}"
        "]}";
    CHECK(snt4_writer_write_schema(w, 1, 0, schema1) == 0, "write schema 1");

    snt4_channel_desc_t chs[3] = {
        { .name = "red_raw",      .dtype = SNT4_DTYPE_U32, .encoding_override = -1 },
        { .name = "sample_flags", .dtype = SNT4_DTYPE_U8,  .encoding_override = 0 },
        { .name = "ir_raw",       .dtype = SNT4_DTYPE_U32, .encoding_override = -1 },
    };
    uint32_t red[8], ir[8];
    uint8_t fl[8];
    for (int i = 0; i < 8; i++) {
        ir[i] = 100000u + (uint32_t)(i * 10);
        red[i] = 80000u + (uint32_t)(i * 5);
        fl[i] = (uint8_t)(i & 1);
    }
    const void *ptrs1[3] = { red, fl, ir };
    CHECK(snt4_writer_write_block(w, 1, 1788600000000000LL, 53333ULL, 8,
                                  SNT4_BLOCK_DISCONTINUITY, SNT4_ENC_PLANAR_DELTA2_VARINT,
                                  chs, ptrs1, 3) == 0, "write block 1");
    CHECK(snt4_writer_write_meta(w,
        "{\"device\":\"ring1\",\"time_adjustments\":[{\"from_us\":1788600000000000,\"to_us\":1788609999999999,\"offset_us\":250000}]}") == 0,
        "write meta");
    CHECK(snt4_writer_close(w) == 0, "writer close 1");

    /* Append a second member with SCHEMA_FLAG_REPLACE + EVENT_BLOCK + SUMMARY */
    w = snt4_writer_open(path, true);
    CHECK(w != NULL, "writer open append");
    CHECK(snt4_writer_write_schema(w, 1, SNT4_SCHEMA_FLAG_REPLACE, schema1) == 0,
          "write replace schema");
    for (int i = 0; i < 8; i++) { ir[i] += 500u; red[i] += 250u; }
    CHECK(snt4_writer_write_block(w, 1, 1788600001000000LL, 53333ULL, 8,
                                  0, SNT4_ENC_PLANAR_DELTA2_VARINT,
                                  chs, ptrs1, 3) == 0, "write block 2");
    const char *ev_line = "{\"t_us\":1788600000500000,\"dur_us\":10000000,\"type\":\"OA\",\"source\":\"resmed_as11\",\"data\":{}}\n";
    CHECK(snt4_writer_write_events(w, 1, ev_line, strlen(ev_line)) == 0,
          "write events");
    CHECK(snt4_writer_write_summary(w, "{\"clean\":true}") == 0, "write summary");
    CHECK(snt4_writer_close(w) == 0, "writer close 2");

    CHECK(snt4_detect_file_format(path) == SNT_FILE_V4, "detect SNT4 format");
    CHECK(snt4_file_is_gzip(path), "detect gzip magic");

    /* Corrupt trailing bytes (simulate power drop mid-member) and verify recovery */
    FILE *cf = fopen(path, "rb");
    fseek(cf, 0, SEEK_END);
    long good_sz = ftell(cf);
    fclose(cf);

    FILE *af = fopen(path, "ab");
    const uint8_t garbage[19] = { 0x1F, 0x8B, 0x08, 0x00, 1, 2, 3, 4, 5, 6, 7 };
    fwrite(garbage, 1, sizeof(garbage), af);
    fclose(af);

    uint64_t trimmed = 0;
    CHECK(snt4_truncate_torn_tail(path, &trimmed) == 0, "truncate torn tail ok");
    CHECK(trimmed == sizeof(garbage), "exact torn bytes trimmed");

    cf = fopen(path, "rb");
    fseek(cf, 0, SEEK_END);
    long after_sz = ftell(cf);
    fclose(cf);
    CHECK(after_sz == good_sz, "file size restored after truncate");

    /* Read back via snt4_reader using channel name lookup */
    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "reader open ok");
    snt4_record_t rec;
    snt4_iter_status_t st;
    int blocks_seen = 0, events_seen = 0, meta_seen = 0, summary_seen = 0;
    uint32_t last_ir[8] = {0};
    uint8_t last_fl[8] = {0};
    uint32_t last_replace_gen = 0;
    while ((st = snt4_reader_next(r, &rec)) > 0) {
        if (st == SNT4_ITER_SCHEMA) {
            last_replace_gen = rec.stream ? rec.stream->replace_gen : 0;
        } else if (st == SNT4_ITER_DATA_BLOCK) {
            blocks_seen++;
            const char *want[2] = { "ir_raw", "sample_flags" };
            void *ptrs[2] = { last_ir, last_fl };
            CHECK(snt4_reader_decode_channels(&rec, want, ptrs, 2) == 0,
                  "decode named channels");
        } else if (st == SNT4_ITER_EVENT_BLOCK) {
            events_seen++;
        } else if (st == SNT4_ITER_META) {
            meta_seen++;
        } else if (st == SNT4_ITER_SUMMARY) {
            summary_seen++;
        }
    }
    CHECK(st == SNT4_ITER_EOF && !snt4_reader_had_error(r), "clean EOF");
    CHECK(blocks_seen == 2 && events_seen == 1 && meta_seen == 1 && summary_seen == 1,
          "expected record counts");
    CHECK(last_replace_gen == 1, "replace_gen incremented on SCHEMA_FLAG_REPLACE");
    CHECK(last_ir[0] == 100500u && last_ir[7] == 100570u, "decoded replaced block by name");
    CHECK(snt4_reader_adjust_us(r, 1788600001000000LL) == 1788600001250000LL,
          "meta time_adjustment applied");
    snt4_reader_close(r);
    unlink(path);
}

static void test_large_multi_member_stream(void)
{
    const char *path = "/tmp/snt4_test_large_multi.snt";
    unlink(path);

    snt4_writer_t *w = snt4_writer_open(path, false);
    CHECK(w != NULL, "large writer open");
    const char *schema =
        "{\"stream_type\":\"ox.vitals\",\"source\":\"wellue_oxyii\","
        "\"kind\":\"periodic\",\"period_us\":[1000000,1],\"default_encoding\":1,"
        "\"channels\":[{\"name\":\"spo2\",\"unit\":\"%\",\"dtype\":\"i16\",\"scale\":0.01},"
        "{\"name\":\"pulse\",\"unit\":\"bpm\",\"dtype\":\"i16\",\"scale\":0.01}]}";
    CHECK(snt4_writer_write_schema(w, 1u, 0u, schema) == 0, "large write schema");

    static int16_t spo2[2048];
    static int16_t pulse[2048];
    snt4_channel_desc_t chs[2] = {
        { .name = "spo2", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "pulse", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    };
    const int n_blocks = 12;
    uint32_t rng = 0x12345678u;
    for (int b = 0; b < n_blocks; b++) {
        for (int i = 0; i < 2048; i++) {
            rng = rng * 1664525u + 1013904223u;
            spo2[i] = (int16_t)(9000 + (rng >> 22));
            rng = rng * 1664525u + 1013904223u;
            pulse[i] = (int16_t)(5000 + (rng >> 20));
        }
        const void *ptrs[2] = { spo2, pulse };
        CHECK(snt4_writer_write_block(w, 1u, 1796303534000000LL + (int64_t)b * 2048000000LL,
                                      2048000000ULL, 2048u, 0u,
                                      SNT4_ENC_PLANAR_DELTA_VARINT, chs, ptrs, 2) == 0,
              "large write block");
    }
    CHECK(snt4_writer_write_summary(w, "{\"sample_count\":24576}") == 0, "large write summary");
    CHECK(snt4_writer_close(w) == 0, "large writer close");

    FILE *cf = fopen(path, "rb");
    CHECK(cf != NULL, "stat large file");
    fseek(cf, 0, SEEK_END);
    long good_sz = ftell(cf);
    fclose(cf);
    CHECK(good_sz > 10000, "multi-member file exceeds 4KB read buffer");

    FILE *af = fopen(path, "ab");
    const uint8_t garbage[11] = { 0x1F, 0x8B, 0x08, 0x00, 9, 8, 7, 6, 5, 4, 3 };
    fwrite(garbage, 1, sizeof(garbage), af);
    fclose(af);

    uint64_t trimmed = 0;
    CHECK(snt4_truncate_torn_tail(path, &trimmed) == 0, "large truncate torn tail");
    CHECK(trimmed == sizeof(garbage), "large exact torn tail trimmed");

    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "large reader open");
    snt4_record_t rec;
    snt4_iter_status_t st;
    int blocks = 0;
    uint32_t total_samples = 0;
    static int16_t dec_spo2[2048];
    static int16_t dec_pulse[2048];
    const char *want[2] = { "spo2", "pulse" };
    void *out_ptrs[2] = { dec_spo2, dec_pulse };
    uint32_t verify_rng = 0x12345678u;
    while ((st = snt4_reader_next(r, &rec)) > 0) {
        if (st == SNT4_ITER_DATA_BLOCK) {
            CHECK(snt4_reader_decode_channels(&rec, want, out_ptrs, 2) == 0,
                  "large decode block");
            int16_t exp_sp0 = 0, exp_pu1 = 0;
            for (int i = 0; i < 2048; i++) {
                verify_rng = verify_rng * 1664525u + 1013904223u;
                if (i == 0) exp_sp0 = (int16_t)(9000 + (verify_rng >> 22));
                verify_rng = verify_rng * 1664525u + 1013904223u;
                if (i == 1) exp_pu1 = (int16_t)(5000 + (verify_rng >> 20));
            }
            CHECK(dec_spo2[0] == exp_sp0, "large spo2[0]");
            CHECK(dec_pulse[1] == exp_pu1, "large pulse[1]");
            blocks++;
            total_samples += rec.block.n_samples;
        }
    }
    CHECK(st == SNT4_ITER_EOF && !snt4_reader_had_error(r), "large clean EOF");
    CHECK(blocks == n_blocks && total_samples == (uint32_t)n_blocks * 2048u,
          "large expected sample count");
    snt4_reader_close(r);
    unlink(path);
}

/* ---------------------------------------------------------------------------
 * Limits and refusals of the codec and the reader.
 *
 * The tests below pin the edges that scripts/mutate_host.py reported as
 * unasserted: the loop bounds of the little-endian helpers and of the name
 * table, the varint length limit, the "buffer is exactly full" and "input ends
 * here" cases, and the reader's limits (streams, channels, time adjustments,
 * record size, field widths). Buffers that must not be overrun are heap blocks
 * of the exact size, so the sanitizer build turns an overrun into a failure.
 * ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *b;
    size_t   n;
    size_t   cap;
} raw_t;

static void raw_put(raw_t *r, const void *p, size_t n)
{
    if (r->n + n > r->cap) {
        r->cap = (r->n + n) * 2u;
        r->b = realloc(r->b, r->cap);
        assert(r->b != NULL);
    }
    if (n > 0) memcpy(r->b + r->n, p, n);
    r->n += n;
}

static void raw_preamble(raw_t *r, uint32_t magic, uint16_t version)
{
    uint8_t pre[SNT4_PREAMBLE_SIZE] = {0};
    snt4_write_u32_le(pre + 0, magic);
    snt4_write_u16_le(pre + 4, version);
    raw_put(r, pre, sizeof(pre));
}

static void raw_tlv_hdr(raw_t *r, uint8_t type, uint8_t flags, uint16_t stream_id, uint32_t len)
{
    uint8_t hdr[SNT4_TLV_HDR_SIZE];
    hdr[0] = type;
    hdr[1] = flags;
    snt4_write_u16_le(hdr + 2, stream_id);
    snt4_write_u32_le(hdr + 4, len);
    raw_put(r, hdr, sizeof(hdr));
}

static void raw_json(raw_t *r, uint8_t type, uint16_t stream_id, const char *json)
{
    raw_tlv_hdr(r, type, 0u, stream_id, (uint32_t)strlen(json));
    raw_put(r, json, strlen(json));
}

/* Write the bytes as gzip members of at most member_bytes each, with the
 * project's own member writer. */
static bool raw_save(const raw_t *r, const char *path, size_t member_bytes)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = true;
    for (size_t off = 0; ok && off < r->n; off += member_bytes) {
        size_t n = r->n - off < member_bytes ? r->n - off : member_bytes;
        ok = snt4_gzip_write_member(f, r->b + off, n);
    }
    return fclose(f) == 0 && ok;
}

static void test_codec_names_and_le_helpers(void)
{
    for (int dt = SNT4_DTYPE_I8; dt <= SNT4_DTYPE_F32; dt++) {
        const char *name = snt4_dtype_name((snt4_dtype_t)dt);
        snt4_dtype_t back = (snt4_dtype_t)99;
        CHECK(name != NULL, "every dtype has a name");
        CHECK(name && snt4_dtype_from_name(name, &back) && back == (snt4_dtype_t)dt,
              "dtype name round trip");
    }
    snt4_dtype_t out = SNT4_DTYPE_U16;
    CHECK(snt4_dtype_name((snt4_dtype_t)99) == NULL, "unknown dtype has no name");
    CHECK(snt4_dtype_size((snt4_dtype_t)99) == 0, "unknown dtype has no size");
    /* An unknown name walks the whole table: one step more reads past it. */
    CHECK(!snt4_dtype_from_name("i128", &out) && out == SNT4_DTYPE_U16,
          "unknown dtype name refused, output untouched");
    CHECK(!snt4_dtype_from_name(NULL, &out), "NULL dtype name refused");
    CHECK(!snt4_dtype_from_name("i8", NULL), "NULL dtype output refused");

    /* Exactly eight bytes on the heap: a ninth byte is an overrun. */
    uint8_t *p8 = malloc(8);
    assert(p8 != NULL);
    snt4_write_u64_le(p8, 0x0807060504030201ULL);
    bool in_order = true;
    for (int i = 0; i < 8; i++) in_order = in_order && p8[i] == (uint8_t)(i + 1);
    CHECK(in_order, "u64 written low byte first");
    CHECK(snt4_read_u64_le(p8) == 0x0807060504030201ULL, "u64 read back");
    snt4_write_i64_le(p8, -2);
    CHECK(p8[0] == 0xFEu && p8[7] == 0xFFu && snt4_read_i64_le(p8) == -2, "i64 round trip");
    free(p8);
}

static void test_codec_exact_buffers_and_varint_limit(void)
{
    const int16_t src[16] = {
        0, 15, -30, INT16_MIN, INT16_MIN, 32767, -32767, 100,
        102, 105, 110, 0, -1, 1, INT16_MIN, 42
    };
    uint8_t big[64];
    size_t n = snt4_encode_plane(big, sizeof(big), SNT4_ENC_PLANAR_DELTA_VARINT,
                                 SNT4_DTYPE_I16, src, 16);
    CHECK(n > 2 && n <= snt4_plane_max_bytes(SNT4_ENC_PLANAR_DELTA_VARINT, SNT4_DTYPE_I16, 16),
          "varint plane within its stated maximum");
    CHECK(snt4_plane_max_bytes(SNT4_ENC_PLANAR_DELTA_VARINT, SNT4_DTYPE_I16, 16) == 2u + 3u * 15u,
          "stated maximum of an i16 varint plane");

    /* A buffer of exactly n bytes takes the plane; one byte less is refused
     * without a write past the end. */
    uint8_t *exact = malloc(n);
    uint8_t *shorter = malloc(n - 1u);
    assert(exact != NULL && shorter != NULL);
    CHECK(snt4_encode_plane(exact, n, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_I16, src, 16) == n, "encode into an exact buffer");
    CHECK(snt4_encode_plane(shorter, n - 1u, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_I16, src, 16) == 0, "encode refused one byte short");

    /* Input that ends one byte early is refused without a read past the end. */
    memcpy(shorter, exact, n - 1u);
    int16_t dec[16];
    size_t consumed = 0;
    CHECK(snt4_decode_plane(shorter, n - 1u, &consumed, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_I16, dec, 16) == -1, "decode refused one byte short");
    CHECK(snt4_decode_plane(exact, n, &consumed, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_I16, dec, 16) == 0 && consumed == n &&
          memcmp(dec, src, sizeof(src)) == 0, "decode of the exact buffer");
    free(exact);
    free(shorter);

    /* A one-byte sample has a varint of at most two bytes. Two is accepted,
     * three is refused. */
    const uint8_t two[3]   = { 0x05u, 0x80u, 0x01u };
    const uint8_t three[4] = { 0x05u, 0x80u, 0x80u, 0x00u };
    int8_t d8[2] = {0};
    consumed = 0;
    CHECK(snt4_decode_plane(two, sizeof(two), &consumed, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_I8, d8, 2) == 0 && consumed == 3 && d8[0] == 5,
          "two-byte varint accepted for a one-byte sample");
    CHECK(snt4_decode_plane(three, sizeof(three), &consumed, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_I8, d8, 2) == -1,
          "three-byte varint refused for a one-byte sample");
}

static void test_codec_shuffle_and_single_sample_exact(void)
{
    /* Byte-shuffled plane of u64: the widest element, in buffers of the exact
     * size on both sides, so one plane too many or one byte too far is an
     * overrun. */
    const uint64_t src[5] = {
        0x0102030405060708ULL, 0x0102030405060709ULL, 0ULL,
        0xFFFFFFFFFFFFFFFFULL, 0x8000000000000000ULL
    };
    const size_t need = sizeof(src);
    uint8_t *enc = malloc(need);
    uint8_t *shorter = malloc(need - 1u);
    uint64_t *dec = malloc(need);
    assert(enc != NULL && shorter != NULL && dec != NULL);
    CHECK(snt4_encode_plane(enc, need, SNT4_ENC_PLANAR_DELTA_SHUFFLE,
                            SNT4_DTYPE_U64, src, 5) == need, "shuffle into an exact buffer");
    CHECK(snt4_encode_plane(shorter, need - 1u, SNT4_ENC_PLANAR_DELTA_SHUFFLE,
                            SNT4_DTYPE_U64, src, 5) == 0, "shuffle refused one byte short");
    size_t consumed = 0;
    CHECK(snt4_decode_plane(enc, need, &consumed, SNT4_ENC_PLANAR_DELTA_SHUFFLE,
                            SNT4_DTYPE_U64, dec, 5) == 0 && consumed == need &&
          memcmp(dec, src, need) == 0, "shuffle decode of the exact buffer");
    memcpy(shorter, enc, need - 1u);
    CHECK(snt4_decode_plane(shorter, need - 1u, &consumed, SNT4_ENC_PLANAR_DELTA_SHUFFLE,
                            SNT4_DTYPE_U64, dec, 5) == -1, "shuffle decode refused one byte short");
    free(enc);
    free(shorter);
    free(dec);

    /* One sample of a varint plane is the first value alone: a buffer of the
     * element width is enough on both sides. */
    const uint32_t one = 0xDEADBEEFu;
    uint8_t *e4 = malloc(4);
    assert(e4 != NULL);
    uint32_t back = 0;
    CHECK(snt4_encode_plane(e4, 4, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_U32, &one, 1) == 4, "one varint sample in four bytes");
    CHECK(snt4_decode_plane(e4, 4, &consumed, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_U32, &back, 1) == 0 && consumed == 4 && back == one,
          "one varint sample read from four bytes");
    CHECK(snt4_encode_plane(e4, 3, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_U32, &one, 1) == 0, "one varint sample refused in three bytes");
    CHECK(snt4_decode_plane(e4, 3, &consumed, SNT4_ENC_PLANAR_DELTA_VARINT,
                            SNT4_DTYPE_U32, &back, 1) == -1, "one varint sample refused from three bytes");
    free(e4);
}

static void test_codec_block_payload_edges(void)
{
    const snt4_channel_desc_t ch[1] = {
        { .name = "v", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    };
    const int16_t v[4] = { 1, 2, 3, 4 };
    const void *in_ptrs[1] = { v };

    /* A block with no sample is its header alone, in a buffer of exactly the
     * header size. */
    uint8_t *hdr_only = malloc(SNT4_DATA_HDR_SIZE);
    assert(hdr_only != NULL);
    CHECK(snt4_encode_block_payload(hdr_only, SNT4_DATA_HDR_SIZE, -5, 77u, 0u,
                                    SNT4_BLOCK_FIFO_OVERFLOW, SNT4_ENC_PLANAR_DELTA_VARINT,
                                    ch, in_ptrs, 1) == SNT4_DATA_HDR_SIZE,
          "block with no sample is the header alone");
    CHECK(snt4_encode_block_payload(hdr_only, SNT4_DATA_HDR_SIZE - 1u, -5, 77u, 0u, 0u,
                                    SNT4_ENC_RAW, ch, in_ptrs, 1) == 0,
          "block refused in less than a header");
    CHECK(snt4_encode_block_payload(hdr_only, SNT4_DATA_HDR_SIZE, -5, 77u, 0u, 0u,
                                    SNT4_ENC_RAW, ch, in_ptrs, 0) == 0,
          "block with no channel refused");
    snt4_data_block_hdr_t h;
    memset(&h, 0xAA, sizeof(h));
    CHECK(snt4_decode_block_header(hdr_only, SNT4_DATA_HDR_SIZE, &h) == 0 &&
          h.start_epoch_us == -5 && h.duration_us == 77u && h.n_samples == 0u &&
          h.block_flags == SNT4_BLOCK_FIFO_OVERFLOW &&
          h.encoding == SNT4_ENC_PLANAR_DELTA_VARINT && h.reserved == 0u,
          "header of exactly the header size decoded");
    CHECK(snt4_decode_block_header(hdr_only, SNT4_DATA_HDR_SIZE - 1u, &h) == -1,
          "header refused one byte short");
    void *out_ptrs[1] = { NULL };
    CHECK(snt4_decode_block_payload(hdr_only, SNT4_DATA_HDR_SIZE, NULL, ch, out_ptrs, 1) == 0,
          "block with no sample decoded");
    CHECK(snt4_decode_block_payload(hdr_only, SNT4_DATA_HDR_SIZE, NULL, ch, out_ptrs, 0) == -1,
          "decode with no channel refused");
    free(hdr_only);

    /* A plane that does not fit ends the block; trailing bytes after the last
     * plane are refused. */
    uint8_t *blk = malloc(SNT4_DATA_HDR_SIZE + sizeof(v) + 1u);
    assert(blk != NULL);
    CHECK(snt4_encode_block_payload(blk, SNT4_DATA_HDR_SIZE + sizeof(v) - 1u, 0, 0u, 4u, 0u,
                                    SNT4_ENC_RAW, ch, in_ptrs, 1) == 0,
          "block refused when a plane does not fit");
    CHECK(snt4_encode_block_payload(blk, SNT4_DATA_HDR_SIZE + sizeof(v), 0, 0u, 4u, 0u,
                                    SNT4_ENC_RAW, ch, in_ptrs, 1) == SNT4_DATA_HDR_SIZE + sizeof(v),
          "block of one raw plane in an exact buffer");
    int16_t dv[4] = {0};
    out_ptrs[0] = dv;
    CHECK(snt4_decode_block_payload(blk, SNT4_DATA_HDR_SIZE + sizeof(v), &h, ch, out_ptrs, 1) == 0 &&
          h.n_samples == 4u && memcmp(dv, v, sizeof(v)) == 0, "block of one raw plane decoded");
    blk[SNT4_DATA_HDR_SIZE + sizeof(v)] = 0u;
    CHECK(snt4_decode_block_payload(blk, SNT4_DATA_HDR_SIZE + sizeof(v) + 1u, NULL, ch, out_ptrs, 1) == -1,
          "trailing byte after the last plane refused");
    free(blk);
}

static void test_reader_refuses_bad_preamble(void)
{
    const char *path = "/tmp/snt4_test_preamble.snt";
    static const struct { uint32_t magic; uint16_t version; size_t keep; const char *what; } cases[] = {
        { SNT3_MAGIC_U32, SNT4_VERSION,       SNT4_PREAMBLE_SIZE, "wrong magic refused" },
        { SNT4_MAGIC_U32, SNT4_VERSION + 1u,  SNT4_PREAMBLE_SIZE, "wrong version refused" },
        { SNT4_MAGIC_U32, SNT4_VERSION,       4u,                 "short preamble refused" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        raw_t raw = {0};
        raw_preamble(&raw, cases[i].magic, cases[i].version);
        raw.n = cases[i].keep;
        CHECK(raw_save(&raw, path, 16384u), "save preamble case");
        snt4_reader_t *r = snt4_reader_open(path);
        CHECK(r == NULL, cases[i].what);
        if (r) snt4_reader_close(r);
        free(raw.b);
    }
    unlink(path);
}

static void test_reader_schema_field_limits(void)
{
    const char *path = "/tmp/snt4_test_schema_limits.snt";
    unlink(path);

    /* Stream id 0, a stream type of exactly 40 characters, a zero period
     * denominator, and one channel more than the reader keeps. The first
     * channel has a name of exactly 32 and a unit of exactly 16 characters. */
    char *json = malloc(4096);
    assert(json != NULL);
    size_t at = 0;
    at += (size_t)snprintf(json + at, 4096 - at,
        "{\"stream_type\":\"%.40s\",\"source\":\"src\",\"kind\":\"sparse\","
        "\"period_us\":[20000,0],\"default_encoding\":1,\"channels\":[",
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    for (int c = 0; c <= SNT4_MAX_CHANNELS; c++) {
        if (c == 0) {
            at += (size_t)snprintf(json + at, 4096 - at,
                "{\"name\":\"%.32s\",\"unit\":\"%.16s\",\"dtype\":\"i16\"}",
                "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn", "uuuuuuuuuuuuuuuuuuuuuuuu");
        } else {
            at += (size_t)snprintf(json + at, 4096 - at,
                ",{\"name\":\"c%d\",\"unit\":\"x\",\"dtype\":\"u8\"}", c);
        }
    }
    at += (size_t)snprintf(json + at, 4096 - at, "]}");
    assert(at < 4096);

    raw_t raw = {0};
    raw_preamble(&raw, SNT4_MAGIC_U32, SNT4_VERSION);
    raw_json(&raw, SNT4_REC_SCHEMA, 0u, json);
    raw_tlv_hdr(&raw, 0x7Fu, 0u, 0u, 0u);
    CHECK(raw_save(&raw, path, 16384u), "save schema limits file");
    free(raw.b);
    free(json);

    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "schema limits reader open");
    snt4_record_t rec;
    CHECK(snt4_reader_next(NULL, &rec) == SNT4_ITER_ERR, "next refuses a NULL reader");
    CHECK(snt4_reader_next(r, NULL) == SNT4_ITER_ERR, "next refuses a NULL record");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_SCHEMA, "schema of stream 0 read");
    const snt4_stream_info_t *s = rec.stream;
    CHECK(s != NULL && s == snt4_reader_find_stream(r, 0u), "stream 0 is registered");
    if (s) {
        CHECK(strlen(s->stream_type) == sizeof(s->stream_type) - 1u,
              "stream type cut to its field");
        CHECK(strcmp(s->source, "src") == 0, "source kept beside a cut stream type");
        CHECK(s->is_sparse, "sparse kind read");
        CHECK(s->period_num_us == 20000 && s->period_den == 1,
              "zero period denominator not taken");
        CHECK(s->n_channels == SNT4_MAX_CHANNELS, "channels stop at the limit");
        CHECK(strlen(s->channels[0].name) == sizeof(s->channels[0].name) - 1u,
              "channel name cut to its field");
        CHECK(strlen(s->channels[0].unit) == sizeof(s->channels[0].unit) - 1u,
              "channel unit cut to its field");
        CHECK(s->channels[0].dtype == SNT4_DTYPE_I16 && s->channels[1].dtype == SNT4_DTYPE_U8,
              "dtypes kept beside cut names");
        CHECK(snt4_stream_find_channel(s, "c19") == 19 && snt4_stream_find_channel(s, "c20") == -1,
              "last kept channel is the twentieth");
    }
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_UNKNOWN, "unknown record type reported");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_EOF && !snt4_reader_had_error(r),
          "schema limits clean EOF");
    snt4_reader_close(r);
    unlink(path);
}

static void test_reader_stream_limit(void)
{
    const char *path = "/tmp/snt4_test_stream_limit.snt";
    unlink(path);
    raw_t raw = {0};
    raw_preamble(&raw, SNT4_MAGIC_U32, SNT4_VERSION);
    for (int i = 1; i <= SNT4_MAX_STREAMS + 1; i++)
        raw_json(&raw, SNT4_REC_SCHEMA, (uint16_t)i, "{\"stream_type\":\"t\",\"channels\":[]}");
    CHECK(raw_save(&raw, path, 16384u), "save stream limit file");
    free(raw.b);

    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "stream limit reader open");
    snt4_record_t rec;
    int ok = 0;
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_SCHEMA && rec.stream &&
          rec.stream->stream_id == 1u, "first stream registered");
    ok++;
    /* One stream is registered. The slots after it are empty: an empty slot
     * has id 0, an empty type and no channel, and none of them is a match. */
    CHECK(snt4_reader_find_stream(r, 0u) == NULL, "id of an empty slot is not found");
    CHECK(snt4_reader_find_stream_by_type(r, "") == NULL, "type of an empty slot is not found");
    CHECK(snt4_reader_find_stream_by_type(r, "t") == rec.stream, "stream found by its type");
    CHECK(snt4_reader_find_stream_by_type(r, "other") == NULL, "another type is not found");
    CHECK(snt4_reader_find_stream_by_type(NULL, "t") == NULL &&
          snt4_reader_find_stream_by_type(r, NULL) == NULL, "lookup by type refuses NULL");
    CHECK(snt4_stream_find_channel(rec.stream, "") == -1, "name of an empty channel slot is not found");
    CHECK(snt4_stream_find_channel(NULL, "x") == -1 &&
          snt4_stream_find_channel(rec.stream, NULL) == -1, "channel lookup refuses NULL");
    const snt4_time_adj_t *no_adjs = NULL;
    CHECK(snt4_reader_time_adjustments(NULL, &no_adjs) == 0 &&
          snt4_reader_time_adjustments(r, NULL) == 0, "adjustment list refuses NULL");
    for (int i = 2; i <= SNT4_MAX_STREAMS; i++) {
        if (snt4_reader_next(r, &rec) == SNT4_ITER_SCHEMA && rec.stream &&
            rec.stream->stream_id == (uint16_t)i)
            ok++;
    }
    CHECK(ok == SNT4_MAX_STREAMS, "every stream up to the limit is registered");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_ERR && snt4_reader_had_error(r),
          "one stream past the limit is an error");
    CHECK(snt4_reader_find_stream(r, (uint16_t)SNT4_MAX_STREAMS) != NULL &&
          snt4_reader_find_stream(r, (uint16_t)(SNT4_MAX_STREAMS + 1)) == NULL,
          "the stream past the limit is not registered");
    /* Closing with every slot used frees exactly the slots that exist. */
    snt4_reader_close(r);
    unlink(path);
}

static void test_reader_decode_arguments(void)
{
    const char *path = "/tmp/snt4_test_decode_args.snt";
    unlink(path);
    snt4_writer_t *w = snt4_writer_open(path, false);
    CHECK(w != NULL, "decode args writer open");
    CHECK(snt4_writer_write_schema(w, 7u, 0u,
        "{\"stream_type\":\"t\",\"source\":\"s\",\"kind\":\"periodic\",\"period_us\":[1000000,1],"
        "\"default_encoding\":1,\"channels\":[{\"name\":\"a\",\"unit\":\"x\",\"dtype\":\"i16\"},"
        "{\"name\":\"b\",\"unit\":\"x\",\"dtype\":\"i16\"}]}") == 0, "decode args schema");
    const snt4_channel_desc_t chs[2] = {
        { .name = "a", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
        { .name = "b", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    };
    const int16_t a[3] = { 10, 11, 12 };
    const int16_t b[3] = { -7, -8, -9 };
    const void *in_ptrs[2] = { a, b };
    CHECK(snt4_writer_write_block(w, 7u, 1000000LL, 3000000ULL, 3u, 0u,
                                  SNT4_ENC_PLANAR_DELTA_VARINT, chs, in_ptrs, 2) == 0,
          "decode args block");
    CHECK(snt4_writer_close(w) == 0, "decode args writer close");

    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "decode args reader open");
    snt4_record_t rec;
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_SCHEMA, "decode args schema read");
    CHECK(snt4_reader_decode_all(&rec, NULL, 2) == -1, "decode refuses a record that is not a data block");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_DATA_BLOCK, "decode args block read");

    int16_t da[3] = {0}, db[3] = {0};
    const char *want_b[1] = { "b" };
    const char *want_none[1] = { NULL };
    const char *want_unknown[1] = { "zz" };
    void *out_b[1] = { db };
    void *out_none[1] = { NULL };
    /* A missing list, a missing name and a missing target skip that entry:
     * the block is still walked and checked, and nothing is written. */
    CHECK(snt4_reader_decode_channels(&rec, NULL, out_b, 1) == 0, "no list of names: entry skipped");
    CHECK(snt4_reader_decode_channels(&rec, want_none, out_b, 1) == 0, "no name: entry skipped");
    CHECK(snt4_reader_decode_channels(&rec, want_b, NULL, 1) == 0, "no list of targets: entry skipped");
    CHECK(snt4_reader_decode_channels(&rec, want_b, out_none, 1) == 0, "no target: entry skipped");
    CHECK(db[0] == 0 && db[1] == 0 && db[2] == 0, "a skipped entry writes nothing");
    CHECK(snt4_reader_decode_channels(&rec, want_unknown, out_b, 1) == -1, "unknown channel name refused");
    CHECK(snt4_reader_decode_channels(&rec, want_b, out_b, 1) == 0 &&
          memcmp(db, b, sizeof(b)) == 0, "one named channel of two decoded");
    CHECK(snt4_reader_decode_channels(NULL, want_b, out_b, 1) == -1, "decode refuses a NULL record");

    void *out_all[2] = { da, db };
    memset(db, 0, sizeof(db));
    CHECK(snt4_reader_decode_all(&rec, out_all, 1) == -1, "decode all refuses too few targets");
    CHECK(snt4_reader_decode_all(&rec, out_all, 2) == 0 &&
          memcmp(da, a, sizeof(a)) == 0 && memcmp(db, b, sizeof(b)) == 0, "decode all of two channels");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_EOF && !snt4_reader_had_error(r),
          "decode args clean EOF");
    snt4_reader_close(r);
    unlink(path);
}

static void test_reader_time_adjustment_limits(void)
{
    const char *path = "/tmp/snt4_test_adjustments.snt";
    unlink(path);

    char *json = malloc(8192);
    assert(json != NULL);
    size_t at = 0;
    at += (size_t)snprintf(json + at, 8192 - at, "{\"time_adjustments\":[");
    for (int i = 0; i <= SNT4_MAX_TIME_ADJUSTMENTS; i++) {
        at += (size_t)snprintf(json + at, 8192 - at,
            "%s{\"from_us\":1000,\"to_us\":2000,\"offset_us\":1}", i ? "," : "");
    }
    at += (size_t)snprintf(json + at, 8192 - at, "]}");
    assert(at < 8192);

    raw_t raw = {0};
    raw_preamble(&raw, SNT4_MAGIC_U32, SNT4_VERSION);
    /* Each entry lacks one of the three fields: none is taken. */
    raw_json(&raw, SNT4_REC_META, 0u,
        "{\"time_adjustments\":[{\"to_us\":2000,\"offset_us\":5},"
        "{\"from_us\":1000,\"offset_us\":5},{\"from_us\":1000,\"to_us\":2000}]}");
    raw_json(&raw, SNT4_REC_META, 0u, json);
    CHECK(raw_save(&raw, path, 16384u), "save adjustments file");
    free(raw.b);
    free(json);

    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "adjustments reader open");
    snt4_record_t rec;
    const snt4_time_adj_t *adjs = NULL;
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_META, "first meta read");
    CHECK(snt4_reader_time_adjustments(r, &adjs) == 0, "entries with a missing field not taken");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_META, "second meta read");
    CHECK(snt4_reader_time_adjustments(r, &adjs) == SNT4_MAX_TIME_ADJUSTMENTS && adjs != NULL,
          "adjustments stop at the limit");
    /* Both ends of the range are inside it. */
    CHECK(snt4_reader_adjust_us(r, 1000) == 1000 + SNT4_MAX_TIME_ADJUSTMENTS, "range start adjusted");
    CHECK(snt4_reader_adjust_us(r, 2000) == 2000 + SNT4_MAX_TIME_ADJUSTMENTS, "range end adjusted");
    CHECK(snt4_reader_adjust_us(r, 999) == 999 && snt4_reader_adjust_us(r, 2001) == 2001,
          "times outside the range untouched");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_EOF && !snt4_reader_had_error(r),
          "adjustments clean EOF");
    snt4_reader_close(r);
    unlink(path);
}

static void test_reader_record_size_limit(void)
{
    /* The reader takes a record of up to 4 MiB (SNT4_READER_MAX_REC in
     * snt4_reader.c) and refuses one byte more. The payload is spread over
     * many gzip members, so it also arrives in pieces. */
    const uint32_t max_rec = 4u * 1024u * 1024u;
    const char *path = "/tmp/snt4_test_record_limit.snt";
    unlink(path);

    uint8_t *payload = malloc(max_rec);
    assert(payload != NULL);
    uint32_t rng = 0x2545F491u;
    for (uint32_t i = 0; i < max_rec; i++) {
        rng = rng * 1664525u + 1013904223u;
        payload[i] = (uint8_t)(rng >> 24);
    }
    raw_t raw = {0};
    raw_preamble(&raw, SNT4_MAGIC_U32, SNT4_VERSION);
    raw_tlv_hdr(&raw, SNT4_REC_EVENT_BLOCK, 0u, 1u, max_rec);
    raw_put(&raw, payload, max_rec);
    raw_tlv_hdr(&raw, SNT4_REC_EVENT_BLOCK, 0u, 1u, max_rec + 1u);
    CHECK(raw_save(&raw, path, 16384u), "save record limit file");
    free(raw.b);

    snt4_reader_t *r = snt4_reader_open(path);
    CHECK(r != NULL, "record limit reader open");
    snt4_record_t rec;
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_EVENT_BLOCK && rec.payload_len == max_rec,
          "record of the largest size read");
    CHECK(rec.payload != NULL && rec.payload_len == max_rec &&
          memcmp(rec.payload, payload, max_rec) == 0, "largest record is byte-exact");
    CHECK(!snt4_reader_had_error(r), "no error after the largest record");
    CHECK(snt4_reader_next(r, &rec) == SNT4_ITER_ERR && snt4_reader_had_error(r),
          "record one byte past the limit refused");
    snt4_reader_close(r);
    free(payload);
    unlink(path);
}

int main(void)
{
    test_plane_roundtrip_all_codecs();
    test_writer_reader_append_replace_and_torn_tail();
    test_large_multi_member_stream();
    test_codec_names_and_le_helpers();
    test_codec_exact_buffers_and_varint_limit();
    test_codec_shuffle_and_single_sample_exact();
    test_codec_block_payload_edges();
    test_reader_refuses_bad_preamble();
    test_reader_schema_field_limits();
    test_reader_stream_limit();
    test_reader_decode_arguments();
    test_reader_time_adjustment_limits();
    test_reader_record_size_limit();
    printf("snt4_test: %d failure(s)\n", g_fails);
    return g_fails ? 1 : 0;
}
