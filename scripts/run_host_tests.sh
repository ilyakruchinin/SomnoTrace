#!/bin/bash
# SomnoTrace - build and run the host (gcc) unit tests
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
#
# Usage: scripts/run_host_tests.sh [--only <name>] [--quiet]
#
#   MAIN_DIR   source dir to test (default: main).  scripts/mutants.py points
#              this at a mutated copy.
#   CJSON_DIR  directory holding cJSON.c + cJSON.h for edf_gen_test.  If unset,
#              the system libcjson (apt install libcjson-dev) is used.
#   OUT        build dir (default: build/host_tests)
#
# No ESP-IDF needed.  Exit status is non-zero if any test binary fails, if a
# scripts/*_test.c, *_test.py or *_test.js exists that this script does not
# know about, or (with --only) if the requested test was skipped.
#
# The last line is always "host tests: N run, M failed, K skipped".  A caller
# that does not see that line must treat the run as not having happened.
set -u
# `|| exit` is not decoration (SC2164): without it a failed cd leaves the script running
# in whatever directory it was invoked from, where MAIN_DIR and the test globs below
# resolve against the wrong tree — a run that reports on files it did not mean to check.
cd "$(dirname "$0")/.." || exit 1

MAIN_DIR=${MAIN_DIR:-main}
UPLOADER_DIR=${UPLOADER_DIR:-components/uploader}
SOMNO_DIR=${SOMNO_DIR:-components/somno_ml}
OUT=${OUT:-build/host_tests}
ONLY=""
QUIET=0
while [ $# -gt 0 ]; do
    case "$1" in
        --only) ONLY="$2"; shift 2 ;;
        --quiet) QUIET=1; shift ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
done
mkdir -p "$OUT"

CC=${CC:-gcc}
CFLAGS="-std=gnu11 -Wall -Wno-unused-function -O1 -g"
SHIM=scripts/test_include

# ── AddressSanitizer + UndefinedBehaviorSanitizer ────────────────────────────────
# WHY. Three mutants in edf_header.c survived a green suite by corrupting memory
# quietly: malloc(fsize + 1) -> (fsize - 1), and edf_write_field(hdr + 88, ...) ->
# (hdr - 88), which writes 80 bytes BEFORE a 256-byte stack array. Nothing asserted
# them because nothing crashed -- a heap chunk has slack and a stack write lands on
# other locals. Under -fsanitize=address the same mutant dies immediately with
# "stack-buffer-overflow ... in memset".
#
# For a firmware project this is the cheap half of the bargain: the host suite runs
# the SAME C the device runs, on a machine with a MMU and a sanitizer, so the class
# of bug that is hardest to see on an ESP32-S3 is the class this catches for free.
#
# Measured before switching on: the suite already passes clean under both
# sanitizers, so this reds nothing today. Set SNT_NO_SANITIZE=1 to opt out, and a
# toolchain without them degrades to a plain build with a note rather than failing
# -- absence of a sanitizer is not absence of a gate.
SANITIZE=""
if [ -z "${SNT_NO_SANITIZE:-}" ]; then
    printf 'int main(void){return 0;}\n' > "$OUT/.sancheck.c"
    if $CC -fsanitize=address,undefined -o "$OUT/.sancheck" "$OUT/.sancheck.c" 2>/dev/null; then
        SANITIZE="-fsanitize=address,undefined -fno-omit-frame-pointer"
        CFLAGS="$CFLAGS $SANITIZE"
        echo "sanitizers: address,undefined"
    else
        echo "sanitizers: UNAVAILABLE in $CC — building without them"
    fi
    rm -f "$OUT/.sancheck" "$OUT/.sancheck.c"
else
    echo "sanitizers: disabled by SNT_NO_SANITIZE"
fi

failed=0
ran=0
skipped=0
known=""      # every test name this script handles, for the roster check

