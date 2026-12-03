/*
 * SomnoTrace - SNTv4 streaming container reader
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

#define SNT4_MAX_TIME_ADJUSTMENTS 32

typedef struct {
    uint16_t             stream_id;
    char                 stream_type[40];
    char                 source[40];
    bool                 is_sparse;
    int64_t              period_num_us;
    int64_t              period_den;
    uint8_t              default_encoding;
    int                  n_channels;
    snt4_channel_desc_t  channels[SNT4_MAX_CHANNELS];
    uint32_t             replace_gen;
    char                *raw_json; /* owned copy of latest SCHEMA JSON */
} snt4_stream_info_t;

typedef enum {
    SNT4_ITER_ERR = -1,
    SNT4_ITER_EOF = 0,
    SNT4_ITER_SCHEMA = 1,
    SNT4_ITER_DATA_BLOCK = 2,
    SNT4_ITER_EVENT_BLOCK = 3,
    SNT4_ITER_META = 4,
    SNT4_ITER_SUMMARY = 5,
    SNT4_ITER_UNKNOWN = 6,
} snt4_iter_status_t;

typedef struct {
    uint8_t                   type;
    uint8_t                   flags;
    uint16_t                  stream_id;
    uint32_t                  payload_len;
    const uint8_t            *payload; /* NUL-terminated for JSON records; valid until next call */
    snt4_data_block_hdr_t     block;
    const snt4_stream_info_t *stream;
} snt4_record_t;

typedef struct snt4_reader snt4_reader_t;

snt4_reader_t *snt4_reader_open(const char *path);
void snt4_reader_close(snt4_reader_t *r);

/* Advance to next TLV record. */
snt4_iter_status_t snt4_reader_next(snt4_reader_t *r, snt4_record_t *out);

/* True if gunzip/framing hit an error before clean EOF. */
bool snt4_reader_had_error(const snt4_reader_t *r);

/* Schema & channel lookup (always by semantic stream_type & channel name). */
const snt4_stream_info_t *snt4_reader_find_stream(const snt4_reader_t *r, uint16_t stream_id);
const snt4_stream_info_t *snt4_reader_find_stream_by_type(const snt4_reader_t *r, const char *stream_type);
int snt4_stream_find_channel(const snt4_stream_info_t *s, const char *name);

/* Incremental clock-drift adjustments collected from META records. */
int snt4_reader_time_adjustments(const snt4_reader_t *r, const snt4_time_adj_t **out);
int64_t snt4_reader_adjust_us(const snt4_reader_t *r, int64_t raw_us);

/* Decode selected named channels from a DATA_BLOCK record into caller planar buffers
 * (each non-NULL out_ptrs[i] receives n_samples elements in that channel's native dtype).
 * If a requested channel is absent from schema, returns -1 unless optional is handled by caller. */
int snt4_reader_decode_channels(const snt4_record_t *rec,
                                const char *const *want_names,
                                void **out_ptrs,
                                int n_want);

/* Decode all channels of a DATA_BLOCK using channel order from schema into `out_ptrs[0..schema->n_channels-1]`. */
int snt4_reader_decode_all(const snt4_record_t *rec, void **out_ptrs, int max_channels);

#ifdef __cplusplus
}
#endif
