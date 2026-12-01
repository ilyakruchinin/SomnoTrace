#!/usr/bin/env python3
# SomnoTrace - Sample decoder for lossless multi-member .ppg.gz (PPG1) files
# Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
#
# This file is part of SomnoTrace.
#
# SomnoTrace is free software: you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free
# Software Foundation, either version 3 of the License, or (at your option)
# any later version.
#
# SomnoTrace is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
# FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
# more details.
#
# You should have received a copy of the GNU General Public License along
# with this program. If not, see <https://www.gnu.org/licenses/>.
#
# ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
# attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
# (https://github.com/ilyakruchinin)." See the NOTICE file for details.

"""Sample decoder for SomnoTrace PPG1 multi-member .ppg.gz recordings.

Reads concatenated RFC 1952 gzip members containing PPG1 binary chunks
(delta1/delta2 + ZigZag-varint planar dual-channel optical IR/Red PPG),
preserving discontinuities across pauses/reconnects and recovering all intact
chunks prior to any truncated tail caused by power loss.

Usage:
  python3 scripts/ppg_decoder.py recording.ppg.gz --json-summary
  python3 scripts/ppg_decoder.py recording.ppg.gz --csv out.csv
"""

from __future__ import annotations

import argparse
import csv
import dataclasses
import json
import struct
import sys
import zlib
from pathlib import Path
from typing import Iterator

PPG_MAGIC = b"PPG1"
ACC_MAGIC = b"ACC1"
PPG_HDR_STRUCT = struct.Struct("<4sBBHqIHH")  # 24 bytes
PPG_CODEC_DELTA1 = 1
PPG_CODEC_DELTA2 = 2

PPG_FLAG_DISCONTINUITY = 1 << 0
PPG_FLAG_FIFO_OVERFLOW = 1 << 1
PPG_FLAG_GEN1_OXY = 1 << 2
PPG_FLAG_CLOCK_UNSYNCED = 1 << 3


@dataclasses.dataclass
class PpgChunk:
    chunk_idx: int
    version: int
    codec: int
    flags: int
    start_epoch_us: int
    duration_us: int
    nominal_hz_x10: int
    ch1: list[int]
    ch2: list[int]
    sample_flags: list[int]

    @property
    def sample_count(self) -> int:
        return len(self.ch1)

    @property
    def is_gen1(self) -> bool:
        return bool(self.flags & PPG_FLAG_GEN1_OXY)

    @property
    def is_discontinuity(self) -> bool:
        return bool(self.flags & PPG_FLAG_DISCONTINUITY)

    def sample_timestamps_us(self) -> list[int]:
        n = len(self.ch1)
        if n <= 0:
            return []
        return [
            self.start_epoch_us + (self.duration_us * k) // n
            for k in range(n)
        ]


@dataclasses.dataclass
class AccChunk:
    chunk_idx: int
    version: int
    codec: int
    flags: int
    start_epoch_us: int
    duration_us: int
    nominal_hz_x10: int
    ax: list[int]
    ay: list[int]
    az: list[int]

    @property
    def sample_count(self) -> int:
        return len(self.ax)

    @property
    def is_discontinuity(self) -> bool:
        return bool(self.flags & PPG_FLAG_DISCONTINUITY)

    def sample_timestamps_us(self) -> list[int]:
        n = len(self.ax)
        if n <= 0:
            return []
        return [
            self.start_epoch_us + (self.duration_us * k) // n
            for k in range(n)
        ]


def _read_uvarint32(buf: bytes, pos: int) -> tuple[int, int]:
    val = 0
    for shift in range(0, 35, 7):
        if pos >= len(buf):
            raise ValueError("Truncated varint in PPG1 payload")
        b = buf[pos]
        pos += 1
        if shift == 28 and (b & 0xF0) != 0:
            raise ValueError("Varint overflow (>32 bits) in PPG1 payload")
        val |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return val, pos
    raise ValueError("Unterminated varint in PPG1 payload")