# run_test <name> <compile args...>
run_test() {
    local name=$1; shift
    known="$known $name"
    if [ -n "$ONLY" ] && [ "$ONLY" != "$name" ]; then return; fi
    ran=$((ran + 1))
    local bin="$OUT/$name"
    if ! $CC $CFLAGS -o "$bin" "$@"; then
        echo "### $name: BUILD FAILED"
        failed=$((failed + 1))
        return
    fi
    local log="$OUT/$name.log"
    if "$bin" > "$log" 2>&1; then
        echo "### $name: PASS  ($(tail -1 "$log"))"
    else
        echo "### $name: FAIL"
        failed=$((failed + 1))
        # Name the failing test(s) even when quiet: a failure nobody can
        # attribute to a test teaches nothing (mutants.py reads these lines).
        grep -E '^ *(FAILED|XPASS|FAIL)\b' "$log" | head -8 | sed 's/^/    /'
        [ $QUIET = 1 ] || cat "$log"
    fi
}

# run_check <name> <command...> — for a check that is not a compiled C test.
# Shares the counters so one summary line still covers everything that ran.
run_check() {
    local name=$1; shift
    known="$known $name"
    if [ -n "$ONLY" ] && [ "$ONLY" != "$name" ]; then return; fi
    ran=$((ran + 1))
    local log="$OUT/$name.log"
    if "$@" > "$log" 2>&1; then
        echo "### $name: PASS  ($(tail -1 "$log"))"
    else
        echo "### $name: FAIL"
        failed=$((failed + 1))
        [ $QUIET = 1 ] || cat "$log"
    fi
}

# skip_test <name> <reason>
skip_test() {
    known="$known $1"
    echo "### $1: SKIPPED — $2"
    skipped=$((skipped + 1))
    if [ -n "$ONLY" ] && [ "$ONLY" = "$1" ]; then failed=$((failed + 1)); fi
}

# Maintainer's existing tests (shim cJSON is enough for these).
run_test as11_time_test    -I"$SHIM" -I"$MAIN_DIR" scripts/as11_time_test.c "$MAIN_DIR/as11_time.c"
run_test as11_events_test  -I"$SHIM" -I"$MAIN_DIR" scripts/as11_events_test.c "$MAIN_DIR/as11_events.c"
run_test vld3_decoder_test -I"$SHIM" -I"$MAIN_DIR" scripts/vld3_decoder_test.c "$MAIN_DIR/oximetry_vld3.c"
run_test oxyii_trailer_test -I"$SHIM" -I"$MAIN_DIR" scripts/oxyii_trailer_test.c "$MAIN_DIR/oxyii_trailer.c"
run_test oxyii_codec_test -I"$SHIM" -I"$MAIN_DIR" scripts/oxyii_codec_test.c "$MAIN_DIR/oxyii_codec.c"
run_test oximetry_time_test -I"$SHIM" -I"$MAIN_DIR" scripts/oximetry_time_test.c "$MAIN_DIR/oximetry_time.c"
run_test session_gap_test -I"$SHIM" -I"$MAIN_DIR" scripts/session_gap_test.c
run_test session_detect_test -I"$SHIM" -I"$MAIN_DIR" scripts/session_detect_test.c
run_test session_stream_guard_test -I"$SHIM" -I"$MAIN_DIR" scripts/session_stream_guard_test.c
run_test legacy_file_list_test -I"$SHIM" -I"$MAIN_DIR" scripts/legacy_file_list_test.c "$MAIN_DIR/legacy_file_list.c"
run_test upload_park_test -I"$UPLOADER_DIR" scripts/upload_park_test.c
# Upload v2 core (domain, pairing, unit ids, dispositions, ledger) with a
# host SHA-256 standing in for mbedTLS.
run_test projects_core_test -I"$UPLOADER_DIR" scripts/projects_core_test.c \
    "$UPLOADER_DIR/projects_core.c" scripts/test_include/ps_crypto_host.c
