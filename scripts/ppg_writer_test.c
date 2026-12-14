/*
 * SomnoTrace - Synthetic host unit tests for ppg_writer (.ppg.gz / PPG1)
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
#include "snt4_reader.h"
#include "snt4_gzip.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* Deterministic synthetic waveform (Pulse + slower respiratory baseline +
 * synthetic AGC jump), strictly non-patient mathematical test vectors. */
static void synth_sample(uint32_t idx, uint32_t *ch1, uint32_t *ch2, uint8_t *flg)
{
    double t = (double)idx / 150.0;
    double beat = sin(2.0 * 3.141592653589793 * 1.15 * t) * 14000.0 +
                  sin(2.0 * 3.141592653589793 * 2.30 * t) * 4500.0;
    double resp = sin(2.0 * 3.141592653589793 * 0.25 * t) * 2500.0;
    uint32_t dc_shift = (idx >= 400u && idx < 900u) ? 50000u : 0u;
    *ch1 = (uint32_t)(280000.0 + beat + resp) + dc_shift;
    *ch2 = (uint32_t)(350000.0 + beat * 0.8 + resp) + (dc_shift / 2u);
    *flg = (uint8_t)((idx % 150u == 0u) ? 1u : 0xE0u);
}

static void synth_acc(uint32_t idx, int16_t *ax, int16_t *ay, int16_t *az)
{
    /* Stepped ~2 Hz updates delivered at 10 Hz (~8192 LSB ≈ 1g) */
    uint32_t step = idx / 5u;
    double a = (double)step * 0.23;
    *ax = (int16_t)(sin(a) * 6000.0);
    *ay = (int16_t)(cos(a * 0.7) * 5500.0);
    *az = (int16_t)(cos(a * 0.4) * 5000.0);
}

static size_t read_all_bytes(const char *path, uint8_t **out)
{
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz >= 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *buf = malloc((size_t)sz + 1u);
    assert(buf != NULL);
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    assert(rd == (size_t)sz);
    *out = buf;
    return rd;
}

