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

/* Decompress concatenated RFC 1952 gzip members via zlib (16 + MAX_WBITS),
 * stopping on torn tail if allow_truncated=true. */
static int verify_gz_file(const char *path, bool allow_truncated,
                          int *chunks_out, uint32_t *samples_out,
                          uint32_t *discont_out, uint32_t *overflow_out,
                          uint32_t *expected_idx_base)
{
    uint8_t *gz = NULL;
    size_t gz_len = read_all_bytes(path, &gz);
    size_t pos = 0;
    int chunks = 0;
    uint32_t samples = 0, discont = 0, overflow = 0;

    static uint8_t member_buf[16384];
    static uint32_t dec1[PPG_CHUNK_MAX_SAMPLES];
    static uint32_t dec2[PPG_CHUNK_MAX_SAMPLES];
    static uint8_t decf[PPG_CHUNK_MAX_SAMPLES];

    while (pos < gz_len) {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        assert(inflateInit2(&zs, 16 + MAX_WBITS) == Z_OK);
        zs.next_in = gz + pos;
        zs.avail_in = (uInt)(gz_len - pos);
        zs.next_out = member_buf;
        zs.avail_out = sizeof(member_buf);

        int rc = inflate(&zs, Z_FINISH);
        size_t out_len = zs.total_out;
        size_t consumed = zs.total_in;
        inflateEnd(&zs);

        if (rc != Z_STREAM_END) {
            if (allow_truncated)
                break;
            free(gz);
            return -1;
        }
        assert(consumed > 0);
        pos += consumed;

        size_t off = 0;
        while (off < out_len) {
            ppg_chunk_hdr_t hdr;
            int used = ppg_decode_chunk(member_buf + off, out_len - off,
                                        &hdr, dec1, dec2, decf,
                                        PPG_CHUNK_MAX_SAMPLES);
            assert(used > 0);
            if (hdr.flags & PPG_FLAG_DISCONTINUITY) discont++;
            if (hdr.flags & PPG_FLAG_FIFO_OVERFLOW) overflow++;

            for (uint16_t i = 0; i < hdr.sample_count; i++) {
                uint32_t exp1, exp2;
                uint8_t expf;
                uint32_t gidx = expected_idx_base ? (expected_idx_base[0] + samples + i) : (samples + i);
                synth_sample(gidx, &exp1, &exp2, &expf);
                assert(dec1[i] == exp1);
                assert(dec2[i] == exp2);
                assert(decf[i] == expf);
            }
            samples += hdr.sample_count;
            chunks++;
            off += (size_t)used;
        }
    }

    free(gz);
    if (chunks_out) *chunks_out = chunks;
    if (samples_out) *samples_out = samples;
    if (discont_out) *discont_out = discont;
    if (overflow_out) *overflow_out = overflow;
    return 0;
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

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--emit") == 0) {
        emit_synthetic_session(argv[2]);
        return 0;
    }
    test_chunk_codec_lossless_and_edge_cases();
    test_streaming_resume_gap_and_truncation();
    printf("ppg_writer_test: ALL PASSED\n");
    return 0;
}