if command -v node >/dev/null 2>&1; then
    run_check dashboard_panel_test node scripts/dashboard_panel_test.js
    run_check connect_bridge_test node scripts/connect_bridge_test.js
    run_check bridge_status_test node scripts/bridge_status_test.js
    run_check session_gate_test node scripts/session_gate_test.js
else
    skip_test dashboard_panel_test "no node"
    skip_test connect_bridge_test "no node"
    skip_test bridge_status_test "no node"
    skip_test session_gate_test "no node"
fi
run_test sdcard_api_test    -I"$MAIN_DIR" -Werror=frame-larger-than=3072 scripts/sdcard_api_test.c "$MAIN_DIR/sdcard_api_core.c"
run_test as11_reconnect_test -I"$SHIM" -I"$MAIN_DIR" scripts/as11_reconnect_test.c "$MAIN_DIR/as11_reconnect.c"
run_test leak_roll_test     -I"$SHIM" -I"$MAIN_DIR" scripts/leak_roll_test.c "$MAIN_DIR/leak_roll.c"
run_test bridge_indicator_test -I"$MAIN_DIR" scripts/bridge_indicator_test.c "$MAIN_DIR/bridge_indicator.c"
run_test tz_db_test         -I"$MAIN_DIR" scripts/tz_db_test.c "$MAIN_DIR/tz_db.c"
run_check gen_tz_db_test    python3 scripts/gen_tz_db_test.py
# Discover real cJSON once so both SNTv4 and JSON-heavy tests can use it.
if [ -n "${CJSON_DIR:-}" ]; then
    CJ_INC="-I$CJSON_DIR"; CJ_SRC="$CJSON_DIR/cJSON.c"; CJ_LIB=""
elif [ -f /usr/include/cjson/cJSON.h ]; then
    CJ_INC="-I/usr/include/cjson"; CJ_SRC=""; CJ_LIB="-lcjson"
else
    CJ_INC=""; CJ_SRC=""; CJ_LIB=""
fi

# cpap.events JSONL lines: integer t_us/dur_us whatever their size.
if [ -n "$CJ_INC" ]; then
    run_test event_json_test $CJ_INC -I"$MAIN_DIR" scripts/event_json_test.c "$MAIN_DIR/event_json.c" $CJ_SRC $CJ_LIB
else
    skip_test event_json_test "no cJSON"
fi

# Upload v2 protocol driver against an in-memory fake server and S3 emulator.
if [ -n "$CJ_INC" ]; then
    run_test projects_proto_test $CJ_INC -I"$UPLOADER_DIR" scripts/projects_proto_test.c \
        "$UPLOADER_DIR/projects_proto.c" "$UPLOADER_DIR/projects_core.c" \
        scripts/test_include/ps_crypto_host.c $CJ_SRC $CJ_LIB
else
    skip_test projects_proto_test "no cJSON"
fi
# Machine codes and settings/2 against spec/test-vectors, and families.
if [ -n "$CJ_INC" ]; then
    run_test upload_facts_test $CJ_INC -I"$UPLOADER_DIR" -I"$MAIN_DIR" scripts/upload_facts_test.c \
        "$MAIN_DIR/upload_facts.c" "$UPLOADER_DIR/projects_core.c" \
        scripts/test_include/ps_crypto_host.c $CJ_SRC $CJ_LIB
else
    skip_test upload_facts_test "no cJSON"
fi
# Ring recording rule against spec/test-vectors.
if [ -n "$CJ_INC" ]; then
    run_test oximetry_live_guard_test $CJ_INC -I"$MAIN_DIR" scripts/oximetry_live_guard_test.c \
        "$MAIN_DIR/oximetry_live_guard.c" $CJ_SRC $CJ_LIB
else
    skip_test oximetry_live_guard_test "no cJSON"
fi