/* Verify SNTv4 concatenated gzip file via snt4_reader, optionally testing torn-tail recovery. */
static int verify_gz_file_ex(const char *path, bool allow_truncated,
                             int *chunks_out, uint32_t *samples_out,
                             int *acc_chunks_out, uint32_t *acc_samples_out,
                             uint32_t *discont_out, uint32_t *overflow_out,
                             uint32_t *expected_idx_base)
{
    uint32_t *dec1 = malloc(PPG_CHUNK_MAX_SAMPLES * sizeof(uint32_t));
    uint32_t *dec2 = malloc(PPG_CHUNK_MAX_SAMPLES * sizeof(uint32_t));
    uint8_t  *decf = malloc(PPG_CHUNK_MAX_SAMPLES * sizeof(uint8_t));
    int16_t  *dax  = malloc(PPG_ACC_MAX_SAMPLES * sizeof(int16_t));
    int16_t  *day  = malloc(PPG_ACC_MAX_SAMPLES * sizeof(int16_t));
    int16_t  *daz  = malloc(PPG_ACC_MAX_SAMPLES * sizeof(int16_t));
    assert(dec1 && dec2 && decf && dax && day && daz);

    if (allow_truncated) {
        if (snt4_truncate_torn_tail(path, NULL) != 0) {
            free(dec1); free(dec2); free(decf); free(dax); free(day); free(daz);
            return -1;
        }
    }

    snt4_reader_t *r = snt4_reader_open(path);
    if (!r) {
        free(dec1); free(dec2); free(decf); free(dax); free(day); free(daz);
        return -1;
    }

    int chunks = 0, acc_chunks = 0;
    uint32_t samples = 0, acc_samples = 0, discont = 0, overflow = 0;
    snt4_record_t rec;
    snt4_iter_status_t st;
    while ((st = snt4_reader_next(r, &rec)) > 0) {
        if (st != SNT4_ITER_DATA_BLOCK || !rec.stream) continue;
        if (strcmp(rec.stream->stream_type, "ppg.raw") == 0) {
            assert(rec.block.n_samples <= PPG_CHUNK_MAX_SAMPLES);
            const char *want[3] = { "ir_raw", "red_raw", "sample_flags" };
            void *ptrs[3] = { dec1, dec2, decf };
            assert(snt4_reader_decode_channels(&rec, want, ptrs, 3) == 0);
            if (rec.block.block_flags & SNT4_BLOCK_DISCONTINUITY) discont++;
            if (rec.block.block_flags & SNT4_BLOCK_FIFO_OVERFLOW) overflow++;
            for (uint32_t i = 0; i < rec.block.n_samples; i++) {
                uint32_t exp1, exp2;
                uint8_t expf;
                uint32_t gidx = expected_idx_base ? (expected_idx_base[0] + samples + i) : (samples + i);
                synth_sample(gidx, &exp1, &exp2, &expf);
                assert(dec1[i] == exp1);
                assert(dec2[i] == exp2);
                assert(decf[i] == expf);
            }
            samples += rec.block.n_samples;
            chunks++;
        } else if (strcmp(rec.stream->stream_type, "imu.acc") == 0) {
            assert(rec.block.n_samples <= PPG_ACC_MAX_SAMPLES);
            const char *want[3] = { "ax", "ay", "az" };
            void *ptrs[3] = { dax, day, daz };
            assert(snt4_reader_decode_channels(&rec, want, ptrs, 3) == 0);
            for (uint32_t i = 0; i < rec.block.n_samples; i++) {
                int16_t ex, ey, ez;
                synth_acc(acc_samples + i, &ex, &ey, &ez);
                assert(dax[i] == ex);
                assert(day[i] == ey);
                assert(daz[i] == ez);
            }
            acc_samples += rec.block.n_samples;
            acc_chunks++;
        }
    }
    bool had_err = (st < 0 || snt4_reader_had_error(r));
    snt4_reader_close(r);
    free(dec1); free(dec2); free(decf); free(dax); free(day); free(daz);

    if (had_err && !allow_truncated) return -1;
    if (chunks_out) *chunks_out = chunks;
    if (samples_out) *samples_out = samples;
    if (acc_chunks_out) *acc_chunks_out = acc_chunks;
    if (acc_samples_out) *acc_samples_out = acc_samples;
    if (discont_out) *discont_out = discont;
    if (overflow_out) *overflow_out = overflow;
    return 0;
}

static int verify_gz_file(const char *path, bool allow_truncated,
                          int *chunks_out, uint32_t *samples_out,
                          uint32_t *discont_out, uint32_t *overflow_out,
                          uint32_t *expected_idx_base)
{
    return verify_gz_file_ex(path, allow_truncated, chunks_out, samples_out,
                             NULL, NULL, discont_out, overflow_out,
                             expected_idx_base);
}

