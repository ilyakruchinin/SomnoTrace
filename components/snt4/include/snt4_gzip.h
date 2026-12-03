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

#pragma once

#include "snt4.h"
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Compress raw[0..raw_len) into one complete RFC 1952 gzip member inside out[0..out_cap).
 * Thread-safe: serialised by a shared mutex protecting the single PSRAM compressor. */
bool snt4_gzip_compress_member(const uint8_t *raw, size_t raw_len,
                               uint8_t *out, size_t out_cap, size_t *out_len);

/* Compress raw[0..raw_len) as one complete RFC 1952 gzip member and write it to f.
 * Thread-safe and uses a bounded PSRAM temporary output buffer. */
bool snt4_gzip_write_member(FILE *f, const uint8_t *raw, size_t raw_len);

/* Streaming multi-member RFC 1952 gunzip reader. */
typedef struct snt4_gz_stream snt4_gz_stream_t;

snt4_gz_stream_t *snt4_gz_open(const char *path);

/* Read up to `len` uncompressed bytes across concatenated gzip members.
 * Returns bytes read (>0), 0 on clean EOF at a verified member boundary, or -1 on error. */
int snt4_gz_read(snt4_gz_stream_t *gz, void *buf, size_t len);

/* Returns true if the stream hit a CRC/ISIZE/truncation error before clean EOF. */
bool snt4_gz_had_error(const snt4_gz_stream_t *gz);

void snt4_gz_close(snt4_gz_stream_t *gz);

/* Walk concatenated gzip members on disk and truncate any broken trailing member.
 * Returns 0 on success (file clean or successfully truncated), -1 on I/O/header error. */
int snt4_truncate_torn_tail(const char *path, uint64_t *bytes_trimmed_out);

/* Probe file magic (handles both gzip-wrapped SNT4 and uncompressed legacy formats). */
snt_file_fmt_t snt4_detect_file_format(const char *path);

/* Quick 2-byte gzip header check (used by HTTP servers for Content-Encoding: gzip). */
bool snt4_file_is_gzip(const char *path);

#ifdef __cplusplus
}
#endif
