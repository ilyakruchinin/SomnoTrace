#!/usr/bin/env python3
# SomnoTrace - Cross-language contract test: C ppg_writer -> Python ppg_decoder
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

"""Cross-language contract test verifying C ppg_writer -> scripts/ppg_decoder.py."""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import ppg_decoder  # noqa: E402


def synth_sample(idx: int) -> tuple[int, int, int]:
    t = idx / 150.0
    beat = (
        math.sin(2.0 * 3.141592653589793 * 1.15 * t) * 14000.0
        + math.sin(2.0 * 3.141592653589793 * 2.30 * t) * 4500.0
    )
    resp = math.sin(2.0 * 3.141592653589793 * 0.25 * t) * 2500.0
    dc_shift = 50000 if 400 <= idx < 900 else 0
    c1 = (int(280000.0 + beat + resp) + dc_shift) & 0xFFFFFFFF
    c2 = (int(350000.0 + beat * 0.8 + resp) + (dc_shift // 2)) & 0xFFFFFFFF
    flg = 1 if (idx % 150 == 0) else 0xE0
    return c1, c2, flg


def synth_acc(idx: int) -> tuple[int, int, int]:
    step = idx // 5
    a = step * 0.23
    return (
        int(math.sin(a) * 6000.0),
        int(math.cos(a * 0.7) * 5500.0),
        int(math.cos(a * 0.4) * 5000.0),
    )


def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        bin_path = os.environ.get("PPG_WRITER_TEST_BIN")
        if not bin_path or not Path(bin_path).exists():
            bin_path = str(td_p / "ppg_writer_test")
            subprocess.check_call(
                [
                    os.environ.get("CC", "cc"),
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{ROOT / 'main'}",
                    f"-I{ROOT / 'components' / 'snt4' / 'include'}",
                    f"-I{ROOT / 'scripts' / 'test_include'}",
                    "-I/usr/include/cjson",
                    "-DPPG_WRITER_HOST",
                    "-DSNT4_HOST",
                    str(ROOT / "scripts" / "ppg_writer_test.c"),
                    str(ROOT / "main" / "ppg_writer.c"),
                    str(ROOT / "components" / "snt4" / "snt4_codec.c"),
                    str(ROOT / "components" / "snt4" / "snt4_gzip.c"),
                    str(ROOT / "components" / "snt4" / "snt4_writer.c"),
                    str(ROOT / "components" / "snt4" / "snt4_reader.c"),
                    "-lcjson",
                    "-lz",
                    "-lm",
                    "-o",
                    bin_path,
                ]
            )

        ppg_path = td_p / "synthetic_session.ppg.gz"
        subprocess.check_call([bin_path, "--emit", str(ppg_path)])

        chunks, truncated = ppg_decoder.decode_ppg_gz_file(ppg_path, strict=True)
        assert not truncated
        assert len(chunks) == 5, f"expected 5 chunks, got {len(chunks)}"
        assert sum(c.sample_count for c in chunks) == 2400

        idx = 0
        for c in chunks:
            assert c.is_gen1
            assert c.nominal_hz_x10 == 1500
            for k in range(c.sample_count):
                exp1, exp2, expf = synth_sample(idx)
                assert abs(c.ch1[k] - exp1) <= 1, f"sample {idx} ch1 {c.ch1[k]} != {exp1}"
                assert abs(c.ch2[k] - exp2) <= 1, f"sample {idx} ch2 {c.ch2[k]} != {exp2}"
                assert c.sample_flags[k] == expf
                idx += 1

        # Verify torn-tail truncation recovery + strict failure + CSV/JSON CLI
        torn_path = td_p / "torn.ppg.gz"
        torn_path.write_bytes(ppg_path.read_bytes() + b"\x1f\x8b\x08\x00\xde\xad")
        r_chunks, r_trunc = ppg_decoder.decode_ppg_gz_file(torn_path, strict=False)
        assert r_trunc is True
        assert len(r_chunks) == 5
        assert sum(c.sample_count for c in r_chunks) == 2400

        try:
            ppg_decoder.decode_ppg_gz_file(torn_path, strict=True)
            raise AssertionError("expected strict=True to fail on torn tail")
        except (EOFError, Exception):
            pass

        out_csv = td_p / "decoded.csv"
        out = subprocess.check_output(
            [
                sys.executable,
                str(ROOT / "scripts" / "ppg_decoder.py"),
                str(ppg_path),
                "--csv",
                str(out_csv),
                "--json-summary",
            ],
            text=True,
        )
        summary = json.loads(out)
        assert summary["samples"] == 2400
        assert summary["chunks"] == 5
        assert summary["generation"] == "gen1"
        assert summary["discontinuities"] == 3
        assert summary["fifo_overflow_chunks"] == 1
        assert len(out_csv.read_text().splitlines()) == 2401

        # Verify Gen2 interleaved PPG1 + ACC1 contract (--emit-acc -> --acc-csv)
        acc_ppg_path = td_p / "synthetic_acc.ppg.gz"
        subprocess.check_call([bin_path, "--emit-acc", str(acc_ppg_path)])
        p_chunks, a_chunks, trunc = ppg_decoder.decode_ppg_gz_stream(
            acc_ppg_path.read_bytes(), strict=True
        )
        assert not trunc
        assert len(p_chunks) == 4 and sum(c.sample_count for c in p_chunks) == 1800
        assert len(a_chunks) == 2 and sum(c.sample_count for c in a_chunks) == 120
        a_idx = 0
        for ac in a_chunks:
            assert ac.nominal_hz_x10 == 100
            for k in range(ac.sample_count):
                ex, ey, ez = synth_acc(a_idx)
                assert abs(ac.ax[k] - ex) <= 1
                assert abs(ac.ay[k] - ey) <= 1
                assert abs(ac.az[k] - ez) <= 1
                a_idx += 1

        out_acc_csv = td_p / "decoded_acc.csv"
        out_acc = subprocess.check_output(
            [
                sys.executable,
                str(ROOT / "scripts" / "ppg_decoder.py"),
                str(acc_ppg_path),
                "--acc-csv",
                str(out_acc_csv),
                "--json-summary",
            ],
            text=True,
        )
        acc_summary = json.loads(out_acc)
        assert acc_summary["generation"] == "gen2"
        assert acc_summary["samples"] == 1800
        assert acc_summary["acc_chunks"] == 2
        assert acc_summary["acc_samples"] == 120
        assert len(out_acc_csv.read_text().splitlines()) == 121

    print("ppg_contract_test: ALL PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