static void test_chunk_codec_lossless_and_edge_cases(void)
{
    static uint32_t c1[PPG_CHUNK_MAX_SAMPLES], c2[PPG_CHUNK_MAX_SAMPLES];
    static uint8_t fl[PPG_CHUNK_MAX_SAMPLES];
    static uint8_t raw[10000];
    static uint32_t d1[PPG_CHUNK_MAX_SAMPLES], d2[PPG_CHUNK_MAX_SAMPLES];
    static uint8_t df[PPG_CHUNK_MAX_SAMPLES];
    ppg_chunk_hdr_t hdr;

    /* Synthetic 750-sample wave + 32-bit wrap boundary values at end */
    for (uint16_t i = 0; i < PPG_CHUNK_MAX_SAMPLES; i++)
        synth_sample(i, &c1[i], &c2[i], &fl[i]);
    c1[0] = 0u;
    c1[1] = 0xFFFFFFFFu;
    c1[2] = 0x7FFFFFFFu;
    c1[3] = 0x80000000u;
    c2[0] = 0xFFFFFFFFu;
    c2[1] = 1u;

    for (uint8_t codec = PPG_CODEC_DELTA1; codec <= PPG_CODEC_DELTA2; codec++) {
        uint16_t counts[] = {1, 2, 750};
        for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
            uint16_t n = counts[ci];
            size_t len = ppg_encode_chunk(raw, sizeof(raw), codec,
                                          PPG_FLAG_GEN1_OXY | PPG_FLAG_DISCONTINUITY,
                                          1796090000000000LL, 5000000u, 1500u,
                                          c1, c2, fl, n);
            assert(len > PPG_CHUNK_HDR_SIZE);
            int dec = ppg_decode_chunk(raw, len, &hdr, d1, d2, df, PPG_CHUNK_MAX_SAMPLES);
            assert(dec == (int)len);
            assert(hdr.version == PPG_CHUNK_VERSION);
            assert(hdr.codec == codec);
            assert(hdr.flags == (PPG_FLAG_GEN1_OXY | PPG_FLAG_DISCONTINUITY));
            assert(hdr.start_epoch_us == 1796090000000000LL);
            assert(hdr.duration_us == 5000000u);
            assert(hdr.sample_count == n);
            assert(hdr.nominal_hz_x10 == 1500u);
            assert(memcmp(d1, c1, n * sizeof(uint32_t)) == 0);
            assert(memcmp(d2, c2, n * sizeof(uint32_t)) == 0);
            assert(memcmp(df, fl, n) == 0);
        }
    }

    /* Bounds & error rejection */
    assert(ppg_encode_chunk(NULL, sizeof(raw), PPG_CODEC_DELTA2, 0, 0, 0, 1500, c1, c2, fl, 1) == 0);
    assert(ppg_encode_chunk(raw, 10, PPG_CODEC_DELTA2, 0, 0, 0, 1500, c1, c2, fl, 1) == 0);
    assert(ppg_encode_chunk(raw, sizeof(raw), 99, 0, 0, 0, 1500, c1, c2, fl, 1) == 0);
    assert(ppg_encode_chunk(raw, sizeof(raw), PPG_CODEC_DELTA2, 0, 0, 0, 1500, c1, c2, fl, 0) == 0);
    assert(ppg_decode_chunk(raw, 10, &hdr, d1, d2, df, PPG_CHUNK_MAX_SAMPLES) == -1);
    raw[0] = 'X';
    assert(ppg_decode_chunk(raw, 100, &hdr, d1, d2, df, PPG_CHUNK_MAX_SAMPLES) == -1);
}

static void emit_synthetic_session(const char *path)
{
    ppg_writer_t *w = ppg_writer_create();
    assert(w != NULL);

    /* Session part 1: 1800 samples in 150-sample (1s) batches (~2.4 -> 3 chunks) */
    assert(ppg_writer_open(w, path, false, PPG_FLAG_GEN1_OXY, 1500u) == 0);
    assert(ppg_writer_is_open(w));

    uint32_t b1[150], b2[150];
    uint8_t bf[150];
    int64_t t0 = 1796090000000000LL;

    for (uint32_t off = 0; off < 1800u; off += 150u) {
        for (uint16_t i = 0; i < 150u; i++)
            synth_sample(off + i, &b1[i], &b2[i], &bf[i]);
        int64_t bstart = t0 + ((int64_t)off * 1000000LL) / 150LL;
        assert(ppg_writer_push_batch(w, bstart, 1000000u, b1, b2, bf, 150u, 0u) == 0);
    }
    assert(ppg_writer_close(w) == 0);
    assert(!ppg_writer_is_open(w));

    /* Simulate 10-minute toilet break + resume append("ab") with 600 samples */
    assert(ppg_writer_open(w, path, true, PPG_FLAG_GEN1_OXY, 1500u) == 0);
    int64_t t_resume = t0 + 600000000LL;
    for (uint32_t off = 0; off < 600u; off += 150u) {
        for (uint16_t i = 0; i < 150u; i++)
            synth_sample(1800u + off + i, &b1[i], &b2[i], &bf[i]);
        uint16_t extra = (off == 450u) ? PPG_FLAG_FIFO_OVERFLOW : 0u;
        int64_t bstart = t_resume + ((int64_t)off * 1000000LL) / 150LL;
        assert(ppg_writer_push_batch(w, bstart, 1000000u, b1, b2, bf, 150u, extra) == 0);
    }
    assert(ppg_writer_close(w) == 0);
    ppg_writer_destroy(w);
}

