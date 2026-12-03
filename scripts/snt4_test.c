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

int main(void)
{
    test_plane_roundtrip_all_codecs();
    test_writer_reader_append_replace_and_torn_tail();
    test_large_multi_member_stream();
    printf("snt4_test: %d failure(s)\n", g_fails);
    return g_fails ? 1 : 0;
}