# SomnoBridge wire helpers: frame header, v2 block codecs, IMPORT path mapping.
# Links the system zlib (raw inflate, same wire format): apt install zlib1g-dev.
if [ -f /usr/include/zlib.h ]; then
    run_test sb_ble_test     -I"$SHIM" -I"$MAIN_DIR" -DSB_PROTO_HOST \
        scripts/sb_ble_test.c "$MAIN_DIR/sb_proto.c" "$MAIN_DIR/sb_root.c" -lz
    if [ -n "$CJ_INC" ]; then
        run_test ppg_writer_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -Icomponents/snt4/include \
            -DPPG_WRITER_HOST -DSNT4_HOST \
            -Werror=frame-larger-than=3072 \
            scripts/ppg_writer_test.c "$MAIN_DIR/ppg_writer.c" \
            components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
            components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
            $CJ_SRC $CJ_LIB -lz -lm
    else
        skip_test ppg_writer_test "no cJSON"
    fi
else
    skip_test sb_ble_test "no zlib (apt install zlib1g-dev)"
    skip_test ppg_writer_test "no zlib (apt install zlib1g-dev)"
fi
# ntfy credential encoding: Basic/Bearer headers + the ?auth= query form
run_test alert_auth_test     -I"$SHIM" -Icomponents/therapy_alert scripts/alert_auth_test.c components/therapy_alert/alert_auth.c
run_test as11_adv_test       -I"$SHIM" -I"$MAIN_DIR" scripts/as11_adv_test.c "$MAIN_DIR/as11_adv.c"
run_test update_check_test   -I"$SHIM" -I"$MAIN_DIR" scripts/update_check_test.c "$MAIN_DIR/update_check_core.c"
run_test http_query_test     -I"$SHIM" -I"$MAIN_DIR" scripts/http_query_test.c "$MAIN_DIR/http_query.c" \
    scripts/test_include/httpd_query_shim.c
run_test ox_link_stats_test  -I"$MAIN_DIR" scripts/ox_link_stats_test.c "$MAIN_DIR/ox_link_stats.c"
run_test legacy_reply_test   -I"$MAIN_DIR" scripts/legacy_reply_test.c "$MAIN_DIR/legacy_reply.c"
run_test legacy_ppg_time_test -I"$MAIN_DIR" scripts/legacy_ppg_time_test.c "$MAIN_DIR/legacy_ppg_time.c"
run_test legacy_ppg_schedule_test -I"$MAIN_DIR" scripts/legacy_ppg_schedule_test.c "$MAIN_DIR/legacy_ppg_schedule.c"
run_test ws_clients_test     -I"$MAIN_DIR" scripts/ws_clients_test.c "$MAIN_DIR/ws_clients.c"

# SomnoStage Zeo CSV exporter: pure libc, no cJSON or ESP-IDF shims needed.
# Pins the 30 s grid remap that keeps Gen1 (32 s epoch) nights from drifting
# in OSCAR's Zeo importer.
run_test somno_stage_csv_test -I"$SOMNO_DIR" -I"$SOMNO_DIR/include" \
    scripts/somno_stage_csv_test.c "$SOMNO_DIR/somno_stage_csv.c" -lm

# Web password core (PBKDF2, session tokens, Basic/Origin parsing, rate
# limiter).  Links the system mbedTLS: apt install libmbedtls-dev.
if [ -f /usr/include/mbedtls/md.h ]; then
    run_test web_auth_test -I"$MAIN_DIR" scripts/web_auth_test.c "$MAIN_DIR/web_auth_core.c" -lmbedcrypto
else
    skip_test web_auth_test "no mbedTLS (apt install libmbedtls-dev)"
fi

# edf_gen_test #includes the real edf_gen.c and needs a real cJSON.
# Include order matters: the real cJSON.h must shadow the shim in $SHIM.
if [ -z "$CJ_INC" ]; then
    skip_test edf_gen_test "no cJSON (apt install libcjson-dev, or set CJSON_DIR=<dir with cJSON.c/.h>)"
    skip_test edf_properties_test "no cJSON"
    skip_test source_store_test "no cJSON"
    skip_test upload_ox_test "no cJSON"
    skip_test oximetry_canonical_test "no cJSON"
    skip_test upload_stage_test "no cJSON"
    skip_test br_parse_test "no cJSON"
    skip_test br_backend_test "no cJSON"
    skip_test snt4_test "no cJSON"
    skip_test mqtt_live_contract_test "no cJSON"
    skip_test mqtt_lifecycle_contract_test "no cJSON"
    skip_test edf_import_test "no cJSON"
    skip_test edf_roundtrip_test "no cJSON"
    # Named here too, or the roster check below calls them NOT WIRED.
    skip_test tx_log_test "no cJSON"
    skip_test settings_resolver_test "no cJSON"
    skip_test somno_worker_test "no cJSON"