static void test_streaming_resume_gap_and_truncation(void)
{
    const char *path = "/tmp/somnotrace_ppg_test.ppg.gz";
    emit_synthetic_session(path);

    int chunks = 0;
    uint32_t samples = 0, discont = 0, overflow = 0, base = 0;
    assert(verify_gz_file(path, false, &chunks, &samples, &discont, &overflow, &base) == 0);
    assert(samples == 2400u);
    /* Part 1: 750+750+300 (3 chunks); Part 2: 450 + overflow-split 150 (2 chunks) = 5 chunks */
    assert(chunks == 5);
    /* Chunk 0 (start), Chunk 3 (resume), Chunk 4 (overflow break) */
    assert(discont == 3u);
    assert(overflow == 1u);

    /* Compression efficiency vs uncompressed 9 B/sample (21,600 B) */
    uint8_t *raw = NULL;
    size_t gz_sz = read_all_bytes(path, &raw);
    free(raw);
    assert(gz_sz * 2u < 2400u * 9u);

    /* Append torn-tail garbage (simulating power cut mid-member) */
    FILE *f = fopen(path, "ab");
    assert(f != NULL);
    static const uint8_t garbage[] = {0x1F, 0x8B, 0x08, 0x00, 0xDE, 0xAD, 0xBE, 0xEF};
    assert(fwrite(garbage, 1, sizeof(garbage), f) == sizeof(garbage));
    fclose(f);

    /* Strict mode fails; recovery mode retains all 5 valid chunks / 2400 samples */
    assert(verify_gz_file(path, false, NULL, NULL, NULL, NULL, NULL) == -1);
    int r_chunks = 0;
    uint32_t r_samples = 0;
    assert(verify_gz_file(path, true, &r_chunks, &r_samples, NULL, NULL, NULL) == 0);
    assert(r_chunks == 5);
    assert(r_samples == 2400u);

    /* Gap detection while open (>1.5 s jump forces chunk split + DISCONTINUITY) */
    const char *gap_path = "/tmp/somnotrace_ppg_gap.ppg.gz";
    ppg_writer_t *w = ppg_writer_create();
    assert(w != NULL);
    assert(ppg_writer_open(w, gap_path, false, 0u, 1500u) == 0);
    uint32_t g1[50], g2[50];
    uint8_t gf[50];
    for (uint16_t i = 0; i < 50u; i++) synth_sample(i, &g1[i], &g2[i], &gf[i]);
    assert(ppg_writer_push_batch(w, 1000000000LL, 333333u, g1, g2, gf, 50u, 0u) == 0);
    for (uint16_t i = 0; i < 50u; i++) synth_sample(50u + i, &g1[i], &g2[i], &gf[i]);
    assert(ppg_writer_push_batch(w, 1005000000LL, 333333u, g1, g2, gf, 50u, 0u) == 0);
    assert(ppg_writer_close(w) == 0);
    ppg_writer_destroy(w);

    assert(verify_gz_file(gap_path, false, &chunks, &samples, &discont, &overflow, NULL) == 0);
    assert(chunks == 2);
    assert(samples == 100u);
    assert(discont == 2u);

    remove(path);
    remove(gap_path);
}

