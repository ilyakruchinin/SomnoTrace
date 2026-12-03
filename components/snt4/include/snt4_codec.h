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

#pragma once

#include "snt4.h"

#ifdef __cplusplus
extern "C" {
#endif

size_t snt4_dtype_size(snt4_dtype_t dt);
const char *snt4_dtype_name(snt4_dtype_t dt);
bool snt4_dtype_from_name(const char *name, snt4_dtype_t *out);

void snt4_write_u16_le(uint8_t *p, uint16_t v);
void snt4_write_u32_le(uint8_t *p, uint32_t v);
void snt4_write_u64_le(uint8_t *p, uint64_t v);
void snt4_write_i64_le(uint8_t *p, int64_t v);

uint16_t snt4_read_u16_le(const uint8_t *p);
uint32_t snt4_read_u32_le(const uint8_t *p);
uint64_t snt4_read_u64_le(const uint8_t *p);
int64_t  snt4_read_i64_le(const uint8_t *p);

/* Worst-case encoded byte bound for a single channel plane. */
size_t snt4_plane_max_bytes(uint8_t enc, snt4_dtype_t dt, uint32_t n_samples);

/* Encode n_samples of a single contiguous typed channel array.
 * Returns encoded byte length, or 0 on error / insufficient out_cap. */
size_t snt4_encode_plane(uint8_t *out, size_t out_cap,
                         uint8_t enc, snt4_dtype_t dt,
                         const void *samples, uint32_t n_samples);

/* Decode one channel plane from `in[0..in_len)`.
 * If `samples_out` is NULL, validates/skips the plane and still sets *consumed_out.
 * Returns 0 on success, -1 on truncated or corrupt encoding. */
int snt4_decode_plane(const uint8_t *in, size_t in_len, size_t *consumed_out,
                      uint8_t enc, snt4_dtype_t dt,
                      void *samples_out, uint32_t n_samples);

/* Encode a full DATA_BLOCK payload (24-byte header + planar encoded channels).
 * Returns payload byte length, or 0 on error / insufficient out_cap. */
size_t snt4_encode_block_payload(uint8_t *out, size_t out_cap,
                                 int64_t start_epoch_us, uint64_t duration_us,
                                 uint32_t n_samples, uint16_t block_flags,
                                 uint8_t default_enc,
                                 const snt4_channel_desc_t *channels,
                                 const void *const *ch_ptrs, int n_channels);

/* Unpack the 24-byte DATA_BLOCK header only. Returns 0 on success, -1 on error. */
int snt4_decode_block_header(const uint8_t *payload, size_t payload_len,
                             snt4_data_block_hdr_t *hdr_out);

/* Decode an entire DATA_BLOCK payload into `out_ptrs[0..n_channels-1]`.
 * Individual entries in `out_ptrs` may be NULL to skip storing that channel.
 * Returns 0 on success, -1 on bounds/codec error. */
int snt4_decode_block_payload(const uint8_t *payload, size_t payload_len,
                              snt4_data_block_hdr_t *hdr_out,
                              const snt4_channel_desc_t *channels,
                              void **out_ptrs, int n_channels);

#ifdef __cplusplus
}
#endif
