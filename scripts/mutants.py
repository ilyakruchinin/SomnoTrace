#!/usr/bin/env python3
# SomnoTrace - Targeted mutation check for the host unit tests
# Copyright (C) 2026 Plantucha <https://github.com/Plantucha>
#
# This file is part of SomnoTrace.
#
# SomnoTrace is free software: you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free Software
# Foundation, either version 3 of the License, or (at your option) any later
# version.
#
# SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
# WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
# A PARTICULAR PURPOSE. See the GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License along with
# this program. If not, see <https://www.gnu.org/licenses/>.
#
# ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
# attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
# (https://github.com/ilyakruchinin)." See the NOTICE file for details.

"""Does the host test suite actually notice when the code is wrong?

A test that asserts a constant copied from the implementation passes forever,
bug included.  This script plants a short list of *plausible* bugs — each one
a mistake this code base has had, nearly had, or could have with a one-line
slip — into a copy of main/ (and components/uploader/), runs
scripts/run_host_tests.sh against the copy, and reports which mutants the
suite killed.  A surviving mutant is a hole in the tests, not (necessarily) a
bug in the code.

Two controls decide whether the numbers mean anything at all:

  baseline  the unmutated tree must pass, with nothing skipped.  A suite that
            is already red, or that silently skipped the file under test,
            "kills" everything and measures nothing.
  canary    one mutant that no working suite can miss (every SNT file
            rejected).  If it survives, the run is VOID and no kill count is
            printed — a runner that always exits 0 would otherwise look like
            a perfect suite.

A kill needs positive evidence: the runner's final "host tests:" line, and
the name of the test that failed.  A compile error is not a kill (the mutant
was malformed); a missing summary line is not a kill (the runner did not
finish).  Each mutant is an exact-string replacement that must match exactly
once, so a refactor that moves the code fails loudly here instead of silently
testing nothing.  Expected-failure (XFAIL) tests cannot kill anything.

Usage: scripts/mutants.py [--only <id> | --shard <i>/<n>] [--keep]
--shard 2/3 runs every 3rd mutant, starting at the 2nd; shards 1/3, 2/3 and 3/3
cover the list once between them.  Each shard runs both controls itself.
Exit status: non-zero if the run is VOID or any mutant survived / did not apply.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUNNER = os.path.join(ROOT, "scripts", "run_host_tests.sh")
TIMEOUT_S = 600          # a hang is a verdict too, not an invisible mutant

# Positive control.  Not counted; it only decides whether the counts are real.
CANARY = ("canary", "snt_format.h",
          "if (hdr->magic != SNT_MAGIC) {",
          "if (hdr->magic == SNT_MAGIC) {",
          "every valid SNT file rejected — a suite that misses this measures nothing")

# (id, file, find, replace, why it is a plausible bug)
MUTANTS = [
    ("reader-v2-sentinel", "snt_format.h",
     "return (version >= 2) ? SNT_MISSING_V2 : SNT_MISSING_V1;",
     "return SNT_MISSING_V1;",
     "reader forgets that SNT v2 changed the missing-data sentinel"),
    ("passthrough-off", "edf_waveform.c",
     "\n                if (passthrough && stored == snt_missing) {",
     "\n                if (false) {",
     "sentinel goes through the physical->digital scaling"),
    ("sentinel-as-zero", "edf_waveform.c",
     "record_buf[ch * samples_per_record + s] = -1;\n                        continue;",
     "record_buf[ch * samples_per_record + s] = 0;\n                        continue;",
     "missing data written as 0 bpm / 0 % (the OSCAR-visible symptom of #189)"),
    ("torn-tail-unclamped", "edf_waveform.c",
     "if (avail < total_samples) {",
     "if (false) {",
     "header sample_count trusted over the bytes on disk"),
    ("spool-sentinel-scaled", "edf_data_dict.h",
     "if (raw == -1 || den <= 0) return -1;\n    int32_t prod",
     "if (den <= 0) return -1;\n    int32_t prod",
     "summary -1 becomes 0 after logical-scale division"),
    ("record-count-off-by-one", "edf_header.c",
     "snprintf(rc, sizeof(rc), \"%d\", record_count);",
     "snprintf(rc, sizeof(rc), \"%d\", record_count + 1);",
     "EDF header promises a record that is never written"),
    ("as11-noon-boundary", "as11_time.c",
     "if (tod < 43200) days -= 1;",
     "if (tod <= 43200) days -= 1;",
     "AS11-side noon put on the previous day"),
    # The OxyII codec.  The first is #177 itself — the bug that shipped and
    # was fixed in 14bea1b with nothing to hold the fix.
    # Recording-name time.  The first is the OxyII driver's old parser, which had
    # no range: a ring whose clock was never set filed its night under 2000.
    ("oximetry-time-no-year-floor", "oximetry_time.c",
     "if (year < 2015 || year > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||\n"
     "        hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59 ||\n"
     "        day > days_in_month(year, mon))",
     "if (year < 1970 || year > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||\n"
     "        hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59 ||\n"
     "        day > days_in_month(year, mon))",
     "a recording named from an unset ring clock (2000-01-01) is accepted and filed under that day"),
    ("oximetry-time-no-calendar", "oximetry_time.c",
     "if (day > days_in_month(year, mon))",
     "if (day > 31)",
     "30 Feb is accepted and silently becomes 2 Mar"),
    ("oximetry-time-no-leap", "oximetry_time.c",
     "return mon == 2 && leap ? 29 : dim[mon - 1];",
     "return dim[mon - 1];",
     "29 Feb of a leap year is refused and that night never converts"),
    ("oxyii-auth-ts-shift", "oxyii_codec.c",
     "(ts >> (i * 8))",
     "(ts >> i)",
     "#177 restored: the auth timestamp packed by bit index, not byte, so three "
     "of the last four payload bytes are wrong and the ring rejects the key"),
    ("oxyii-crc-poly", "oxyii_codec.c",
     "^ 0x07",
     "^ 0x05",
     "wrong CRC-8 polynomial: every frame carries a bad check byte and the ring "
     "drops it — invisible to a test that only compares against its own encoder"),
    ("oxyii-decode-skips-crc", "oxyii_codec.c",
     "if (oxyii_crc8(buf, total - 1) != buf[total - 1]) return -2;",
     "(void)0;",
     "a frame corrupted in transit is decoded as good"),
    # Upload group parking.  The second is exactly the divergence the old
    # Python-only model had: signed age keeps a group parked after a clock
    # step backward instead of reviving it.
    ("park-revive-boundary", "uploader/upload_park.h",
     "return (uint32_t)(now_s - last_try_s) < UPLOAD_PARK_REVIVE_S;",
     "return (uint32_t)(now_s - last_try_s) <= UPLOAD_PARK_REVIVE_S;",
     "a parked group waits one second longer than the window says"),
    ("park-age-signed", "uploader/upload_park.h",
     "return (uint32_t)(now_s - last_try_s) < UPLOAD_PARK_REVIVE_S;",
     "return (int64_t)now_s - (int64_t)last_try_s < (int64_t)UPLOAD_PARK_REVIVE_S;",
     "after a clock step backward the group stays parked on a future timestamp"),
    # The oximetry state store.  The first is the 2026-09 incident in
    # miniature: the fixed 64-slot table dropped every mark past capacity, so
    # the newest recording re-uploaded forever.
    ("ox-mark-not-linked", "uploader/upload_ox.c",
     "    u->next = *pp;\n    *pp = u;\n}",
     "    u->next = *pp;\n}",
     "a created state never links into the list — lookups miss it, marks are "
     "dropped, and the recording reads pending forever (the 64-slot overflow)"),
    ("ox-fp-reset-lost", "uploader/upload_ox.c",
     "            if (u->fingerprint != out[kept].fingerprint) {",
     "            if (false) {",
     "changed recording content never resets backend status — stale OK "
     "survives a re-conversion and the new data is never uploaded"),
    ("ox-mark-deferred", "uploader/upload_ox.c",
     "    if (save_unit(u) != ESP_OK)",
     "    if (true)",
     "the durability-critical mark write is deferred — a power cut between "
     "mark and reconcile loses it and the file re-uploads"),
    # The StreamData gap policy.  Both of these are #279 in miniature: the
    # session is rendered as continuous breathing across a radio dropout.
    ("gap-split-boundary-off", "session_gap.h",
     "if (gap_ms >= SW_SPLIT_GAP_MS) return SW_GAP_SPLIT;",
     "if (gap_ms > SW_SPLIT_GAP_MS) return SW_GAP_SPLIT;",
     "a gap of exactly the threshold is padded instead of split"),
    ("gap-pad-outranks-split", "session_gap.h",
     "if (gap_ms >= SW_SPLIT_GAP_MS) return SW_GAP_SPLIT;\n    if (missing > 0)               return SW_GAP_PAD;",
     "if (missing > 0)               return SW_GAP_PAD;\n    if (gap_ms >= SW_SPLIT_GAP_MS) return SW_GAP_SPLIT;",
     "#279 restored: any long dropout has a positive notification count, so "
     "padding wins and ~10 s of held waveform is written over the gap"),
    # The Gen1 FileList parser.  Both of these are the pre-extraction behaviour
    # of oximeter_legacy.c's static parse_file_list — i.e. bugs that shipped —
    # so they are regressions, not hypotheticals.
    ("filelist-fragment-kept", "legacy_file_list.c",
     "if (!comma && source_truncated) {",
     "if (false) {",
     "a name left half-received by a truncated CMD_INFO is pulled as if real, "
     "and the failed transfer aborts the whole sync"),
    ("filelist-overflow-silent", "legacy_file_list.c",
     "local.overflow = true;",
     "local.overflow = false;",
     "a ring holding more recordings than the parser can carry reports a short "
     "list as if it were the whole list"),
    # The four below were found by scripts/mutants_probe.py as survivors, then
    # killed by tests written for them.  They stay here as the regression.
    ("avail-off-by-one", "edf_waveform.c",
     "long end = ftell(f);",
     "long end = ftell(f) + 1;",
     "file length measured one byte long — a torn frame counted as a whole sample"),
    ("overflow-wraps", "snt_format.h",
     "if (val > max_val) return max_val;",
     "if (val > max_val) return min_val;",
     "a sensor spike exported as maximal NEGATIVE flow instead of saturating"),
    ("pld-map-bound", "snt_format.h",
     "if (map[i] < 0 || map[i] >= snt_channels) return false;",
     "if (map[i] < 0 || map[i] > snt_channels) return false;",
     "channel map allowed to index one past the last channel in every frame"),
    ("maskoff-ignored", "edf_waveform.c",
     "if (max_samples > 0 && max_samples < total_samples) {",
     "if (max_samples > 0 && max_samples > total_samples) {",
     "export runs past MaskOff, filling the night with post-therapy data"),
    ("zle-drift-sign", "edf_waveform.c",
     "cand = as11_ms + zc->drift_ms;",
     "cand = as11_ms - zc->drift_ms;",
     "AS11->NTP drift subtracted, so the gate lands on the wrong second"),
    ("offset-ignored", "as11_time.c",
     "noon_day_with_offset(as11_epoch_ms, off, out, out_len);",
     "noon_day_esp_local(as11_epoch_ms, out, out_len);",
     "the session's own UTC offset dropped in favour of the device timezone (#183)"),
    ("offset-check-inverted", "as11_time.c",
     "if (as11_time_get_offset(&off)) {",
     "if (!as11_time_get_offset(&off)) {",
     "offset used only when it is absent — the two branches swapped"),
    # WAS CLASSIFIED EQUIVALENT AND WAS NOT. The old note said "a 0-channel file is
    # refused by the channel-map / channel-count check before it gets here" — true of
    # the CALLER, edf_convert_snt_to_edf, which never passes 0. It was never true of
    # snt_available_samples itself, which divides by `channels_in_file * 2`. The guard
    # was unreachable through the only path that existed, and unreachable is not
    # equivalent: a second caller, or a refactor of the first, meets a division by zero.
    # A direct unit test now reaches it, the suite kills the mutant, and mutants.py
    # reported the claim REFUTED — which is the mechanism working, so the claim moved
    # here rather than the test being weakened.
    ("zero-channels-divides", "edf_waveform.c",
     "if (!f || channels_in_file <= 0) return UINT32_MAX;",
     "if (!f || channels_in_file < 0) return UINT32_MAX;",
     "0 channels reaches `data_bytes / (channels * 2)` — a division by zero"),
]

# Survivors that were measured, read, and judged unable to change behaviour.
# They are listed — not deleted — because the judgement can be wrong: each one
# is still run, and a mutant here that the suite KILLS is reported as REFUTED,
# which means this comment is what needs fixing, not the test.
EQUIVALENT = [
    ("eq-header-only", "edf_waveform.c",
     "if (end <= (long)sizeof(snt_header_t)) return 0;",
     "if (end < (long)sizeof(snt_header_t)) return 0;",
     "for end == sizeof(header) the fall-through computes 0 / frame == 0, the same answer"),
    ("eq-header-fill", "edf_header.c",
     "memset(hdr, ' ', sizeof(hdr));",
     "memset(hdr, 0, sizeof(hdr));",
     "every one of the 256 fixed-header bytes is overwritten by a space-padded field"),
]

SUMMARY_RE = re.compile(r"^host tests: (\d+) run, (\d+) failed, (\d+) skipped$", re.M)


def apply(mutant, main_dir):
    _, fname, find, repl, _ = mutant
    # "uploader/x" targets the copy of components/uploader beside main/.
    base = os.path.dirname(main_dir) if fname.startswith("uploader/") else main_dir
    path = os.path.join(base, fname)
    with open(path, encoding="utf-8") as f:
        src = f.read()
    n = src.count(find)
    if n != 1:
        return f"pattern matched {n} times (want 1)"
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(src.replace(find, repl))
    return None


def run_suite(main_dir, out_dir):
    """Returns (verdict, detail, output).  verdict: PASS, FAIL, BUILD-FAIL,
    INCONCLUSIVE (no summary line / timeout)."""
    env = dict(os.environ, MAIN_DIR=main_dir, OUT=out_dir,
               UPLOADER_DIR=os.path.join(os.path.dirname(main_dir), "uploader"))
    try:
        rc = subprocess.run([RUNNER, "--quiet"], env=env, cwd=ROOT,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=TIMEOUT_S)
    except subprocess.TimeoutExpired as e:
        return "INCONCLUSIVE", f"timeout after {TIMEOUT_S}s", (e.stdout or "")
    out = rc.stdout
    m = SUMMARY_RE.search(out)
    if not m:
        return "INCONCLUSIVE", "runner produced no 'host tests:' summary line", out
    ran, failed, skipped = (int(x) for x in m.groups())
    if "BUILD FAILED" in out:
        return "BUILD-FAIL", "mutant does not compile (malformed mutant, not a kill)", out
    if failed:
        # Attribute the kill: binary and, where the harness names it, the test.
        bins = re.findall(r"^### (\S+): FAIL", out, re.M)
        tests = re.findall(r"^\s+FAILED (.+?) \(\d+ checks?\)", out, re.M)
        who = ", ".join(bins) + (": " + "; ".join(tests) if tests else "")
        return "FAIL", f"killed by {who}", out
    if skipped:
        return "FAIL", f"{skipped} test(s) skipped — the suite did not cover the file", out
    return "PASS", f"{ran} run, all passed", out


def parse_shard(text):
    """Turn "2/3" into (2, 3).  Refuses a shard that would run no mutant."""
    m = re.fullmatch(r"(\d+)/(\d+)", text)
    i, n = (int(x) for x in m.groups()) if m else (0, 0)
    if not 1 <= i <= n <= len(MUTANTS):
        raise argparse.ArgumentTypeError(
            f"{text!r}: want i/n with 1 <= i <= n <= {len(MUTANTS)}")
    return i, n


def main():
    ap = argparse.ArgumentParser()
    pick = ap.add_mutually_exclusive_group()
    pick.add_argument("--only")
    pick.add_argument("--shard", type=parse_shard, metavar="i/n")
    ap.add_argument("--keep", action="store_true", help="keep the mutated trees")
    args = ap.parse_args()
    # One slice over both lists, so the shards differ by at most one suite run.
    i, n = args.shard or (1, 1)
    chosen = (MUTANTS + EQUIVALENT)[i - 1::n]
    mutants = [m for m in chosen if m in MUTANTS]
    equivalent = [m for m in chosen if m in EQUIVALENT]
    if args.shard:
        print(f"SHARD {i}/{n}: {len(mutants)} of {len(MUTANTS)} mutants, "
              f"{len(equivalent)} of {len(EQUIVALENT)} classified equivalent")

    work = tempfile.mkdtemp(prefix="snt_mutants_")
    src_main = os.path.join(ROOT, "main")

    def tree(mid):
        mdir = os.path.join(work, mid)
        shutil.copytree(src_main, os.path.join(mdir, "main"),
                        ignore=shutil.ignore_patterns("*.o", "CMakeLists.txt"))
        shutil.copytree(os.path.join(ROOT, "components", "uploader"),
                        os.path.join(mdir, "uploader"),
                        ignore=shutil.ignore_patterns("*.o", "CMakeLists.txt"))
        return os.path.join(mdir, "main"), os.path.join(mdir, "out")

    # -- controls ----------------------------------------------------------
    void = []
    main_dir, out_dir = tree("baseline")
    verdict, detail, out = run_suite(main_dir, out_dir)
    print(f"baseline   {verdict:<12}  {detail}")
    if verdict != "PASS":
        void.append("baseline does not pass on the unmutated tree")
        sys.stdout.write(out)

    main_dir, out_dir = tree("canary")
    err = apply(CANARY, main_dir)
    if err:
        void.append("canary not applied: " + err)
        print(f"canary     NOT APPLIED   {err}")
    else:
        verdict, detail, out = run_suite(main_dir, out_dir)
        print(f"canary     {'killed' if verdict == 'FAIL' else verdict:<12}  {detail}")
        if verdict != "FAIL":
            void.append("canary survived — the suite cannot tell a broken reader from a working one")
            sys.stdout.write(out)

    if void:
        print("\nVOID — this run measured nothing; no kill count is reported:")
        for v in void:
            print("  - " + v)
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
        return 2

    # -- mutants -----------------------------------------------------------
    results = []
    for m in mutants:
        mid = m[0]
        if args.only and args.only != mid:
            continue
        main_dir, out_dir = tree(mid)
        err = apply(m, main_dir)
        if err:
            results.append((mid, "NOT APPLIED", err))
            continue
        verdict, detail, out = run_suite(main_dir, out_dir)
        if verdict == "FAIL":
            results.append((mid, "killed", detail))
        elif verdict == "PASS":
            results.append((mid, "SURVIVED", m[4]))
            sys.stdout.write(out)
        else:
            results.append((mid, verdict, detail))

    # -- classified-equivalent survivors ----------------------------------
    refuted = 0
    if not args.only:
        for m in equivalent:
            main_dir, out_dir = tree(m[0])
            err = apply(m, main_dir)
            if err:
                results.append((m[0], "NOT APPLIED", err))
                continue
            verdict, detail, _ = run_suite(main_dir, out_dir)
            if verdict == "FAIL":
                refuted += 1
                print(f"{m[0]}  REFUTED — classified equivalent, but the suite killed it "
                      f"({detail}).  The classification is wrong: {m[4]}")
            elif verdict != "PASS":
                results.append((m[0], verdict, detail))

    print()
    width = max(len(r[0]) for r in results) if results else 10
    bad = 0
    for mid, status, detail in results:
        print(f"{mid:<{width}}  {status:<12}  {detail}")
        if status != "killed":
            bad += 1
    print(f"\n{len(results) - bad}/{len(results)} mutants killed (canary passed, baseline green)"
          + (f"; {len(equivalent)} classified equivalent" if not args.only else ""))
    if args.keep:
        print(f"mutated trees kept in {work}")
    else:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if (bad or refuted) else 0


if __name__ == "__main__":
    sys.exit(main())