def _zz32_decode(zz: int) -> int:
    return ((zz >> 1) ^ (-(zz & 1))) & 0xFFFFFFFF


def _decode_channel(buf: bytes, pos: int, codec: int, count: int) -> tuple[list[int], int]:
    if pos + 4 > len(buf):
        raise ValueError("Truncated channel seed in PPG1 payload")
    prev = struct.unpack_from("<I", buf, pos)[0]
    pos += 4
    out = [prev]
    prev_d1 = 0
    for i in range(1, count):
        zz, pos = _read_uvarint32(buf, pos)
        diff = _zz32_decode(zz)
        d1 = (prev_d1 + diff) & 0xFFFFFFFF if (codec == PPG_CODEC_DELTA2 and i >= 2) else diff
        prev = (prev + d1) & 0xFFFFFFFF
        out.append(prev)
        prev_d1 = d1
    return out, pos


def _decode_acc_channel(buf: bytes, pos: int, count: int) -> tuple[list[int], int]:
    if pos + 2 > len(buf):
        raise ValueError("Truncated channel seed in ACC1 payload")
    prev = struct.unpack_from("<h", buf, pos)[0]
    pos += 2
    out = [prev]
    for _ in range(1, count):
        zz, pos = _read_uvarint32(buf, pos)
        u32 = _zz32_decode(zz)
        diff = u32 - 0x100000000 if (u32 & 0x80000000) else u32
        val = prev + diff
        if val < -32768 or val > 32767:
            raise ValueError(f"ACC1 sample out of int16 range: {val}")
        out.append(val)
        prev = val
    return out, pos


def decode_acc1_chunk(raw: bytes, chunk_idx: int = 0) -> tuple[AccChunk, int]:
    """Decode one uncompressed ACC1 chunk from bytes; returns (AccChunk, consumed)."""
    if len(raw) < PPG_HDR_STRUCT.size:
        raise ValueError(f"ACC1 chunk too short ({len(raw)} < {PPG_HDR_STRUCT.size})")
    magic, ver, codec, flags, start_us, dur_us, cnt, hz10 = PPG_HDR_STRUCT.unpack_from(raw, 0)
    if magic != ACC_MAGIC:
        raise ValueError(f"Bad ACC1 magic: {magic!r}")
    if ver != 1:
        raise ValueError(f"Unsupported ACC1 version: {ver}")
    if codec != PPG_CODEC_DELTA1:
        raise ValueError(f"Unsupported ACC1 codec: {codec}")
    if cnt == 0:
        raise ValueError("ACC1 chunk has sample_count == 0")

    pos = PPG_HDR_STRUCT.size
    ax, pos = _decode_acc_channel(raw, pos, cnt)
    ay, pos = _decode_acc_channel(raw, pos, cnt)
    az, pos = _decode_acc_channel(raw, pos, cnt)
    return (
        AccChunk(
            chunk_idx=chunk_idx,
            version=ver,
            codec=codec,
            flags=flags,
            start_epoch_us=start_us,
            duration_us=dur_us,
            nominal_hz_x10=hz10,
            ax=ax,
            ay=ay,
            az=az,
        ),
        pos,
    )