static void test_acc_chunk_codec_and_edge_cases(void)
{
    static int16_t ax[PPG_ACC_MAX_SAMPLES], ay[PPG_ACC_MAX_SAMPLES], az[PPG_ACC_MAX_SAMPLES];
    static int16_t dx[PPG_ACC_MAX_SAMPLES], dy[PPG_ACC_MAX_SAMPLES], dz[PPG_ACC_MAX_SAMPLES];
    static uint8_t raw[2048];
    ppg_chunk_hdr_t hdr;

    for (uint16_t i = 0; i < PPG_ACC_MAX_SAMPLES; i++)
        synth_acc(i, &ax[i], &ay[i], &az[i]);
    ax[0] = INT16_MIN;
    ax[1] = INT16_MAX;
    ay[0] = INT16_MAX;
    ay[1] = INT16_MIN;
    az[0] = -1;
    az[1] = 0;

    uint16_t counts[] = {1, 2, PPG_ACC_MAX_SAMPLES};
    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        uint16_t n = counts[ci];
        size_t len = ppg_encode_acc_chunk(raw, sizeof(raw),
                                          PPG_FLAG_DISCONTINUITY,
                                          1796090000000000LL, 10000000u, 100u,
                                          ax, ay, az, n);
        assert(len > PPG_CHUNK_HDR_SIZE);
        int dec = ppg_decode_acc_chunk(raw, len, &hdr, dx, dy, dz, PPG_ACC_MAX_SAMPLES);
        assert(dec == (int)len);
        assert(hdr.magic[0] == 'A' && hdr.magic[1] == 'C' &&
               hdr.magic[2] == 'C' && hdr.magic[3] == '1');
        assert(hdr.version == PPG_CHUNK_VERSION);
        assert(hdr.codec == PPG_CODEC_DELTA1);
        assert(hdr.sample_count == n);
        assert(hdr.nominal_hz_x10 == 100u);
        assert(memcmp(dx, ax, n * sizeof(int16_t)) == 0);
        assert(memcmp(dy, ay, n * sizeof(int16_t)) == 0);
        assert(memcmp(dz, az, n * sizeof(int16_t)) == 0);
    }

    assert(ppg_encode_acc_chunk(NULL, sizeof(raw), 0, 0, 0, 100, ax, ay, az, 1) == 0);
    assert(ppg_encode_acc_chunk(raw, 10, 0, 0, 0, 100, ax, ay, az, 1) == 0);
    assert(ppg_encode_acc_chunk(raw, sizeof(raw), 0, 0, 0, 100, ax, ay, az, 0) == 0);
    assert(ppg_decode_acc_chunk(raw, 10, &hdr, dx, dy, dz, PPG_ACC_MAX_SAMPLES) == -1);
    raw[0] = 'P';
    assert(ppg_decode_acc_chunk(raw, 100, &hdr, dx, dy, dz, PPG_ACC_MAX_SAMPLES) == -1);
}

static void emit_synthetic_acc_session(const char *path)
{
    ppg_writer_t *w = ppg_writer_create();
    assert(w != NULL);
    assert(ppg_writer_open(w, path, false, 0u, 1500u) == 0);

    uint32_t b1[150], b2[150];
    uint8_t bf[150];
    int16_t ax[10], ay[10], az[10];
    int64_t t0 = 1796090000000000LL;

    /* 900 PPG samples (6s) + 120 ACC samples (12s at 10Hz) across 1s/0.5s pushes */
    for (uint32_t s = 0; s < 6u; s++) {
        for (uint16_t i = 0; i < 150u; i++)
            synth_sample(s * 150u + i, &b1[i], &b2[i], &bf[i]);
        assert(ppg_writer_push_batch(w, t0 + (int64_t)s * 1000000LL, 1000000u,
                                     b1, b2, bf, 150u, 0u) == 0);
        for (uint16_t i = 0; i < 10u; i++)
            synth_acc(s * 10u + i, &ax[i], &ay[i], &az[i]);
        assert(ppg_writer_push_acc(w, t0 + (int64_t)s * 1000000LL, 1000000u,
                                   ax, ay, az, 10u, 0u) == 0);
    }
    assert(ppg_writer_close(w) == 0);

    /* Resume append with additional PPG + ACC */
    assert(ppg_writer_open(w, path, true, 0u, 1500u) == 0);
    int64_t t_res = t0 + 600000000LL;
    for (uint32_t s = 0; s < 6u; s++) {
        for (uint16_t i = 0; i < 150u; i++)
            synth_sample(900u + s * 150u + i, &b1[i], &b2[i], &bf[i]);
        assert(ppg_writer_push_batch(w, t_res + (int64_t)s * 1000000LL, 1000000u,
                                     b1, b2, bf, 150u, 0u) == 0);
        for (uint16_t i = 0; i < 10u; i++)
            synth_acc(60u + s * 10u + i, &ax[i], &ay[i], &az[i]);
        assert(ppg_writer_push_acc(w, t_res + (int64_t)s * 1000000LL, 1000000u,
                                   ax, ay, az, 10u, 0u) == 0);
    }
    assert(ppg_writer_close(w) == 0);
    ppg_writer_destroy(w);
}