fi
if [ -n "$CJ_INC" ]; then
    run_test edf_gen_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -Icomponents/snt4/include -DSNT4_HOST \
        "-DSD_MOUNT_POINT=\"$OUT/edf_gen_card\"" \
        scripts/edf_gen_test.c "$MAIN_DIR/as11_time.c" "$MAIN_DIR/settings_provenance.c" "$MAIN_DIR/settings_resolver.c" \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        $CJ_SRC $CJ_LIB -lz -lm
    # upstream's EDF pipeline property suite (54ae598)
    run_test edf_properties_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -Icomponents/snt4/include -DSNT4_HOST \
        scripts/edf_properties_test.c "$MAIN_DIR/as11_time.c" "$MAIN_DIR/settings_provenance.c" "$MAIN_DIR/settings_resolver.c" \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        $CJ_SRC $CJ_LIB -lz -lm
    # WP3 append-only transaction log: commit/replay, illegal transitions,
    # torn-tail truncation, middle corruption, fault injection, backup restore.
    run_test tx_log_test -I"$SHIM" -I"$MAIN_DIR" -DTX_LOG_HOST -DTX_LOG_FAULT_INJECT \
        -Werror=frame-larger-than=4096 \
        scripts/tx_log_test.c "$MAIN_DIR/tx_log.c"
    # Pure WP4 resolver: identity gate, native/live/conflict decisions and
    # the deterministic revision key.  No file or JSON I/O.
    run_test settings_resolver_test -I"$SHIM" -I"$MAIN_DIR" \
        scripts/settings_resolver_test.c "$MAIN_DIR/settings_resolver.c"
    # Immutable source objects/observations: dedup, idempotence, corruption,
    # orphan pruning.  Host hash is a deterministic test identity.
    run_test source_store_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -DSOURCE_STORE_HOST \
        scripts/source_store_test.c "$MAIN_DIR/source_store.c" "$MAIN_DIR/sb_root_ledger.c" $CJ_SRC $CJ_LIB
    # Oximetry upload-state store: the 64-slot-table overflow that kept
    # re-uploading the same recording.  Needs real cJSON (the shim's Parse
    # returns NULL) and scratch dirs under /tmp for a fake card + state tree.
    run_test upload_ox_test $CJ_INC -I"$SHIM" -I"$UPLOADER_DIR" \
        '-DSD_MOUNT_POINT="/tmp/somnotrace_oxt/sd"' \
        '-DUPLOAD_STATE_DIR="/tmp/somnotrace_oxt/ustate"' \
        scripts/upload_ox_test.c "$UPLOADER_DIR/upload_ox.c" $CJ_SRC $CJ_LIB
    run_test oximetry_canonical_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" \
        -Icomponents/snt4/include -I"$SOMNO_DIR/include" -DSNT4_HOST \
        '-DSD_MOUNT_POINT="/tmp/somnotrace_oxcanon/sd"' \
        scripts/oximetry_canonical_test.c "$MAIN_DIR/oximetry_canonical.c" \
        "$MAIN_DIR/oxyii_trailer.c" "$MAIN_DIR/oximetry_vld3.c" \
        "$MAIN_DIR/oximetry_time.c" \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        $CJ_SRC $CJ_LIB -lz
    # Stage CSV upload-state store: scan/reconcile/fingerprint-reset/clear —
    # the #317 reset path plus the max_days window gating of pending counts.
    run_test upload_stage_test $CJ_INC -I"$SHIM" -I"$UPLOADER_DIR" \
        '-DSD_MOUNT_POINT="/tmp/somnotrace_stt/sd"' \
        '-DUPLOAD_STATE_DIR="/tmp/somnotrace_stt/ustate"' \
        scripts/upload_stage_test.c "$UPLOADER_DIR/upload_stage.c" $CJ_SRC $CJ_LIB
    # BreathingRoom response parsing: per-file results must never become
    # request-level errors, replaced counts as imported, deferred is surfaced.
    run_test br_parse_test $CJ_INC -I"$UPLOADER_DIR" \
        scripts/br_parse_test.c "$UPLOADER_DIR/br_parse.c" $CJ_SRC $CJ_LIB
    run_test br_backend_test $CJ_INC -I"$SHIM" -I"$UPLOADER_DIR" \
        scripts/br_backend_test.c "$UPLOADER_DIR/br_parse.c" $CJ_SRC $CJ_LIB
    run_test snt4_test $CJ_INC -I"$SHIM" -Icomponents/snt4/include -DSNT4_HOST \
        -Werror=frame-larger-than=3072 \
        scripts/snt4_test.c \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        $CJ_SRC $CJ_LIB -lz
    run_check mqtt_live_contract_test python3 scripts/mqtt_live_contract_test.py
    # MQTT lifecycle and lock ordering: the Wi-Fi event path must take no lock (#362).
    run_check mqtt_lifecycle_contract_test python3 scripts/mqtt_lifecycle_contract_test.py
    run_test somno_worker_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -I"$SOMNO_DIR" \
        -I"$SOMNO_DIR/include" -Icomponents/snt4/include -DSNT4_HOST -ffunction-sections -fdata-sections \
        scripts/somno_worker_test.c "$SOMNO_DIR/somno_ml_features.c" \
        "$SOMNO_DIR/somno_stage_csv.c" \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        -Wl,--gc-sections -Wl,--wrap=somno_feat_create -Wl,--wrap=somno_feat_destroy \
        $CJ_SRC $CJ_LIB -lz -lm
    # EDF→SNT import engine (Phase 1 of IMPORT-EDFs.md): synthetic EDF
    # fixtures → native streams/manifests/spools.  -DEDF_IMPORT_HOST keeps
    # the FreeRTOS worker + edf_gen/uploader hooks out; SD_MOUNT_POINT is
    # redirected to scratch space under /tmp.
    run_test edf_import_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -Icomponents/snt4/include \
        -DEDF_IMPORT_HOST -DSOURCE_STORE_HOST -DSNT4_HOST '-DSD_MOUNT_POINT="/tmp/somnotrace_imp/sd"' \
        scripts/edf_import_test.c "$MAIN_DIR/edf_import.c" "$MAIN_DIR/source_store.c" \
        "$MAIN_DIR/as11_time.c" "$MAIN_DIR/settings_provenance.c" \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        $CJ_SRC $CJ_LIB -Wl,--wrap=fopen -lz -lm
    # Round trip: a live night exported by edf_gen, staged as an IMPORT/ card
    # image, imported, and exported again must be byte-identical.  edf_gen's
    # output is the real-card reference, so this catches layout assumptions
    # (e.g. EVE/CSL 0.00 s records) that hand-written fixtures cannot.
    run_test edf_roundtrip_test $CJ_INC -I"$SHIM" -I"$MAIN_DIR" -Icomponents/snt4/include \
        -DEDF_IMPORT_HOST -DSOURCE_STORE_HOST -DSNT4_HOST '-DSD_MOUNT_POINT="/tmp/somnotrace_rt/sd"' \
        scripts/edf_roundtrip_test.c "$MAIN_DIR/edf_import.c" "$MAIN_DIR/source_store.c" \
        "$MAIN_DIR/as11_time.c" "$MAIN_DIR/settings_provenance.c" "$MAIN_DIR/settings_resolver.c" \
        components/snt4/snt4_codec.c components/snt4/snt4_gzip.c \
        components/snt4/snt4_writer.c components/snt4/snt4_reader.c \
        $CJ_SRC $CJ_LIB -lz -lm