def decode_ppg1_chunk(raw: bytes, chunk_idx: int = 0) -> tuple[PpgChunk, int]:
    """Decode one uncompressed PPG1 chunk from bytes; returns (PpgChunk, consumed)."""
    if len(raw) < PPG_HDR_STRUCT.size:
        raise ValueError(f"Chunk too short ({len(raw)} < {PPG_HDR_STRUCT.size})")
    magic, ver, codec, flags, start_us, dur_us, cnt, hz10 = PPG_HDR_STRUCT.unpack_from(raw, 0)
    if magic != PPG_MAGIC:
        raise ValueError(f"Bad PPG1 magic: {magic!r}")
    if ver != 1:
        raise ValueError(f"Unsupported PPG1 version: {ver}")
    if codec not in (PPG_CODEC_DELTA1, PPG_CODEC_DELTA2):
        raise ValueError(f"Unsupported PPG1 codec: {codec}")
    if cnt == 0:
        raise ValueError("PPG1 chunk has sample_count == 0")

    pos = PPG_HDR_STRUCT.size
    ch1, pos = _decode_channel(raw, pos, codec, cnt)
    ch2, pos = _decode_channel(raw, pos, codec, cnt)
    if pos + cnt > len(raw):
        raise ValueError("Truncated sample_flags in PPG1 payload")
    sflags = list(raw[pos : pos + cnt])
    pos += cnt
    return (
        PpgChunk(
            chunk_idx=chunk_idx,
            version=ver,
            codec=codec,
            flags=flags,
            start_epoch_us=start_us,
            duration_us=dur_us,
            nominal_hz_x10=hz10,
            ch1=ch1,
            ch2=ch2,
            sample_flags=sflags,
        ),
        pos,
    )


def iter_ppg_gz_members(data: bytes, strict: bool = False) -> tuple[list[bytes], bool]:
    """Split and decompress concatenated RFC 1952 gzip members.

    Returns (decompressed_members, truncated_tail). If strict=False, any
    incomplete/corrupted final member (e.g. from power loss mid-write) stops
    decoding gracefully after all intact prior members.
    """
    members: list[bytes] = []
    pos = 0
    n = len(data)
    while pos < n:
        d = zlib.decompressobj(16 + zlib.MAX_WBITS)
        try:
            out = d.decompress(data[pos:])
            out += d.flush()
        except zlib.error:
            if strict:
                raise
            return members, True
        if not d.eof:
            if strict:
                raise EOFError("Truncated trailing gzip member")
            return members, True
        members.append(out)
        consumed = (n - pos) - len(d.unused_data)
        if consumed <= 0:
            if strict:
                raise ValueError("Zero-byte gzip progression")
            return members, True
        pos += consumed
    return members, False


def decode_ppg_gz_stream(data: bytes, strict: bool = False) -> tuple[list[PpgChunk], list[AccChunk], bool]:
    """Decode all intact PPG1 and ACC1 chunks from .ppg.gz file bytes."""
    members, truncated = iter_ppg_gz_members(data, strict=strict)
    ppg_chunks: list[PpgChunk] = []
    acc_chunks: list[AccChunk] = []
    ppg_idx = 0
    acc_idx = 0
    for member in members:
        off = 0
        while off < len(member):
            magic = member[off : off + 4]
            try:
                if magic == PPG_MAGIC:
                    chunk, used = decode_ppg1_chunk(member[off:], chunk_idx=ppg_idx)
                    ppg_chunks.append(chunk)
                    ppg_idx += 1
                elif magic == ACC_MAGIC:
                    achunk, used = decode_acc1_chunk(member[off:], chunk_idx=acc_idx)
                    acc_chunks.append(achunk)
                    acc_idx += 1
                else:
                    raise ValueError(f"Unknown chunk magic {magic!r}")
            except ValueError:
                if strict:
                    raise
                return ppg_chunks, acc_chunks, True
            off += used
    return ppg_chunks, acc_chunks, truncated


def decode_ppg_gz_bytes(data: bytes, strict: bool = False) -> tuple[list[PpgChunk], bool]:
    """Decode all intact PPG1 chunks from .ppg.gz file bytes (skipping ACC1)."""
    ppg_chunks, _, truncated = decode_ppg_gz_stream(data, strict=strict)
    return ppg_chunks, truncated


def decode_ppg_gz_file(path: Path, strict: bool = False) -> tuple[list[PpgChunk], bool]:
    return decode_ppg_gz_bytes(path.read_bytes(), strict=strict)


