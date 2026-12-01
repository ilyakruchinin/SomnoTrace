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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PPG_CHUNK_MAGIC_0    'P'
#define PPG_CHUNK_MAGIC_1    'P'
#define PPG_CHUNK_MAGIC_2    'G'
#define PPG_CHUNK_MAGIC_3    '1'
#define PPG_ACC_MAGIC_0      'A'
#define PPG_ACC_MAGIC_1      'C'
#define PPG_ACC_MAGIC_2      'C'
#define PPG_ACC_MAGIC_3      '1'
#define PPG_CHUNK_VERSION    1u
#define PPG_CHUNK_HDR_SIZE   24u
#define PPG_CHUNK_MAX_SAMPLES 750u  /* ~5 s at 150 Hz */
#define PPG_ACC_MAX_SAMPLES   100u  /* ~10 s at 10 Hz delivered rate */

#define PPG_CODEC_DELTA1     1u     /* planar 1st-order delta + ZigZag-varint */
#define PPG_CODEC_DELTA2     2u     /* planar 2nd-order delta + ZigZag-varint */

#define PPG_FLAG_DISCONTINUITY  (1u << 0)  /* start of session / resume / gap */
#define PPG_FLAG_FIFO_OVERFLOW  (1u << 1)  /* ring hit packet cap without full drain */
#define PPG_FLAG_GEN1_OXY       (1u << 2)  /* Gen1 (0x1C); clear = Gen2 OxyII (0x05) */
#define PPG_FLAG_CLOCK_UNSYNCED (1u << 3)  /* unsynced wall clock when recorded */

/* Uncompressed chunk header (24 bytes, little-endian). */
typedef struct __attribute__((packed)) {
    char     magic[4];         /* "PPG1"                                */
    uint8_t  version;          /* PPG_CHUNK_VERSION (1)                 */
    uint8_t  codec;            /* PPG_CODEC_DELTA1 or PPG_CODEC_DELTA2  */
    uint16_t flags;            /* PPG_FLAG_* bitmask                    */
    int64_t  start_epoch_us;   /* UTC Unix timestamp of sample 0 (us)   */
    uint32_t duration_us;      /* total elapsed span for N samples (us) */
    uint16_t sample_count;     /* N (1..PPG_CHUNK_MAX_SAMPLES)          */
    uint16_t nominal_hz_x10;   /* nominal sample rate * 10 (e.g. 1500)  */
} ppg_chunk_hdr_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(ppg_chunk_hdr_t) == PPG_CHUNK_HDR_SIZE,
               "ppg_chunk_hdr_t must be exactly 24 bytes");
#endif

/* Pure chunk encoder (uncompressed PPG1 payload, host-testable).
 * Returns encoded byte length, or 0 on invalid args / insufficient out_cap. */
size_t ppg_encode_chunk(uint8_t *out, size_t out_cap,
                        uint8_t codec, uint16_t flags,
                        int64_t start_epoch_us, uint32_t duration_us,
                        uint16_t nominal_hz_x10,
                        const uint32_t *ch1, const uint32_t *ch2,
                        const uint8_t *sample_flags, uint16_t count);

/* Pure chunk decoder (uncompressed PPG1 payload, host-testable).
 * Returns consumed byte count on success, or -1 on format/bounds error. */
int ppg_decode_chunk(const uint8_t *in, size_t in_len,
                     ppg_chunk_hdr_t *hdr_out,
                     uint32_t *ch1_out, uint32_t *ch2_out,
                     uint8_t *flags_out, uint16_t max_samples);

/* Pure chunk encoder (uncompressed ACC1 3-axis int16 payload, host-testable).
 * Returns encoded byte length, or 0 on invalid args / insufficient out_cap. */
size_t ppg_encode_acc_chunk(uint8_t *out, size_t out_cap,
                            uint16_t flags,
                            int64_t start_epoch_us, uint32_t duration_us,
                            uint16_t nominal_hz_x10,
                            const int16_t *ax, const int16_t *ay, const int16_t *az,
                            uint16_t count);

/* Pure chunk decoder (uncompressed ACC1 3-axis int16 payload, host-testable).
 * Returns consumed byte count on success, or -1 on format/bounds error. */
int ppg_decode_acc_chunk(const uint8_t *in, size_t in_len,
                         ppg_chunk_hdr_t *hdr_out,
                         int16_t *ax_out, int16_t *ay_out, int16_t *az_out,
                         uint16_t max_samples);

typedef struct ppg_writer ppg_writer_t;

/* Allocate/free writer state (PSRAM-backed on ESP32-S3). */
ppg_writer_t *ppg_writer_create(void);
void ppg_writer_destroy(ppg_writer_t *w);

/* Open a .ppg.gz file for streaming multi-member gzip output.
 * When append=true, appends new gzip members after existing ones and marks the
 * next chunk with PPG_FLAG_DISCONTINUITY. Returns 0 on success, -1 on error. */
int ppg_writer_open(ppg_writer_t *w, const char *path, bool append,
                    uint16_t base_flags, uint16_t nominal_hz_x10);

/* Buffer a batch of raw 2-channel PPG samples spanning [batch_start_us,
 * batch_start_us + batch_duration_us). Flushes complete gzip members as needed.
 * Returns 0 on success, -1 on I/O or compression error. */
int ppg_writer_push_batch(ppg_writer_t *w,
                          int64_t batch_start_us, uint32_t batch_duration_us,
                          const uint32_t *ch1, const uint32_t *ch2,
                          const uint8_t *sample_flags, uint16_t count,
                          uint16_t extra_flags);

/* Buffer a batch of 3-axis accelerometer samples (signed 16-bit raw counts)
 * spanning [batch_start_us, batch_start_us + batch_duration_us).
 * Flushes independent ACC1 gzip members alongside PPG1 inside the same stream.
 * Returns 0 on success, -1 on I/O or compression error. */
int ppg_writer_push_acc(ppg_writer_t *w,
                        int64_t batch_start_us, uint32_t batch_duration_us,
                        const int16_t *ax, const int16_t *ay, const int16_t *az,
                        uint16_t count, uint16_t extra_flags);

/* Flush any buffered samples as one gzip member (and optionally fsync). */
int ppg_writer_flush(ppg_writer_t *w, bool do_fsync);

/* Flush buffered samples, fsync, and close the file handle (keeps writer alive
 * for reuse). Returns 0 on clean flush+close, -1 if an error occurred. */
int ppg_writer_close(ppg_writer_t *w);

bool ppg_writer_is_open(const ppg_writer_t *w);
uint32_t ppg_writer_chunks_written(const ppg_writer_t *w);

#ifdef __cplusplus
}
#endif