fi

# The mutation harness's TEXTUAL layer has nothing else to catch a mistake in it. Every
# other part is checked by running — a badly formed mutant fails to compile and is counted
# stillborn — but a mutant generated on the wrong part of a line still builds and still
# passes, which is precisely how operators inside trailing comments produced survivors that
# no test could ever kill. Needs no compiler, so it runs wherever python3 does.
if command -v python3 >/dev/null 2>&1; then
    run_check upload_http_contract_test env SNT_TEST_SANITIZE="$SANITIZE" \
        python3 scripts/upload_http_contract_test.py
    run_check mutate_host_self_test python3 scripts/mutate_host.py --self-test
    # A Python model of the SNT and EDF layouts.  It compiles no firmware source.
    run_check roundtrip_contract_test python3 scripts/roundtrip_contract_test.py
    # In-process SleepHQ contract check (no network): the capture-hold gate
    # must keep a split night's fragments together in one incremental import
    # under either server-side reconcile semantics, and the parked-group
    # guard must bound retries without stranding a day.
    run_check sleephq_split_upload_contract_test \
        python3 scripts/sleephq_split_upload_contract_test.py
    if [ -f /usr/include/zlib.h ]; then
        run_check ppg_contract_test env PPG_WRITER_TEST_BIN="$OUT/ppg_writer_test" \
            python3 scripts/ppg_contract_test.py
    else
        skip_test ppg_contract_test "no zlib (apt install zlib1g-dev)"
    fi