def write_csv(chunks: list[PpgChunk], out_csv: Path) -> int:
    """Export decoded PPG1 chunks to CSV matching SomnoTrace's lossless raw schema."""
    rows = 0
    with out_csv.open("w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["unix_ts", "sample_idx", "chunk_idx", "discont", "motion", "ir_raw", "red_raw"])
        sample_idx = 0
        for ch in chunks:
            tss = ch.sample_timestamps_us()
            dis = 1 if ch.is_discontinuity else 0
            for k in range(ch.sample_count):
                w.writerow([
                    f"{tss[k] / 1_000_000:.6f}",
                    sample_idx,
                    ch.chunk_idx,
                    dis if k == 0 else 0,
                    ch.sample_flags[k],
                    ch.ch1[k],
                    ch.ch2[k],
                ])
                sample_idx += 1
                rows += 1
    return rows


def write_acc_csv(chunks: list[AccChunk], out_csv: Path) -> int:
    """Export decoded ACC1 3-axis accelerometer chunks to CSV."""
    rows = 0
    with out_csv.open("w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["unix_ts", "sample_idx", "chunk_idx", "discont", "ax", "ay", "az"])
        sample_idx = 0
        for ch in chunks:
            tss = ch.sample_timestamps_us()
            dis = 1 if ch.is_discontinuity else 0
            for k in range(ch.sample_count):
                w.writerow([
                    f"{tss[k] / 1_000_000:.6f}",
                    sample_idx,
                    ch.chunk_idx,
                    dis if k == 0 else 0,
                    ch.ax[k],
                    ch.ay[k],
                    ch.az[k],
                ])
                sample_idx += 1
                rows += 1
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description="Decode SomnoTrace .ppg.gz (PPG1 + ACC1) binary files")
    ap.add_argument("input", type=Path, help="Path to raw_ppg_*.ppg.gz")
    ap.add_argument("--csv", type=Path, help="Write decoded PPG1 samples to CSV")
    ap.add_argument("--acc-csv", type=Path, help="Write decoded ACC1 3-axis samples to CSV")
    ap.add_argument("--json-summary", action="store_true", help="Print JSON summary")
    ap.add_argument("--strict", action="store_true", help="Fail instead of recovering from truncated tails")
    args = ap.parse_args()

    raw_bytes = args.input.read_bytes()
    chunks, acc_chunks, truncated = decode_ppg_gz_stream(raw_bytes, strict=args.strict)
    total_samples = sum(c.sample_count for c in chunks)
    total_acc = sum(c.sample_count for c in acc_chunks)
    disconts = sum(1 for c in chunks if c.is_discontinuity)
    overflows = sum(1 for c in chunks if c.flags & PPG_FLAG_FIFO_OVERFLOW)

    if args.csv:
        written = write_csv(chunks, args.csv)
        if not args.json_summary:
            print(f"Wrote {written} PPG samples ({len(chunks)} chunks, truncated_tail={truncated}) -> {args.csv}")

    if args.acc_csv:
        acc_written = write_acc_csv(acc_chunks, args.acc_csv)
        if not args.json_summary:
            print(f"Wrote {acc_written} ACC samples ({len(acc_chunks)} chunks) -> {args.acc_csv}")

    if args.json_summary or (not args.csv and not args.acc_csv):
        summary = {
            "file": str(args.input),
            "compressed_bytes": len(raw_bytes),
            "chunks": len(chunks),
            "samples": total_samples,
            "acc_chunks": len(acc_chunks),
            "acc_samples": total_acc,
            "bytes_per_sample": round(len(raw_bytes) / total_samples, 3) if total_samples else 0.0,
            "discontinuities": disconts,
            "fifo_overflow_chunks": overflows,
            "truncated_tail_recovered": truncated,
            "generation": "gen1" if any(c.is_gen1 for c in chunks) else "gen2",
            "start_epoch_us": chunks[0].start_epoch_us if chunks else None,
            "end_epoch_us": (chunks[-1].start_epoch_us + chunks[-1].duration_us) if chunks else None,
        }
        print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
