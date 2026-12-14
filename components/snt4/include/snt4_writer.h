/*
 * SomnoTrace - SNTv4 append-only streaming container writer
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

typedef struct snt4_writer snt4_writer_t;

/* Open an SNTv4 container file.
 * If append=true and the file exists, validates/truncates any torn tail first
 * and appends new gzip members after existing ones without writing a second
 * SNT4 preamble. */
snt4_writer_t *snt4_writer_open(const char *path, bool append);

/* True when opened on a brand-new (or empty/truncated) file that expects SCHEMA records. */
bool snt4_writer_is_fresh(const snt4_writer_t *w);

/* Append a SCHEMA record (UTF-8 JSON string). flags may include SNT4_SCHEMA_FLAG_REPLACE. */
int snt4_writer_write_schema(snt4_writer_t *w, uint16_t stream_id, uint8_t flags,
                             const char *schema_json);

/* Append an encoded DATA_BLOCK record. Flushes prior staged records first if
 * adding this record would exceed the target member batch size, ensuring every
 * TLV sits wholly inside a single gzip member. */
int snt4_writer_write_block(snt4_writer_t *w, uint16_t stream_id,
                            int64_t start_epoch_us, uint64_t duration_us,
                            uint32_t n_samples, uint16_t block_flags,
                            uint8_t default_enc,
                            const snt4_channel_desc_t *channels,
                            const void *const *ch_ptrs, int n_channels);

/* Append an EVENT_BLOCK record (UTF-8 JSONL payload). */
int snt4_writer_write_events(snt4_writer_t *w, uint16_t stream_id,
                             const char *jsonl, size_t len);

/* Append a META record (UTF-8 JSON object, stream_id=0). */
int snt4_writer_write_meta(snt4_writer_t *w, const char *meta_json);

/* Append a SUMMARY record (UTF-8 JSON object, stream_id=0). */
int snt4_writer_write_summary(snt4_writer_t *w, const char *summary_json);

/* Flush all staged records as one complete RFC 1952 gzip member. */
int snt4_writer_flush(snt4_writer_t *w, bool do_fsync);

/* Number of uncompressed bytes currently staged in the open gzip member. */
size_t snt4_writer_staged_len(const snt4_writer_t *w);

/* Flush, fsync, close file handle, and free writer state. */
int snt4_writer_close(snt4_writer_t *w);

#ifdef __cplusplus
}
#endif
