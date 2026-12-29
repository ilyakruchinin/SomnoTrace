/*
 * SomnoTrace - SNTv4 container format constants and core types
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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SNT4_MAGIC_U32          0x34544E53u /* "SNT4" LE */
#define SNT4_VERSION            1u
#define SNT4_PREAMBLE_SIZE      8u
#define SNT4_TLV_HDR_SIZE       8u
#define SNT4_DATA_HDR_SIZE      24u

#define SNT2_MAGIC_U32          0x534E5442u /* "SNTB" LE */
#define SNT3_MAGIC_U32          0x33544E53u /* "SNT3" LE */
#define SNT4_SST1_MAGIC_U32     0x31545353u /* "SST1" LE */

#define SNT4_REC_SCHEMA         0x01u
#define SNT4_REC_DATA_BLOCK     0x02u
#define SNT4_REC_EVENT_BLOCK    0x03u
#define SNT4_REC_META           0x04u
#define SNT4_REC_SUMMARY        0x05u

#define SNT4_SCHEMA_FLAG_REPLACE 0x01u

#define SNT4_BLOCK_DISCONTINUITY  (1u << 0)
#define SNT4_BLOCK_FIFO_OVERFLOW  (1u << 1)
#define SNT4_BLOCK_CLOCK_UNSYNCED (1u << 2)
/* Live CPAP only. Every row in this block represents lost StreamData. */
#define SNT4_BLOCK_TRANSPORT_GAP  (1u << 3)

#define SNT4_ENC_RAW                 0u
#define SNT4_ENC_PLANAR_DELTA_VARINT 1u
#define SNT4_ENC_PLANAR_DELTA_SHUFFLE 2u
#define SNT4_ENC_PLANAR_DELTA2_VARINT 3u

#define SNT4_MAX_CHANNELS       20
#define SNT4_MAX_STREAMS        16
#define SNT4_FLUSH_TARGET_BYTES 24576u

typedef enum {
    SNT_FILE_UNKNOWN = 0,
    SNT_FILE_V1,
    SNT_FILE_V2,
    SNT_FILE_V3,
    SNT_FILE_V4,
    SNT_FILE_SST1,
} snt_file_fmt_t;

typedef enum {
    SNT4_DTYPE_I8 = 0,
    SNT4_DTYPE_U8,
    SNT4_DTYPE_I16,
    SNT4_DTYPE_U16,
    SNT4_DTYPE_I32,
    SNT4_DTYPE_U32,
    SNT4_DTYPE_I64,
    SNT4_DTYPE_U64,
    SNT4_DTYPE_F32,
} snt4_dtype_t;

typedef struct {
    char         name[32];
    char         unit[16];
    snt4_dtype_t dtype;
    double       scale;
    double       offset;
    int64_t      missing;
    bool         has_missing;
    int16_t      encoding_override; /* -1 = inherit block encoding */
} snt4_channel_desc_t;

typedef struct {
    int64_t  start_epoch_us;
    uint64_t duration_us;
    uint32_t n_samples;
    uint16_t block_flags;
    uint8_t  encoding;
    uint8_t  reserved;
} snt4_data_block_hdr_t;

typedef struct {
    int64_t from_us;
    int64_t to_us;
    int64_t offset_us;
} snt4_time_adj_t;

#ifdef __cplusplus
}
#endif