else
    skip_test mutate_host_self_test "no python3"
    skip_test roundtrip_contract_test "no python3"
    skip_test sleephq_split_upload_contract_test "no python3"
    skip_test ppg_contract_test "no python3"
fi

# somno_ml_test is a parity harness for the SomnoStage C runtime.  Its
# fixtures (model.sstp + SSTF/SSTR/SSTX cases) are exported by the training
# repo and are never present in this repo or CI, so the runnable form is
# gated on SOMNO_ML_ARTIFACTS.  Without it the suite still compiles and links
# the harness — the part that would otherwise bit-rot silently against the
# component headers — but executes nothing.
if [ -n "${SOMNO_ML_ARTIFACTS:-}" ] && [ -d "$SOMNO_ML_ARTIFACTS" ]; then
    run_test somno_ml_test -Icomponents/somno_ml/include -Icomponents/somno_ml \
        components/somno_ml/somno_ml_features.c components/somno_ml/somno_ml_model.c \
        scripts/somno_ml_test.c -lm
else
    run_check somno_ml_test $CC $CFLAGS \
        -Icomponents/somno_ml/include -Icomponents/somno_ml \
        components/somno_ml/somno_ml_features.c components/somno_ml/somno_ml_model.c \
        scripts/somno_ml_test.c -lm -o "$OUT/somno_ml_test"
fi

# Roster check: a test file that exists but is not wired in here would never
# run and nobody would notice.  Discovered from the tree, not from a list.
# Python and JavaScript tests count too: mqtt_lifecycle_contract_test.py sat here
# without a caller because only *_test.c was looked at.
#
# Not run on purpose: oximetry_contract_test.py talks to the live SleepHQ service
# and needs an account, so it is a tool to run by hand.
known="$known oximetry_contract_test"
for src in scripts/*_test.c scripts/*_test.py scripts/*_test.js; do
    [ -e "$src" ] || continue
    name=$(basename "$src"); name=${name%.*}
    case " $known " in
        *" $name "*) ;;
        *) echo "### $name: NOT WIRED into $0 — add a run_test or run_check line for $src"; failed=$((failed + 1)) ;;
    esac
done

echo "host tests: $ran run, $failed failed, $skipped skipped"
[ $failed = 0 ]