static void test_interleaved_ppg_acc_and_truncation(void)
{
    const char *path = "/tmp/somnotrace_ppg_acc_test.ppg.gz";
    emit_synthetic_acc_session(path);

    int ppg_c = 0, acc_c = 0;
    uint32_t ppg_s = 0, acc_s = 0;
    assert(verify_gz_file_ex(path, false, &ppg_c, &ppg_s, &acc_c, &acc_s,
                             NULL, NULL, NULL) == 0);
    assert(ppg_s == 1800u);
    assert(acc_s == 120u);
    assert(ppg_c == 4);  /* 750+150 (part 1) + 750+150 (part 2) */
    assert(acc_c == 2);  /* 60 (part 1) + 60 (part 2) */

    remove(path);
}

static void test_batched_24kb_gzip_members(void)
{
    const char *path = "/tmp/somnotrace_ppg_batch24k.ppg.gz";
    remove(path);

    ppg_writer_t *w = ppg_writer_create();
    assert(w != NULL);
    assert(ppg_writer_open(w, path, false, 0u, 2000u) == 0);

    uint32_t b1[200], b2[200];
    uint8_t bf[200];
    int16_t ax[20], ay[20], az[20];
    int64_t t0 = 1796090000000000LL;

    /* Feed 45 s at 200 Hz (45 * 200 = 9000 samples -> 12 PPG blocks + 5 ACC blocks = 17 blocks).
     * With 24 KB SNTv4 batching, disk flushes happen only a handful of times instead of 17. */
    uint32_t flushes = 0;
    long prev_sz = 0;
    for (uint32_t sec = 0; sec < 45u; sec++) {
        for (uint16_t i = 0; i < 200u; i++)
            synth_sample(sec * 200u + i, &b1[i], &b2[i], &bf[i]);
        assert(ppg_writer_push_batch(w, t0 + (int64_t)sec * 1000000LL, 1000000u,
                                     b1, b2, bf, 200u, 0u) == 0);
        for (uint16_t i = 0; i < 10u; i++)
            synth_acc(sec * 10u + i, &ax[i], &ay[i], &az[i]);
        assert(ppg_writer_push_acc(w, t0 + (int64_t)sec * 1000000LL, 1000000u,
                                   ax, ay, az, 10u, 0u) == 0);
        FILE *tf = fopen(path, "rb");
        if (tf) {
            fseek(tf, 0, SEEK_END);
            long cur_sz = ftell(tf);
            fclose(tf);
            if (cur_sz > prev_sz) {
                flushes++;
                prev_sz = cur_sz;
            }
        }
    }
    assert(ppg_writer_close(w) == 0);
    ppg_writer_destroy(w);

    FILE *tf = fopen(path, "rb");
    assert(tf != NULL);
    fseek(tf, 0, SEEK_END);
    long final_sz = ftell(tf);
    fclose(tf);
    if (final_sz > prev_sz) flushes++;
    assert(flushes >= 1u && flushes <= 4u);

    int ppg_c = 0, acc_c = 0;
    uint32_t ppg_s = 0, acc_s = 0;
    assert(verify_gz_file_ex(path, false, &ppg_c, &ppg_s, &acc_c, &acc_s,
                             NULL, NULL, NULL) == 0);
    assert(ppg_s == 9000u);
    assert(acc_s == 450u);
    assert(ppg_c == 12);
    remove(path);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--emit") == 0) {
        emit_synthetic_session(argv[2]);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--emit-acc") == 0) {
        emit_synthetic_acc_session(argv[2]);
        return 0;
    }
    test_chunk_codec_lossless_and_edge_cases();
    test_streaming_resume_gap_and_truncation();
    test_acc_chunk_codec_and_edge_cases();
    test_interleaved_ppg_acc_and_truncation();
    test_batched_24kb_gzip_members();
    printf("ppg_writer_test: ALL PASSED\n");
    return 0;
}
