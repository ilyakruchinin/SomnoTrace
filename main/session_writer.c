/*
 * SomnoTrace - Session data writer for SD card storage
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

/* ────────────────────────────────────────────────────────────────────
 *  Architecture (see spec/archive/TODO-resume-after-reboot-take3.md)
 *
 *  Two persistent workers own everything that can block:
 *
 *   sw_storage  — owns every session file and every filesystem operation:
 *                 mkdir, open, header write, sample write, event write,
 *                 header update, fsync, close, manifest write, checkpoint.
 *                 Created once at init with a static command queue.
 *
 *   sw_post     — owns the post-stop pipeline: the stop-time GetDateTime
 *                 RPC, post-therapy spool collection, EDF generation and
 *                 the upload trigger.  Created once at init; no per-stop
 *                 task allocation (a failed allocation used to leave a
 *                 session that was never finalised).
 *
 *  The BLE notification path performs NO filesystem I/O.  It appends
 *  samples to a producer-owned batch and enqueues:
 *      - lifecycle commands (open / finalize)
 *      - immutable stream batches (flow+pressure travel together)
 *      - event records (pre-formatted JSON strings)
 *
 *  Flow and pressure share one batch descriptor and one sample count so
 *  they can never drift out of lockstep.  Batches are drawn from a small
 *  per-session PSRAM pool, so a slow card produces a bounded, counted
 *  backlog instead of silent sample loss.
 *
 *  Durability ordering per commit (never claim durability early):
 *      1. write detached batch payloads
 *      2. fflush data
 *      3. update stream headers
 *      4. fsync every affected stream
 *      5. write the checkpoint slot
 *      6. fsync the checkpoint
 * ──────────────────────────────────────────────────────────────────── */

#include "session_writer.h"
#include "session_graph.h"
#include "session_gap.h"
#include "session_detect.h"
#include "session_stream_guard.h"
#include "sd_storage.h"
#include "as11_ble.h"
#include "bsp_display.h"
#include "post_therapy.h"
#include "edf_gen.h"
#include "as11_time.h"
#include "uploader.h"
#include "time_sync.h"
#include "therapy_alert.h"
#include "mqtt_manager.h"
#include "crash_diag.h"
#include "snt_format.h"
#include "snt4_writer.h"
#include "snt4_reader.h"
#include "snt4_gzip.h"
#include "as11_events.h"
#include "event_json.h"
#include "somno_ml.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include <sys/time.h>
#include <errno.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "cJSON.h"
#include "psram_task.h"

static const char *TAG = "session";

/* Millisecond-precision NTP wall-clock timestamp so CPAP session start/end
 * align with gettimeofday()-stamped live PPG streams without 0..999 ms
 * integer-second truncation jitter. */
static int64_t sw_now_epoch_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000);
}

/* ── Recovery journal (.ckpt) ─────────────────────────────────────────
 * Fixed-size binary journal with two alternating slots.  A checkpoint is
 * only written after the data it describes has been fsync'd, so it can
 * never over-promise.  Recovery picks the slot with the highest sequence
 * number and a valid CRC, which makes a torn write during the checkpoint
 * update harmless (the older slot is still intact). */

#define CKPT_MAGIC      0x534E5443u   /* "SNTC" */
#define CKPT_VERSION    1
#define CKPT_SLOTS      2

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t seq;              /* monotonically increasing               */
    uint32_t flow_count;       /* durable per-stream record counts       */
    uint32_t press_count;
    uint32_t flow_mm_count;
    uint32_t sa2_count;
    uint32_t pld_count;
    int64_t  start_epoch_ms;
    int64_t  elapsed_us;       /* monotonic since session start          */
    int64_t  last_stream_us;   /* monotonic at last StreamData received   */
    uint32_t crc32;            /* over all preceding bytes               */
} snt_ckpt_t;

#define CKPT_SLOT_SIZE  sizeof(snt_ckpt_t)

/* ── Buffer geometry ──────────────────────────────────────────────────
 * Capacities are per batch, and a session holds SW_BATCH_POOL batches, so
 * total producer headroom is capacity × pool.  That is a better use of
 * RAM than one larger buffer: it absorbs a slow card without ever letting
 * the producer block on I/O. */

#define BRP_CAP              1500   /* 60 s @ 25 Hz, per channel */
#define SA2_CAP               180   /* 180 s @ 1 Hz              */
#define PLD_CAP               300   /* 600 s @ 0.5 Hz            */
#define BRP_COMMIT_THRESHOLD 1400   /* hand off before clipping  */
#define SW_BATCH_POOL           3

/* Maximum time therapy data may sit uncommitted.  Configurable policy
 * rather than a hardcoded tick: this bounds crash loss.  30 s is the
 * deliberate starting point — tightening it increases SD activity, which
 * is still a suspect for the INT_WDT reset. */
#ifndef SW_COMMIT_INTERVAL_MS
#define SW_COMMIT_INTERVAL_MS   30000
#endif

/* Close an orphaned session when StreamData stops arriving (missed
 * TherapyStop with no following TherapyStart).  Monotonic, not wall clock. */
#ifndef SW_STALE_TIMEOUT_MS
#define SW_STALE_TIMEOUT_MS     600000   /* 10 min */
#endif

/* SW_SPLIT_GAP_MS and the gap policy it belongs to live in session_gap.h, so
 * the pad ceiling and the split threshold cannot drift apart again (#279). */

/* Ignore a repeated TherapyStart this soon after a session started; it is
 * an echo, not a new therapy cycle. */
#define SW_START_DEBOUNCE_MS    15000

#define SW_STORAGE_QUEUE_LEN    24
#define SW_POST_QUEUE_LEN        4
#define MAX_SESSION_DIR_LEN    128

/* ── Stream batch ─────────────────────────────────────────────────────
 * Immutable once handed to the storage worker.  Flow and pressure share
 * n_brp: they are appended in lockstep and must be written in lockstep. */

typedef struct {
    int16_t  brp_flow[BRP_CAP];
    int16_t  brp_press[BRP_CAP];
    uint32_t n_brp;
    int16_t  sa2_hr[SA2_CAP];
    int16_t  sa2_spo2[SA2_CAP];
    uint32_t n_sa2;
    int16_t  pld[PLD_CAP][12];
    uint32_t n_pld;
    int64_t  elapsed_us;      /* monotonic span covered by this batch */
    int64_t  last_stream_us;
} stream_batch_t;

/* ── Storage worker commands ──────────────────────────────────────── */

typedef enum {
    SW_CMD_OPEN = 0,   /* create dir, open files, sync headers        */
    SW_CMD_BATCH,      /* write one detached batch                    */
    SW_CMD_EVENT,      /* write one pre-formatted JSON event line     */
    SW_CMD_FINALIZE,   /* final commit, close, write manifest         */
} sw_cmd_type_t;

typedef struct {
    sw_cmd_type_t     type;
    session_writer_t *s;
    stream_batch_t   *batch;        /* SW_CMD_BATCH: returned to pool  */
    char             *event_json;   /* SW_CMD_EVENT: worker frees      */
    /* SW_CMD_FINALIZE payload */
    int64_t           end_epoch_ms;
    int64_t           clock_drift_ms;
    bool              drift_valid;
    const char       *drift_source;
    int64_t           drift_measured_at_ms;
    const char       *state;        /* static string                   */
    bool              free_session; /* worker owns the struct (no sw_post) */
    SemaphoreHandle_t done;
} sw_cmd_t;

/* ── Post-stop pipeline job ───────────────────────────────────────── */

typedef struct {
    session_writer_t *s;            /* freed by sw_post when done      */
    int64_t           end_epoch_ms;
    const char       *state;        /* "completed" | "timed_out" | ... */
    bool              allow_ble;    /* false when BLE is the reason    */
} sw_post_job_t;

/* ── Per-stream file state (storage worker only) ──────────────────── */

typedef struct {
    int16_t flow_min[BRP_CAP / 25 + 1];
    int16_t flow_max[BRP_CAP / 25 + 1];
    int16_t pld_ch[12][PLD_CAP];
} sw_planar_scratch_t;

typedef struct {
    snt4_writer_t *w4;
    uint32_t sample_count;   /* durable records written (per channel) */
} stream_files_t;

struct session_writer {
    /* ── identity (set by producer at create, dir/id finalised by worker) */
    char     dir[MAX_SESSION_DIR_LEN];
    char     session_id[40];
    bool     event_start;
    const char *stop_reason;
    int64_t  start_time_us;
    int64_t  start_epoch_ms;
    int64_t  end_time_us;
    int64_t  end_epoch_ms;

    /* ── producer state ──────────────────────────────────────────── */
    volatile bool     active;
    SemaphoreHandle_t fill_mutex;
    stream_batch_t   *fill;          /* current producer batch          */
    QueueHandle_t     batch_pool;    /* free stream_batch_t*            */
    stream_batch_t   *batches[SW_BATCH_POOL];

    uint8_t  sa2_countdown;
    uint8_t  pld_countdown;

    /* missing-packet compensation / hold-last-value cache */
    int64_t  prev_stream_ms;
    bool     prev_stream_ms_valid;
    int16_t  last_flow, last_press;
    bool     last_brp_valid;
    int16_t  last_hr, last_spo2;
    bool     last_hr_valid, last_spo2_valid;
    int16_t  last_pld[12];
    bool     last_pld_valid;

    /* ── stats (producer writes, worker reads at finalize) ────────── */
    uint32_t stream_notifications;
    uint32_t gap_events;
    uint32_t gap_missing_total;
    uint32_t gap_long_events;      /* uncompensated discontinuities    */
    uint64_t gap_long_ms_total;
    int64_t  gap_long_first_ms;    /* offset from session start        */
    int64_t  gap_long_last_ms;
    uint32_t brp_dropped;
    uint32_t sa2_dropped;
    uint32_t pld_dropped;
    uint32_t batch_dropped;
    uint32_t event_dropped;

    /* ── monotonic activity tracking (watchdog) ───────────────────── */
    volatile int64_t last_stream_us;

    /* ── storage worker state ─────────────────────────────────────── */
    stream_files_t flow;
    stream_files_t press;
    stream_files_t sa2;
    stream_files_t pld_f;
    snt4_writer_t *w_overview;
    sw_planar_scratch_t *scratch;
    FILE    *f_ckpt;
    uint32_t flow_mm_count;
    int16_t  flow_mm_rem_min;
    int16_t  flow_mm_rem_max;
    uint8_t  flow_mm_rem_fill;
    uint32_t ckpt_seq;
    int64_t  committed_elapsed_us;
    int64_t  committed_last_stream_us;
    bool     files_open;
    bool     have_uncommitted;

    /* ── failure state (worker writes, anyone reads) ──────────────── */
    volatile bool storage_failed;
    volatile uint32_t io_errors;
    char     first_io_error[80];
    bool     aborted_empty;

    /* ── drift / timing metadata (filled at finalize) ─────────────── */
    int64_t  clock_drift_ms;
    bool     clock_drift_valid;
    const char *clock_drift_source;
    int64_t  clock_drift_measured_at_ms;
};

/* ── Module state ─────────────────────────────────────────────────── */

static session_writer_t *s_active = NULL;
static SemaphoreHandle_t s_active_mutex = NULL;

/* Set while the post worker is processing a finalized session (from
 * sw_request_finalize through BLE post-therapy collection and EDF export;
 * see session_writer_post_active). */
static volatile bool s_post_active;
static volatile int  s_post_in_flight;
static QueueHandle_t     s_storage_q = NULL;
static QueueHandle_t     s_post_q = NULL;
static TaskHandle_t      s_storage_task = NULL;
static TaskHandle_t      s_post_task = NULL;
static bool              s_ready = false;

/* Therapy / standby / mode detection state (RAM-only; see session_detect.h).
 * therapy_stopped starts false after reset to arm mid-therapy recovery. */
static sw_detect_t s_detect = {0};

/* Live-stream liveness & recovery state (shared between notif_proc_task
 * and sw_storage_task; guarded by s_stream_guard_mux). */
static sw_stream_guard_t s_stream_guard = {0};
static portMUX_TYPE      s_stream_guard_mux = portMUX_INITIALIZER_UNLOCKED;

/* TherapyStart de-duplication: an echoed start must not rotate a healthy
 * session, but a genuine one must (a missed TherapyStop otherwise glues
 * two nights together, and StreamData keeps resetting any timeout). */
static char    s_last_start_report[32] = {0};

static volatile bool s_snc_changed = false;
static volatile int64_t s_snc_value = -1;

static char s_device_addr[32] = {0};
static char s_client_id[64] = {0};

static void sw_request_finalize(session_writer_t *s, const char *state,
                                int64_t end_epoch_ms, bool allow_ble);

/* ── Helpers ──────────────────────────────────────────────────────── */


static void make_session_id(char *out, size_t out_len)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    snprintf(out, out_len, "%04d%02d%02d_%02d%02d%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static uint32_t snt_record_bytes(const snt_header_t *h)
{
    uint32_t n = (uint32_t)h->n_channels * (uint32_t)h->sample_bytes;
    return n ? n : 2;
}

/* ── Storage latency instrumentation ─────────────────────────────────
 * The INT_WDT root cause is still unknown and SDMMC is the leading suspect,
 * so every blocking filesystem operation is timed.  This is the evidence
 * that must exist BEFORE the commit interval is shortened: tightening it
 * increases SD activity, and if a long driver critical section is the
 * culprit, that would make the crash more frequent rather than less. */

typedef enum {
    SW_OP_OPEN = 0,
    SW_OP_WRITE,
    SW_OP_FLUSH,
    SW_OP_HEADER,
    SW_OP_FSYNC,
    SW_OP_MANIFEST,
    SW_OP_CKPT,
    SW_OP_COUNT
} sw_op_t;

static const char *const sw_op_names[SW_OP_COUNT] = {
    "open", "write", "flush", "header", "fsync", "manifest", "ckpt"
};

static struct {
    uint32_t max_us[SW_OP_COUNT];
    uint64_t total_us[SW_OP_COUNT];
    uint32_t count[SW_OP_COUNT];
    uint32_t over_100ms;
    uint32_t over_1s;
} s_lat;

/* Slow enough to be worth a line in the log on its own. */
#define SW_SLOW_OP_US   250000

static inline int64_t lat_begin(void) { return esp_timer_get_time(); }

static void lat_end(sw_op_t op, int64_t t0)
{
    int64_t dt = esp_timer_get_time() - t0;
    if (dt < 0) return;
    uint32_t us = (uint32_t)dt;
    if (us > s_lat.max_us[op]) s_lat.max_us[op] = us;
    s_lat.total_us[op] += us;
    s_lat.count[op]++;
    if (us >= 1000000) s_lat.over_1s++;
    else if (us >= 100000) s_lat.over_100ms++;
    if (us >= SW_SLOW_OP_US) {
        ESP_LOGW(TAG, "slow SD %s: %u ms (core %d)", sw_op_names[op],
                 (unsigned)(us / 1000), xPortGetCoreID());
    }
}

static void lat_report(void)
{
    ESP_LOGI(TAG, "SD latency (max/avg us): "
             "write=%u/%u flush=%u/%u header=%u/%u fsync=%u/%u "
             "ckpt=%u/%u manifest=%u/%u open=%u/%u; >100ms=%u >1s=%u",
             (unsigned)s_lat.max_us[SW_OP_WRITE],
             (unsigned)(s_lat.count[SW_OP_WRITE] ? s_lat.total_us[SW_OP_WRITE] / s_lat.count[SW_OP_WRITE] : 0),
             (unsigned)s_lat.max_us[SW_OP_FLUSH],
             (unsigned)(s_lat.count[SW_OP_FLUSH] ? s_lat.total_us[SW_OP_FLUSH] / s_lat.count[SW_OP_FLUSH] : 0),
             (unsigned)s_lat.max_us[SW_OP_HEADER],
             (unsigned)(s_lat.count[SW_OP_HEADER] ? s_lat.total_us[SW_OP_HEADER] / s_lat.count[SW_OP_HEADER] : 0),
             (unsigned)s_lat.max_us[SW_OP_FSYNC],
             (unsigned)(s_lat.count[SW_OP_FSYNC] ? s_lat.total_us[SW_OP_FSYNC] / s_lat.count[SW_OP_FSYNC] : 0),
             (unsigned)s_lat.max_us[SW_OP_CKPT],
             (unsigned)(s_lat.count[SW_OP_CKPT] ? s_lat.total_us[SW_OP_CKPT] / s_lat.count[SW_OP_CKPT] : 0),
             (unsigned)s_lat.max_us[SW_OP_MANIFEST],
             (unsigned)(s_lat.count[SW_OP_MANIFEST] ? s_lat.total_us[SW_OP_MANIFEST] / s_lat.count[SW_OP_MANIFEST] : 0),
             (unsigned)s_lat.max_us[SW_OP_OPEN],
             (unsigned)(s_lat.count[SW_OP_OPEN] ? s_lat.total_us[SW_OP_OPEN] / s_lat.count[SW_OP_OPEN] : 0),
             (unsigned)s_lat.over_100ms, (unsigned)s_lat.over_1s);
}

/* Record an I/O failure once, loudly, and surface it to the user.  Silent
 * loss becoming visible loss is most of the value of this path. */
static void io_fail(session_writer_t *s, const char *what)
{
    if (!s) return;
    s->io_errors++;
    if (!s->storage_failed) {
        s->storage_failed = true;
        snprintf(s->first_io_error, sizeof(s->first_io_error), "%s: %s",
                 what, strerror(errno));
        ESP_LOGE(TAG, "STORAGE FAILURE (%s) — errno=%d (%s)",
                 what, errno, strerror(errno));
        bsp_display_set_notice("SD write error");
    } else {
        ESP_LOGW(TAG, "storage error #%u (%s)", (unsigned)s->io_errors, what);
    }
}

static bool write_exact(session_writer_t *s, FILE *f, const void *data,
                        size_t len, const char *what)
{
    if (!f || len == 0) return f != NULL;
    int64_t t0 = lat_begin();
    size_t n = fwrite(data, 1, len, f);
    lat_end(SW_OP_WRITE, t0);
    if (n != len) {
        io_fail(s, what);
        return false;
    }
    return true;
}

/* ── SNTv4 schema emitters ────────────────────────────────────────── */

static const snt4_channel_desc_t k_sw_ch_flow[1] = {
    { .name = "flow", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
};
static const snt4_channel_desc_t k_sw_ch_press[1] = {
    { .name = "press", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
};
static const snt4_channel_desc_t k_sw_ch_mm[2] = {
    { .name = "flow_min", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "flow_max", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
};
static const snt4_channel_desc_t k_sw_ch_sa2[2] = {
    { .name = "pulse", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "spo2",  .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
};
static const snt4_channel_desc_t k_sw_ch_pld[12] = {
    { .name = "mask_press",    .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "therapy_press", .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "epr_press",     .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "leak",          .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "resp_rate",     .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "tid_vol",       .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "min_vent",      .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "tgt_vent",      .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "ie_ratio",      .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "snore",         .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "flow_lim",      .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
    { .name = "insp_time",     .dtype = SNT4_DTYPE_I16, .encoding_override = -1 },
};

static bool write_cpap_flow_schema(snt4_writer_t *w, bool is_press)
{
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"stream_type\":\"%s\",\"source\":\"resmed_as11\",\"kind\":\"periodic\","
             "\"period_us\":[40000,1],\"default_encoding\":1,"
             "\"channels\":[{\"name\":\"%s\",\"unit\":\"%s\",\"dtype\":\"i16\",\"scale\":%s,\"missing\":-32768}]}",
             is_press ? "cpap.press" : "cpap.flow",
             is_press ? "press" : "flow",
             is_press ? "cmH2O" : "L/min",
             is_press ? "0.01" : "0.6");
    return w && snt4_writer_write_schema(w, 1u, 0u, buf) == 0;
}

static bool write_cpap_overview_schemas(snt4_writer_t *w)
{
    if (!w) return false;
    static const char *const s_mm =
        "{\"stream_type\":\"cpap.flow_mm\",\"source\":\"resmed_as11\",\"kind\":\"periodic\","
        "\"period_us\":[1000000,1],\"default_encoding\":1,\"channels\":["
        "{\"name\":\"flow_min\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.6,\"missing\":-32768},"
        "{\"name\":\"flow_max\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.6,\"missing\":-32768}]}";
    static const char *const s_sa2 =
        "{\"stream_type\":\"cpap.sa2\",\"source\":\"resmed_as11\",\"kind\":\"periodic\","
        "\"period_us\":[1000000,1],\"default_encoding\":1,\"channels\":["
        "{\"name\":\"pulse\",\"unit\":\"bpm\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"spo2\",\"unit\":\"%\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768}]}";
    static const char *const s_pld =
        "{\"stream_type\":\"cpap.pld\",\"source\":\"resmed_as11\",\"kind\":\"periodic\","
        "\"period_us\":[2000000,1],\"default_encoding\":1,\"channels\":["
        "{\"name\":\"mask_press\",\"unit\":\"cmH2O\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"therapy_press\",\"unit\":\"cmH2O\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"epr_press\",\"unit\":\"cmH2O\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"leak\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.6,\"missing\":-32768},"
        "{\"name\":\"resp_rate\",\"unit\":\"bpm\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"tid_vol\",\"unit\":\"L\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"min_vent\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"tgt_vent\",\"unit\":\"L/min\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"ie_ratio\",\"unit\":\"%\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"snore\",\"unit\":\"index\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"flow_lim\",\"unit\":\"index\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768},"
        "{\"name\":\"insp_time\",\"unit\":\"s\",\"dtype\":\"i16\",\"scale\":0.01,\"missing\":-32768}]}";
    return snt4_writer_write_schema(w, 1u, 0u, s_mm) == 0 &&
           snt4_writer_write_schema(w, 2u, 0u, s_pld) == 0 &&
           snt4_writer_write_schema(w, 3u, 0u, s_sa2) == 0;
}

/* ── Batch pool ───────────────────────────────────────────────────── */

static void batch_reset(stream_batch_t *b)
{
    b->n_brp = 0;
    b->n_sa2 = 0;
    b->n_pld = 0;
    b->elapsed_us = 0;
    b->last_stream_us = 0;
}

static bool batch_pool_create(session_writer_t *s)
{
    s->batch_pool = xQueueCreate(SW_BATCH_POOL, sizeof(stream_batch_t *));
    if (!s->batch_pool) return false;
    for (int i = 0; i < SW_BATCH_POOL; i++) {
        /* Large sample buffers live in PSRAM: they are never touched from an
         * ISR, and internal RAM is shared with Wi-Fi/BLE DMA. */
        s->batches[i] = heap_caps_calloc(1, sizeof(stream_batch_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s->batches[i]) {
            s->batches[i] = calloc(1, sizeof(stream_batch_t));
        }
        if (!s->batches[i]) {
            ESP_LOGE(TAG, "batch pool alloc failed at %d", i);
            return false;
        }
        if (i > 0) {
            /* batches[0] becomes the initial fill buffer. */
            xQueueSend(s->batch_pool, &s->batches[i], 0);
        }
    }
    s->fill = s->batches[0];
    batch_reset(s->fill);
    return true;
}

static void batch_pool_destroy(session_writer_t *s)
{
    if (s->batch_pool) {
        stream_batch_t *b;
        while (xQueueReceive(s->batch_pool, &b, 0) == pdTRUE) { /* drain */ }
        vQueueDelete(s->batch_pool);
        s->batch_pool = NULL;
    }
    for (int i = 0; i < SW_BATCH_POOL; i++) {
        free(s->batches[i]);
        s->batches[i] = NULL;
    }
    s->fill = NULL;
}

/* Hand the current fill batch to the storage worker and take a fresh one.
 * Caller holds fill_mutex.  Returns false if the batch could not be handed
 * off (pool exhausted or queue full) — the caller keeps filling and the
 * loss is counted, never silent. */
static bool swap_and_enqueue_locked(session_writer_t *s)
{
    if (!s->fill || s->fill->n_brp == 0) {
        if (!s->fill || (s->fill->n_sa2 == 0 && s->fill->n_pld == 0))
            return true;   /* nothing to commit */
    }

    stream_batch_t *next = NULL;
    if (xQueueReceive(s->batch_pool, &next, 0) != pdTRUE) {
        s->batch_dropped++;
        return false;
    }

    stream_batch_t *full = s->fill;
    full->last_stream_us = s->last_stream_us;
    full->elapsed_us = esp_timer_get_time() - s->start_time_us;

    sw_cmd_t cmd = { .type = SW_CMD_BATCH, .s = s, .batch = full };
    if (xQueueSend(s_storage_q, &cmd, 0) != pdTRUE) {
        /* Put the spare back; keep filling the current batch. */
        xQueueSend(s->batch_pool, &next, 0);
        s->batch_dropped++;
        return false;
    }

    batch_reset(next);
    s->fill = next;
    return true;
}

static void producer_commit(session_writer_t *s)
{
    if (!s || !s->fill_mutex) return;
    xSemaphoreTake(s->fill_mutex, portMAX_DELAY);
    swap_and_enqueue_locked(s);
    xSemaphoreGive(s->fill_mutex);
}

/* ── Checkpoint ───────────────────────────────────────────────────── */

static void ckpt_write(session_writer_t *s)
{
    if (!s->f_ckpt) return;

    snt_ckpt_t c = {
        .magic = CKPT_MAGIC,
        .version = CKPT_VERSION,
        .reserved = 0,
        .seq = ++s->ckpt_seq,
        .flow_count = s->flow.sample_count,
        .press_count = s->press.sample_count,
        .flow_mm_count = s->flow_mm_count,
        .sa2_count = s->sa2.sample_count,
        .pld_count = s->pld_f.sample_count,
        .start_epoch_ms = s->start_epoch_ms,
        .elapsed_us = s->committed_elapsed_us,
        .last_stream_us = s->committed_last_stream_us,
        .crc32 = 0,
    };
    c.crc32 = esp_rom_crc32_le(0, (const uint8_t *)&c,
                               sizeof(c) - sizeof(uint32_t));

    int64_t t0 = lat_begin();
    long off = (long)((s->ckpt_seq % CKPT_SLOTS) * CKPT_SLOT_SIZE);
    if (fseek(s->f_ckpt, off, SEEK_SET) != 0) { io_fail(s, "ckpt seek"); return; }
    if (!write_exact(s, s->f_ckpt, &c, sizeof(c), "ckpt write")) return;
    if (fflush(s->f_ckpt) != 0) { io_fail(s, "ckpt flush"); return; }
    if (fsync(fileno(s->f_ckpt)) != 0) io_fail(s, "ckpt fsync");
    lat_end(SW_OP_CKPT, t0);
}

/* Read the newest valid checkpoint slot.  Returns false if none. */
static bool ckpt_read_best(const char *path, snt_ckpt_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool found = false;
    for (int i = 0; i < CKPT_SLOTS; i++) {
        snt_ckpt_t c;
        if (fseek(f, (long)(i * CKPT_SLOT_SIZE), SEEK_SET) != 0) break;
        if (fread(&c, 1, sizeof(c), f) != sizeof(c)) continue;
        if (c.magic != CKPT_MAGIC || c.version != CKPT_VERSION) continue;
        uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)&c,
                                        sizeof(c) - sizeof(uint32_t));
        if (crc != c.crc32) continue;
        if (!found || c.seq > out->seq) { *out = c; found = true; }
    }
    fclose(f);
    return found;
}

/* ── Storage worker: file lifecycle ───────────────────────────────── */

static void storage_open(session_writer_t *s)
{
    char path[MAX_SESSION_DIR_LEN + 64];
    int64_t t_open = lat_begin();

    if (mkdir(s->dir, 0775) != 0 && errno != EEXIST) {
        ESP_LOGE(TAG, "failed to create noon-day dir %s: %s",
                 s->dir, strerror(errno));
        io_fail(s, "mkdir");
        return;
    }

    /* DST fallback / same-second restart: the same local timestamp can occur
     * twice.  Resolve here (worker context) rather than on the notification
     * path, then keep the resolved id — sw_post reads it only after this
     * command has run. */
    {
        struct stat st, st_ov;
        char ov_path[MAX_SESSION_DIR_LEN + 64];
        snprintf(path, sizeof(path), "%s/%s_flow.snt", s->dir, s->session_id);
        snprintf(ov_path, sizeof(ov_path), "%s/%s_overview.snt", s->dir, s->session_id);
        if (stat(path, &st) == 0 || stat(ov_path, &st_ov) == 0) {
            /* Bounded so "<base>_<n>" always fits in session_id. */
            char base[32];
            strlcpy(base, s->session_id, sizeof(base));
            bool resolved = false;
            for (int n = 2; n < 100; n++) {
                snprintf(path, sizeof(path), "%s/%s_%d_flow.snt", s->dir, base, n);
                snprintf(ov_path, sizeof(ov_path), "%s/%s_%d_overview.snt", s->dir, base, n);
                if (stat(path, &st) != 0 && stat(ov_path, &st_ov) != 0) {
                    snprintf(s->session_id, sizeof(s->session_id), "%s_%d", base, n);
                    resolved = true;
                    break;
                }
            }
            if (!resolved) {
                ESP_LOGE(TAG, "cannot find unique session prefix for %s", base);
                io_fail(s, "session id collision");
                return;
            }
        }
    }

    s->scratch = heap_caps_calloc(1, sizeof(sw_planar_scratch_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->scratch) s->scratch = calloc(1, sizeof(sw_planar_scratch_t));

    int64_t start_ms = s->start_epoch_ms;
    bool ok = (s->scratch != NULL);

    snprintf(path, sizeof(path), "%s/%s_flow.snt", s->dir, s->session_id);
    s->flow.w4 = ok ? snt4_writer_open(path, false) : NULL;
    ok = ok && write_cpap_flow_schema(s->flow.w4, false);

    snprintf(path, sizeof(path), "%s/%s_press.snt", s->dir, s->session_id);
    s->press.w4 = ok ? snt4_writer_open(path, false) : NULL;
    ok = ok && write_cpap_flow_schema(s->press.w4, true);

    snprintf(path, sizeof(path), "%s/%s_overview.snt", s->dir, s->session_id);
    s->w_overview = ok ? snt4_writer_open(path, false) : NULL;
    ok = ok && write_cpap_overview_schemas(s->w_overview);
    if (ok) {
        char meta[192];
        snprintf(meta, sizeof(meta),
                 "{\"session_id\":\"%s\",\"start_epoch_ms\":%lld,\"fmt\":4}",
                 s->session_id, (long long)start_ms);
        ok = (snt4_writer_write_meta(s->w_overview, meta) == 0);
    }

    /* Save start provenance before a reset can force boot-time recovery. */
    snprintf(path, sizeof(path), "%s/%s_session.json", s->dir, s->session_id);
    FILE *active = fopen(path, "w");
    bool saved = active && fprintf(active, "{\"state\":\"active\",\"start_reason\":\"%s\"}",
                                   s->event_start ? "event" : "heuristic") > 0 &&
                 fflush(active) == 0 && fsync(fileno(active)) == 0;
    if (active && fclose(active) != 0) saved = false;
    if (!saved) ESP_LOGW(TAG, "cannot persist session origin for boot recovery");
    snprintf(path, sizeof(path), "%s/%s.ckpt", s->dir, s->session_id);
    s->f_ckpt = fopen(path, "wb+");
    if (!s->f_ckpt) ESP_LOGW(TAG, "failed to open checkpoint file (non-fatal)");

    if (!ok) {
        ESP_LOGE(TAG, "failed to open/initialise SNTv4 files for %s", s->session_id);
        io_fail(s, "session open");
        return;
    }

    if (snt4_writer_flush(s->flow.w4, true) != 0 ||
        snt4_writer_flush(s->press.w4, true) != 0 ||
        snt4_writer_flush(s->w_overview, true) != 0) {
        io_fail(s, "open flush");
    }

    s->files_open = true;
    s->flow_mm_rem_min = INT16_MAX;
    s->flow_mm_rem_max = INT16_MIN;
    s->flow_mm_rem_fill = 0;
    s->committed_elapsed_us = 0;
    s->committed_last_stream_us = 0;
    ckpt_write(s);
    lat_end(SW_OP_OPEN, t_open);

    ESP_LOGI(TAG, "=== SESSION STARTED: %s ===", s->session_id);
    ESP_LOGI(TAG, "dir: %s", s->dir);
}

/* Write one detached batch into SNTv4 streams. No locks held: the batch is immutable. */
static void storage_write_batch(session_writer_t *s, stream_batch_t *b)
{
    if (!s->files_open || !s->scratch) return;
    int64_t t0 = lat_begin();

    int64_t base_us = s->start_epoch_ms * 1000LL;

    if (b->n_brp > 0) {
        int64_t f_t0 = base_us + (int64_t)s->flow.sample_count * 40000LL;
        uint64_t f_dur = (uint64_t)b->n_brp * 40000ULL;
        const void *f_ptrs[1] = { b->brp_flow };
        const void *p_ptrs[1] = { b->brp_press };
        if (snt4_writer_write_block(s->flow.w4, 1u, f_t0, f_dur, b->n_brp,
                                    0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                    k_sw_ch_flow, f_ptrs, 1) != 0) {
            io_fail(s, "flow write");
            lat_end(SW_OP_WRITE, t0);
            return;
        }
        if (snt4_writer_write_block(s->press.w4, 1u, f_t0, f_dur, b->n_brp,
                                    0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                    k_sw_ch_press, p_ptrs, 1) != 0) {
            io_fail(s, "press write");
            lat_end(SW_OP_WRITE, t0);
            return;
        }

        uint32_t n_sec = 0;
        int16_t fmn = s->flow_mm_rem_min;
        int16_t fmx = s->flow_mm_rem_max;
        uint8_t fill = s->flow_mm_rem_fill;
        for (uint32_t i = 0; i < b->n_brp; i++) {
            int16_t fv = b->brp_flow[i];
            if (fv != SNT_MISSING) {
                if (fv < fmn) fmn = fv;
                if (fv > fmx) fmx = fv;
            }
            if (++fill == 25u) {
                if (fmn == INT16_MAX) { fmn = fmx = SNT_MISSING; }
                s->scratch->flow_min[n_sec] = fmn;
                s->scratch->flow_max[n_sec] = fmx;
                n_sec++;
                fmn = INT16_MAX;
                fmx = INT16_MIN;
                fill = 0;
            }
        }
        if (n_sec > 0) {
            int64_t mm_t0 = base_us + (int64_t)s->flow_mm_count * 1000000LL;
            uint64_t mm_dur = (uint64_t)n_sec * 1000000ULL;
            const void *mm_ptrs[2] = { s->scratch->flow_min, s->scratch->flow_max };
            if (snt4_writer_write_block(s->w_overview, 1u, mm_t0, mm_dur, n_sec,
                                        0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                        k_sw_ch_mm, mm_ptrs, 2) != 0) {
                io_fail(s, "flow_mm write");
                lat_end(SW_OP_WRITE, t0);
                return;
            }
            s->flow_mm_count += n_sec;
        }
        s->flow_mm_rem_min = fmn;
        s->flow_mm_rem_max = fmx;
        s->flow_mm_rem_fill = fill;
        s->flow.sample_count += b->n_brp;
        s->press.sample_count += b->n_brp;
    }

    if (b->n_sa2 > 0) {
        int64_t s_t0 = base_us + (int64_t)s->sa2.sample_count * 1000000LL;
        uint64_t s_dur = (uint64_t)b->n_sa2 * 1000000ULL;
        const void *sa2_ptrs[2] = { b->sa2_hr, b->sa2_spo2 };
        if (snt4_writer_write_block(s->w_overview, 3u, s_t0, s_dur, b->n_sa2,
                                    0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                    k_sw_ch_sa2, sa2_ptrs, 2) != 0) {
            io_fail(s, "sa2 write");
            lat_end(SW_OP_WRITE, t0);
            return;
        }
        s->sa2.sample_count += b->n_sa2;
    }

    if (b->n_pld > 0) {
        for (uint32_t i = 0; i < b->n_pld; i++) {
            for (int c = 0; c < 12; c++)
                s->scratch->pld_ch[c][i] = b->pld[i][c];
        }
        const void *pld_ptrs[12];
        for (int c = 0; c < 12; c++)
            pld_ptrs[c] = s->scratch->pld_ch[c];
        int64_t p_t0 = base_us + (int64_t)s->pld_f.sample_count * 2000000LL;
        uint64_t p_dur = (uint64_t)b->n_pld * 2000000ULL;
        if (snt4_writer_write_block(s->w_overview, 2u, p_t0, p_dur, b->n_pld,
                                    0u, SNT4_ENC_PLANAR_DELTA_VARINT,
                                    k_sw_ch_pld, pld_ptrs, 12) != 0) {
            io_fail(s, "pld write");
            lat_end(SW_OP_WRITE, t0);
            return;
        }
        s->pld_f.sample_count += b->n_pld;
    }

    lat_end(SW_OP_WRITE, t0);

    if (b->elapsed_us > s->committed_elapsed_us)
        s->committed_elapsed_us = b->elapsed_us;
    if (b->last_stream_us > s->committed_last_stream_us)
        s->committed_last_stream_us = b->last_stream_us;

    s->have_uncommitted = true;
}

/* Ordered durability commit: flush compressed gzip members → fsync → checkpoint. */
static void storage_commit(session_writer_t *s)
{
    if (!s->files_open || !s->have_uncommitted) return;

    snt4_writer_t *writers[3] = { s->flow.w4, s->press.w4, s->w_overview };
    for (int i = 0; i < 3; i++) {
        if (!writers[i]) continue;
        int64_t t0 = lat_begin();
        if (snt4_writer_flush(writers[i], true) != 0)
            io_fail(s, "snt4 flush");
        lat_end(SW_OP_FSYNC, t0);
    }

    /* Only now may the checkpoint claim these counts are durable. */
    ckpt_write(s);
    s->have_uncommitted = false;

    ESP_LOGI(TAG, "commit: flow=%u press=%u sa2=%u pld=%u seq=%u",
             (unsigned)s->flow.sample_count, (unsigned)s->press.sample_count,
             (unsigned)s->sa2.sample_count, (unsigned)s->pld_f.sample_count,
             (unsigned)s->ckpt_seq);

    if ((s->ckpt_seq % 10) == 0) lat_report();
}

/* ── Manifest ─────────────────────────────────────────────────────── */

static void write_manifest(session_writer_t *s, const char *state)
{
    char path[MAX_SESSION_DIR_LEN + 64];
    char tmp[MAX_SESSION_DIR_LEN + 72];
    snprintf(path, sizeof(path), "%s/%s_session.json", s->dir, s->session_id);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id", s->session_id);
    cJSON_AddStringToObject(root, "start_reason", s->event_start ? "event" : "heuristic");
    cJSON_AddStringToObject(root, "stop_reason", s->stop_reason ? s->stop_reason :
                            strcmp(state, "timed_out") == 0 ? "timeout" : "interrupted");
    cJSON_AddBoolToObject(root, "recovered", false);
    cJSON_AddNumberToObject(root, "start_epoch_ms", (double)s->start_epoch_ms);
    if (s->end_epoch_ms > 0)
        cJSON_AddNumberToObject(root, "end_epoch_ms", (double)s->end_epoch_ms);

    char iso[32];
    struct tm tm;
    time_t start = (time_t)(s->start_epoch_ms / 1000);
    localtime_r(&start, &tm);
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &tm);
    cJSON_AddStringToObject(root, "start_iso", iso);
    if (s->end_epoch_ms > 0) {
        time_t end = (time_t)(s->end_epoch_ms / 1000);
        localtime_r(&end, &tm);
        strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &tm);
        cJSON_AddStringToObject(root, "end_iso", iso);
    }

    cJSON_AddStringToObject(root, "state", state);
    cJSON_AddNumberToObject(root, "fmt", 4);

    cJSON_AddNumberToObject(root, "brp_samples", (double)s->flow.sample_count);
    cJSON_AddNumberToObject(root, "brp_mm_samples", (double)s->flow_mm_count);
    cJSON_AddNumberToObject(root, "press_samples", (double)s->press.sample_count);
    cJSON_AddNumberToObject(root, "sa2_samples", (double)s->sa2.sample_count);
    cJSON_AddNumberToObject(root, "pld_samples", (double)s->pld_f.sample_count);

    cJSON_AddNumberToObject(root, "stream_notifications", (double)s->stream_notifications);
    cJSON_AddNumberToObject(root, "gap_events", (double)s->gap_events);
    cJSON_AddNumberToObject(root, "gap_missing", (double)s->gap_missing_total);

    /* Uncompensated discontinuities: recorded honestly rather than padded. */
    if (s->gap_long_events) {
        cJSON_AddNumberToObject(root, "gap_long_events", (double)s->gap_long_events);
        cJSON_AddNumberToObject(root, "gap_long_ms", (double)s->gap_long_ms_total);
        cJSON_AddNumberToObject(root, "gap_long_first_offset_ms", (double)s->gap_long_first_ms);
        cJSON_AddNumberToObject(root, "gap_long_last_offset_ms", (double)s->gap_long_last_ms);
    }

    /* Silent loss becoming visible loss. */
    if (s->brp_dropped || s->sa2_dropped || s->pld_dropped ||
        s->batch_dropped || s->event_dropped) {
        cJSON_AddNumberToObject(root, "brp_dropped", (double)s->brp_dropped);
        cJSON_AddNumberToObject(root, "sa2_dropped", (double)s->sa2_dropped);
        cJSON_AddNumberToObject(root, "pld_dropped", (double)s->pld_dropped);
        cJSON_AddNumberToObject(root, "batch_dropped", (double)s->batch_dropped);
        cJSON_AddNumberToObject(root, "event_dropped", (double)s->event_dropped);
    }
    if (s->io_errors) {
        cJSON_AddNumberToObject(root, "io_errors", (double)s->io_errors);
        cJSON_AddStringToObject(root, "io_error_first", s->first_io_error);
    }

    cJSON_AddNumberToObject(root, "clock_drift_ms", (double)s->clock_drift_ms);
    cJSON_AddBoolToObject(root, "clock_drift_valid", s->clock_drift_valid);
    cJSON_AddStringToObject(root, "clock_drift_source",
                            s->clock_drift_source ? s->clock_drift_source : "none");
    if (s->clock_drift_measured_at_ms > 0)
        cJSON_AddNumberToObject(root, "clock_drift_measured_at_ms",
                                (double)s->clock_drift_measured_at_ms);
    /* A measured drift and an estimate must never look alike to a consumer. */
    cJSON_AddBoolToObject(root, "clock_drift_usable",
                          s->clock_drift_valid ||
                          (s->clock_drift_source &&
                           strcmp(s->clock_drift_source, "none") != 0));

    as11_offset_t as11_off = 0;
    int64_t tz_ref_ms = s->end_epoch_ms > 0 ? s->end_epoch_ms : s->start_epoch_ms;
    if (as11_time_get_offset(&as11_off) && tz_ref_ms >= 946684800000LL) {
        as11_offset_t esp_off = as11_time_esp_utc_offset(tz_ref_ms / 1000);
        cJSON_AddNumberToObject(root, "device_tz_offset_s", (double)as11_off);
        cJSON_AddNumberToObject(root, "esp_tz_offset_s", (double)esp_off);
    }

    cJSON_AddNumberToObject(root, "end_source_checkpoint_seq", (double)s->ckpt_seq);

    const char *src_str = "none";
    switch (time_source_get()) {
        case TIME_SRC_NTP:        src_str = "ntp"; break;
        case TIME_SRC_AS11_DRIFT: src_str = "as11_drift"; break;
        default:                  src_str = "none"; break;
    }
    cJSON_AddStringToObject(root, "time_source", src_str);

    if (s_device_addr[0]) cJSON_AddStringToObject(root, "as11_device", s_device_addr);
    if (s_client_id[0]) cJSON_AddStringToObject(root, "as11_client_id", s_client_id);

    char *json_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_str) return;

    /* temp → checked write → fflush → fsync → rename.  A crash must never
     * leave a half-written manifest that recovery would trust. */
    bool ok = false;
    int64_t t_man = lat_begin();
    size_t len = strlen(json_str);
    FILE *f = fopen(tmp, "w");
    if (f) {
        ok = (fwrite(json_str, 1, len, f) == len);
        if (ok && fflush(f) != 0) ok = false;
        if (ok && fsync(fileno(f)) != 0) ok = false;
        if (fclose(f) != 0) ok = false;
    }
    if (ok) {
        unlink(path);                       /* FATFS cannot rename-over */
        if (rename(tmp, path) != 0) ok = false;
    }
    lat_end(SW_OP_MANIFEST, t_man);
    if (!ok) {
        unlink(tmp);
        io_fail(s, "manifest write");
        ESP_LOGE(TAG, "failed to write %s", path);
    } else {
        const char *slash = strrchr(s->dir, '/');
        if (slash && strlen(slash + 1) == 8) {
            session_graph_invalidate_day(slash + 1);
        } else {
            session_graph_invalidate_days_cache();
        }
        ESP_LOGI(TAG, "wrote %s (state=%s)", path, state);
    }
    free(json_str);
}

static int64_t parse_iso8601_utc_ms(const char *iso_str);

/* One cpap.events line; integer t_us/dur_us (see event_json.h). Owns `data`. */
static void write_event_line(session_writer_t *s, int64_t t_us, int64_t dur_us,
                             const char *type, cJSON *data)
{
    size_t len = 0;
    char *buf = event_json_line(t_us, dur_us, type, "resmed_as11", data, &len);
    if (buf) {
        if (snt4_writer_write_events(s->w_overview, 4u, buf, len) != 0)
            io_fail(s, "event write");
        free(buf);
    }
}

static void storage_write_event(session_writer_t *s, const char *raw_json)
{
    if (!s || !s->w_overview || !raw_json) return;

    cJSON *msg = cJSON_Parse(raw_json);
    if (!msg) return;

    cJSON *params = cJSON_GetObjectItem(msg, "params");
    cJSON *did = params ? cJSON_GetObjectItem(params, "dataId") : NULL;
    const char *data_id = cJSON_IsString(did) ? did->valuestring : "Event";
    cJSON *events = params ? cJSON_GetObjectItem(params, "events") : NULL;

    if (events && cJSON_IsArray(events)) {
        cJSON *ev = NULL;
        cJSON_ArrayForEach(ev, events) {
            cJSON *evt = cJSON_GetObjectItem(ev, "event");
            cJSON *rt = cJSON_GetObjectItem(ev, "reportTime");
            cJSON *ntp = cJSON_GetObjectItem(ev, "ntpTimeMs");
            cJSON *dur_s = cJSON_GetObjectItem(ev, "durationSeconds");
            const char *ev_name = cJSON_IsString(evt) ? evt->valuestring : data_id;

            double d_sec = cJSON_IsNumber(dur_s) ? dur_s->valuedouble : 0.0;
            int64_t dur_us = (d_sec > 0.0) ? (int64_t)(d_sec * 1000000.0 + 0.5) : 0;
            int64_t t_ms = -1;
            if (cJSON_IsNumber(ntp) && ntp->valuedouble > 0) {
                t_ms = (int64_t)ntp->valuedouble;
            } else if (cJSON_IsString(rt)) {
                int64_t raw_ms = parse_iso8601_utc_ms(rt->valuestring);
                if (raw_ms > 0) {
                    time_drift_snapshot_t snap;
                    int64_t est_drift = 0;
                    if (time_sync_get_drift_snapshot(&snap) && snap.available)
                        est_drift = snap.drift_ms;
                    t_ms = raw_ms + est_drift;
                }
            }
            if (t_ms < 0) t_ms = s->start_epoch_ms;
            int64_t t_us = t_ms * 1000LL;
            if (dur_us > 0 && strstr(ev_name, "End")) t_us -= dur_us;

            cJSON *data = cJSON_Duplicate(ev, true);
            if (data) {
                if (data_id[0]) cJSON_AddStringToObject(data, "dataId", data_id);
                write_event_line(s, t_us, dur_us, ev_name, data);
            }
        }
    } else {
        cJSON *data = cJSON_Duplicate(msg, true);
        if (data) write_event_line(s, s->start_epoch_ms * 1000LL, 0, data_id, data);
    }
    cJSON_Delete(msg);
}

static void storage_finalize(session_writer_t *s, const sw_cmd_t *cmd)
{
    s->end_epoch_ms = cmd->end_epoch_ms;
    s->end_time_us = esp_timer_get_time();
    s->clock_drift_ms = cmd->clock_drift_ms;
    s->clock_drift_valid = cmd->drift_valid;
    s->clock_drift_source = cmd->drift_source;
    s->clock_drift_measured_at_ms = cmd->drift_measured_at_ms;

    if (s->w_overview && s->files_open) {
        cJSON *meta = cJSON_CreateObject();
        if (meta) {
            cJSON_AddNumberToObject(meta, "clock_drift_ms", (double)s->clock_drift_ms);
            cJSON_AddBoolToObject(meta, "clock_drift_valid", s->clock_drift_valid);
            if (s->end_epoch_ms > 0)
                cJSON_AddNumberToObject(meta, "end_epoch_ms", (double)s->end_epoch_ms);
            if (s_device_addr[0]) cJSON_AddStringToObject(meta, "as11_device", s_device_addr);
            if (s_client_id[0]) cJSON_AddStringToObject(meta, "as11_client_id", s_client_id);
            cJSON_AddBoolToObject(meta, "clean_close", !s->storage_failed);
            char *mstr = cJSON_PrintUnformatted(meta);
            if (mstr) {
                if (snt4_writer_write_meta(s->w_overview, mstr) != 0)
                    io_fail(s, "final meta write");
                cJSON_free(mstr);
            }
            cJSON_Delete(meta);
        }
        s->have_uncommitted = true;
    }

    storage_commit(s);

    if (s->flow.w4)    { snt4_writer_close(s->flow.w4);    s->flow.w4 = NULL; }
    if (s->press.w4)   { snt4_writer_close(s->press.w4);   s->press.w4 = NULL; }
    if (s->w_overview) { snt4_writer_close(s->w_overview); s->w_overview = NULL; }
    if (s->f_ckpt)     { fclose(s->f_ckpt);                s->f_ckpt = NULL; }
    free(s->scratch);
    s->scratch = NULL;
    s->files_open = false;

    /* Never claim "completed" when storage failed — that is the difference
     * between a trustworthy manifest and a plausible-looking lie.  Also
     * never emit an empty EDF/uploadable session if 0 samples arrived. */
    const char *state = cmd->state;
    if (s->storage_failed) {
        state = "storage_failed";
    } else if ((!state || strncmp(state, "aborted_", 8) != 0) &&
               s->flow.sample_count == 0 && s->press.sample_count == 0 &&
               s->sa2.sample_count == 0 && s->pld_f.sample_count == 0) {
        ESP_LOGW(TAG, "session %s captured 0 waveform samples — marking aborted_no_stream",
                 s->session_id);
        state = "aborted_no_stream";
        s->aborted_empty = true;
    }
    write_manifest(s, state);
    somno_ml_set_as11_active(s->dir, s->session_id, false);

    ESP_LOGI(TAG, "=== SESSION STOPPED: %s (%s) ===", s->session_id, state);
    ESP_LOGI(TAG, "flow=%u press=%u sa2=%u pld=%u total samples",
             (unsigned)s->flow.sample_count, (unsigned)s->press.sample_count,
             (unsigned)s->sa2.sample_count, (unsigned)s->pld_f.sample_count);

    if (s->stream_notifications > 0) {
        uint32_t expected = s->stream_notifications + s->gap_missing_total;
        uint32_t loss_bps = expected ? (s->gap_missing_total * 10000) / expected : 0;
        ESP_LOGI(TAG, "stream quality: %u notifications received, "
                 "%u gap events, %u missing compensated, loss rate %u.%02u%%",
                 (unsigned)s->stream_notifications, (unsigned)s->gap_events,
                 (unsigned)s->gap_missing_total, loss_bps / 100, loss_bps % 100);
    }
    if (s->gap_long_events) {
        ESP_LOGW(TAG, "uncompensated discontinuities: %u events, %llu ms total",
                 (unsigned)s->gap_long_events,
                 (unsigned long long)s->gap_long_ms_total);
    }
    if (s->brp_dropped || s->sa2_dropped || s->pld_dropped ||
        s->batch_dropped || s->event_dropped) {
        ESP_LOGW(TAG, "dropped: brp=%u sa2=%u pld=%u batches=%u events=%u",
                 (unsigned)s->brp_dropped, (unsigned)s->sa2_dropped,
                 (unsigned)s->pld_dropped, (unsigned)s->batch_dropped,
                 (unsigned)s->event_dropped);
    }

    lat_report();

    batch_pool_destroy(s);
    if (s->fill_mutex) { vSemaphoreDelete(s->fill_mutex); s->fill_mutex = NULL; }
}

/* ── Storage worker task ──────────────────────────────────────────── */

static void sw_storage_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "storage worker started on core %d", xPortGetCoreID());

    int64_t last_commit_us = esp_timer_get_time();

    while (1) {
        sw_cmd_t cmd;
        if (xQueueReceive(s_storage_q, &cmd, pdMS_TO_TICKS(500)) == pdTRUE) {
            switch (cmd.type) {
            case SW_CMD_OPEN:
                storage_open(cmd.s);
                last_commit_us = esp_timer_get_time();
                break;

            case SW_CMD_BATCH:
                storage_write_batch(cmd.s, cmd.batch);
                /* Return the buffer to the producer pool immediately. */
                if (cmd.s->batch_pool)
                    xQueueSend(cmd.s->batch_pool, &cmd.batch, 0);
                break;

            case SW_CMD_EVENT:
                if (cmd.s && cmd.event_json) {
                    storage_write_event(cmd.s, cmd.event_json);
                }
                free(cmd.event_json);
                break;

            case SW_CMD_FINALIZE: {
                session_writer_t *fs = cmd.s;
                bool own = cmd.free_session;
                storage_finalize(fs, &cmd);
                if (cmd.done) xSemaphoreGive(cmd.done);
                /* Normally sw_post owns the struct and frees it after the
                 * export pipeline; only the fallback path hands it to us. */
                if (own) free(fs);
                break;
            }
            }
            /* Fall through to the periodic check rather than `continue`, so a
             * continuously busy queue cannot starve the commit interval or the
             * stale-session watchdog. */
        }

        /* Periodic: bound uncommitted time, and close orphaned sessions. */
        session_writer_t *s = s_active;
        int64_t now = esp_timer_get_time();

        if (s && s->active) {
            if ((now - last_commit_us) / 1000 >= SW_COMMIT_INTERVAL_MS) {
                producer_commit(s);          /* swap producer buffer  */
                last_commit_us = now;
                /* The batch lands on the queue; drain it before committing so
                 * the checkpoint covers it. */
                sw_cmd_t pending;
                while (xQueuePeek(s_storage_q, &pending, 0) == pdTRUE &&
                       pending.type == SW_CMD_BATCH) {
                    if (xQueueReceive(s_storage_q, &pending, 0) != pdTRUE) break;
                    storage_write_batch(pending.s, pending.batch);
                    if (pending.s->batch_pool)
                        xQueueSend(pending.s->batch_pool, &pending.batch, 0);
                }
                storage_commit(s);
            }

            /* Stale-session watchdog: monotonic, so a wall-clock step or an
             * AS11 time-of-day jump cannot defeat it. */
            int64_t idle_ms = (now - s->last_stream_us) / 1000;
            if (s->last_stream_us > 0 && idle_ms >= SW_STALE_TIMEOUT_MS) {
                bool ble_conn = as11_ble_is_connected();
                if (s->stream_notifications == 0) {
                    ESP_LOGW(TAG, "no StreamData for %lld ms (0 samples) — aborting empty session",
                             (long long)idle_ms);
                    sw_request_finalize(s, "aborted_no_stream",
                                        sw_now_epoch_ms(), false);
                } else {
                    ESP_LOGW(TAG, "no StreamData for %lld ms — closing orphaned session",
                             (long long)idle_ms);
                    sw_request_finalize(s, "timed_out",
                                        sw_now_epoch_ms(), ble_conn);
                }
                /* sw_request_finalize may have freed s via the queue-full
                 * fallback on this task; never dereference s afterwards. */
                s = NULL;
            }
        } else if (s == NULL) {
            last_commit_us = now;
        }

        /* Live-stream liveness check: catch silent AS11 stream stops early
         * (re-arm StartStream, then escalate to clean BLE reconnect if still silent).
         * Defer while s_post_active is true so an in-flight post-therapy spool
         * pull is never interrupted by a forced BLE reconnect. */
        if (!s_post_active) {
            bool ble_conn = as11_ble_is_connected();
            bool sess_act = (s && s->active);
            int64_t sess_idle_ms = (sess_act && s->last_stream_us > 0)
                ? (now - s->last_stream_us) / 1000 : 0;
            int64_t silent_ms = 0;

            portENTER_CRITICAL(&s_stream_guard_mux);
            sw_stream_action_t act = sw_stream_guard_tick(
                &s_stream_guard, now / 1000, ble_conn,
                sess_act, sess_idle_ms, &silent_ms);
            portEXIT_CRITICAL(&s_stream_guard_mux);

            if (act == SW_STREAM_ACT_LOG_STANDBY_SILENT) {
                ESP_LOGW(TAG, "StreamData silent in standby for %lld s while BLE connected (will re-arm on therapy)",
                         (long long)(silent_ms / 1000));
            } else if (act == SW_STREAM_ACT_REARM) {
                ESP_LOGW(TAG, "no StreamData for %lld ms during active session — requesting StartStream re-arm",
                         (long long)sess_idle_ms);
                as11_ble_request_stream_rearm("active_stall");
            } else if (act == SW_STREAM_ACT_RECONNECT) {
                if (s && s->active && s->stream_notifications == 0) {
                    ESP_LOGW(TAG, "aborting 0-sample session %s before BLE reconnect",
                             s->session_id);
                    sw_request_finalize(s, "aborted_no_stream",
                                        sw_now_epoch_ms(), false);
                    s = NULL;
                }
                ESP_LOGW(TAG, "StreamData still silent after StartStream re-arm — forcing clean BLE reconnect");
                as11_ble_request_reconnect("stream_stall");
            }
        }
    }
}

/* ── Deferred export of recovered days ─────────────────────────────────
 *
 * Boot recovery repairs the raw files of an interrupted session and writes a
 * final manifest, but the derived output (per-session EDFs, the day's shared
 * artifacts, the upload) is a separate concern with a separate lifetime.
 * Before this existed, recovery printed advice to run a rebuild by hand, so a
 * crashed night stayed on the card and never reached SDCARD/, SMB or SleepHQ.
 *
 * The publication state is therefore durable and independent of the manifest
 * state: one marker file per noon-day under SD_PENDING_EXPORT_DIR.  Design
 * points that matter:
 *
 *  - Marker first.  The marker is created before the recovered manifest is
 *    renamed into place.  Writing the manifest first would leave a window
 *    where a reset makes recovery skip the session (its manifest is final)
 *    while no marker exists to schedule the export — exactly the silent loss
 *    being fixed.  A marker without a repaired manifest is harmless.
 *  - Per day, not per session.  A day rebuild enumerates every manifest in
 *    the folder, so several interruptions in one night collapse to one
 *    rebuild.
 *  - Drained by the existing post worker when it is otherwise idle, never
 *    inline during boot recovery: recovery runs before BLE starts, and a
 *    multi-minute rebuild there would delay reconnect and risk losing live
 *    therapy data.
 *  - Cleared only after the rebuild succeeds and the uploader has been told
 *    the day changed.  Any failure, or a reset mid-rebuild, leaves the marker
 *    for the next attempt.
 *
 * Sessions are never stitched or resumed: each uninterrupted span keeps its
 * own manifest and its own per-session EDFs, and the gap between them stays
 * visible. */

#define SD_PENDING_EXPORT_DIR  SD_APP_DIR "/pending_export"

/* Retry budget for transient failures (storage busy, out of memory, I/O).
 * Permanent failures are not retried at all — see pending_error_is_permanent. */
#define PENDING_MAX_ATTEMPTS   12

/* How long the post worker waits for real work before servicing the queue of
 * recovered days. */
#define SW_POST_IDLE_MS        30000

/* Internal heap floor.  A rebuild allocates EDF buffers and can run while
 * BLE, Wi-Fi and TLS are all up; better to wait than to fail and burn an
 * attempt. */
#define PENDING_MIN_FREE_HEAP  (48 * 1024)

static volatile bool s_deferred_export_enabled = false;

static void pending_path(const char *day, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s.json", SD_PENDING_EXPORT_DIR, day);
}

/* Record that `day` needs its export rebuilt.  Idempotent: an existing
 * marker (possibly carrying an attempt count) is left alone. */
static void pending_export_mark(const char *day)
{
    if (!day || strlen(day) != 8) return;

    mkdir(SD_APP_DIR, 0775);
    mkdir(SD_PENDING_EXPORT_DIR, 0775);

    char path[128];
    pending_path(day, path, sizeof(path));

    struct stat st;
    if (stat(path, &st) == 0) {
        ESP_LOGI(TAG, "export already pending for day %s", day);
        return;
    }

    char tmp[140];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        ESP_LOGE(TAG, "cannot create pending-export marker for %s", day);
        return;
    }
    fprintf(f, "{\"day\":\"%s\",\"attempts\":0,\"reason\":\"recovered\","
               "\"first_seen_epoch_ms\":%lld}\n",
            day, (long long)sw_now_epoch_ms());
    bool ok = (fflush(f) == 0) && (fsync(fileno(f)) == 0);
    if (fclose(f) != 0) ok = false;
    if (ok) ok = (rename(tmp, path) == 0);
    if (!ok) {
        unlink(tmp);
        ESP_LOGE(TAG, "failed to persist pending-export marker for %s", day);
        return;
    }
    ESP_LOGW(TAG, "day %s queued for automatic export rebuild", day);
}

/* Read the attempt count and whether the day was already given up on. */
static void pending_read(const char *path, int *out_attempts, bool *out_stalled)
{
    if (out_attempts) *out_attempts = 0;
    if (out_stalled) *out_stalled = false;

    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[512];
    size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[rd] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) return;
    cJSON *a = cJSON_GetObjectItem(root, "attempts");
    if (a && cJSON_IsNumber(a) && out_attempts) *out_attempts = (int)a->valuedouble;
    cJSON *s = cJSON_GetObjectItem(root, "stalled");
    if (s && cJSON_IsTrue(s) && out_stalled) *out_stalled = true;
    cJSON_Delete(root);
}

/* Update a marker after a failed attempt.  `stalled` means "do not retry
 * automatically" — the day stays visible in the status API so a persistent
 * problem is actionable instead of looping for ever. */
static void pending_update(const char *day, int attempts, bool stalled,
                           esp_err_t err)
{
    char path[300], tmp[320];
    pending_path(day, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"day\":\"%s\",\"attempts\":%d,\"stalled\":%s,"
               "\"last_error\":\"%s\",\"last_try_epoch_ms\":%lld}\n",
            day, attempts, stalled ? "true" : "false", esp_err_to_name(err),
            (long long)sw_now_epoch_ms());
    bool ok = (fflush(f) == 0) && (fsync(fileno(f)) == 0);
    if (fclose(f) != 0) ok = false;
    if (ok) {
        unlink(path);
        ok = (rename(tmp, path) == 0);
    }
    if (!ok) unlink(tmp);
}

/* Failures a retry cannot fix.  Retrying these would spin for ever and hide
 * the real problem behind an ever-growing attempt count. */
static bool pending_error_is_permanent(esp_err_t err)
{
    return err == ESP_ERR_INVALID_ARG ||    /* malformed day */
           err == ESP_ERR_INVALID_SIZE ||   /* > REBUILD_MAX_SESSIONS */
           err == ESP_ERR_NOT_FOUND;        /* no usable manifest in the day */
}

/* Service at most one pending day, then return so the worker stays responsive
 * to real post-stop jobs. */
static void pending_export_service(void)
{
    if (!s_deferred_export_enabled) return;
    if (!sd_storage_is_ready()) return;

    /* Raw capture always outranks derived output. */
    if (sd_storage_recording_active() || s_active) return;

    /* The shared STR/Identification pass is written in the current clock
     * domain, so an unset clock would bake epoch-era values into the day. */
    if ((int64_t)time(NULL) < 1700000000LL) return;

    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < PENDING_MIN_FREE_HEAP) return;

    DIR *dir = opendir(SD_PENDING_EXPORT_DIR);
    if (!dir) return;

    char day[16] = {0};
    char path[300] = {0};
    int attempts = 0;
    bool stalled = false;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        size_t len = strlen(ent->d_name);
        if (len != 13 || strcmp(ent->d_name + 8, ".json") != 0) continue;

        char cand[16];
        memcpy(cand, ent->d_name, 8);
        cand[8] = '\0';

        char cand_path[300];
        snprintf(cand_path, sizeof(cand_path), "%s/%s",
                 SD_PENDING_EXPORT_DIR, ent->d_name);

        int cand_attempts = 0;
        bool cand_stalled = false;
        pending_read(cand_path, &cand_attempts, &cand_stalled);
        if (cand_stalled || cand_attempts >= PENDING_MAX_ATTEMPTS) continue;

        strlcpy(day, cand, sizeof(day));
        strlcpy(path, cand_path, sizeof(path));
        attempts = cand_attempts;
        stalled = cand_stalled;
        break;
    }
    closedir(dir);
    (void)stalled;

    if (!day[0]) return;

    /* Reconcile: the raw day may have been deleted or the card swapped since
     * the marker was written. */
    char day_streams[300];
    snprintf(day_streams, sizeof(day_streams), "%s/%s", SD_STREAMS_DIR, day);
    struct stat st;
    if (stat(day_streams, &st) != 0) {
        ESP_LOGW(TAG, "pending export: day %s no longer on the card — "
                 "dropping marker", day);
        unlink(path);
        /* A publish sentinel naming this day can never be serviced — nothing
         * remains to rebuild it from — and would block every other day's
         * publish forever. */
        edf_gen_release_interrupted_rebuild(day);
        return;
    }

    /* Probe the export lease without waiting.  This runs on the post-therapy
     * worker, which also services therapy-stop jobs; blocking here for the
     * rebuild's own 120 s lease timeout would stall those behind it.  If the
     * uploader still holds the lease, leave the marker and try again on the
     * next idle pass — the marker is durable, and this path deliberately does
     * not count as an attempt, since nothing was attempted.
     *
     * The lease is released again immediately: this is a "busy right now?"
     * question, not a hand-off.  edf_gen_rebuild_day() acquires it properly.
     * If another task takes it in between, the rebuild falls back to its own
     * timeout, which is exactly today's behaviour. */
    if (!sd_storage_lease_acquire(SD_LEASE_EXPORT, 0)) {
        ESP_LOGI(TAG, "pending export: day %s left pending — export lease busy",
                 day);
        return;
    }
    sd_storage_lease_release(SD_LEASE_EXPORT);

    ESP_LOGW(TAG, "pending export: rebuilding day %s (attempt %d)",
             day, attempts + 1);
    crash_diag_note_activity("rebuild_day");

    psram_work_begin("pending-rebuild", 24 * 1024);
    esp_err_t ret = edf_gen_rebuild_day(day);
    psram_work_end("pending-rebuild-done", 24 * 1024);
    if (ret == ESP_OK) {
        /* Re-offer the day, then retire the marker.
         *
         * Deliberately NOT uploader_on_day_invalidated(): that forgets the
         * whole day's upload index, so every session group from the night is
         * re-offered as new.  A backend that opens an import batch per offer
         * (SleepHQ) would then import a second time any earlier session from
         * that night which had already uploaded cleanly.
         * uploader_on_export_complete() reconciles instead — it marks only new
         * or changed groups pending and leaves finished ones alone. */
        uploader_on_export_complete(day);
        unlink(path);
        ESP_LOGW(TAG, "pending export: day %s rebuilt and queued for upload",
                 day);
    } else if (pending_error_is_permanent(ret)) {
        ESP_LOGE(TAG, "pending export: day %s failed permanently (%s) — "
                 "needs attention, not retrying", day, esp_err_to_name(ret));
        pending_update(day, attempts + 1, true, ret);
        edf_gen_release_interrupted_rebuild(day);
    } else {
        int next = attempts + 1;
        bool give_up = (next >= PENDING_MAX_ATTEMPTS);
        ESP_LOGE(TAG, "pending export: day %s failed (%s), attempt %d/%d%s",
                 day, esp_err_to_name(ret), next, PENDING_MAX_ATTEMPTS,
                 give_up ? " — giving up, needs attention" : "");
        pending_update(day, next, give_up, ret);
        if (give_up) edf_gen_release_interrupted_rebuild(day);
    }
    crash_diag_note_activity("idle");
}

void session_writer_enable_deferred_export(void)
{
    if (s_deferred_export_enabled) return;
    s_deferred_export_enabled = true;
    ESP_LOGI(TAG, "deferred export of recovered days enabled");
}

esp_err_t session_writer_pending_export_json(char **out_json)
{
    if (!out_json) return ESP_ERR_INVALID_ARG;

    cJSON *arr = cJSON_CreateArray();
    if (!arr) return ESP_ERR_NO_MEM;

    DIR *dir = opendir(SD_PENDING_EXPORT_DIR);
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            size_t len = strlen(ent->d_name);
            if (len != 13 || strcmp(ent->d_name + 8, ".json") != 0) continue;

            char cand_path[300];
            snprintf(cand_path, sizeof(cand_path), "%s/%s",
                     SD_PENDING_EXPORT_DIR, ent->d_name);
            int attempts = 0;
            bool stalled = false;
            pending_read(cand_path, &attempts, &stalled);

            cJSON *o = cJSON_CreateObject();
            char day[16];
            memcpy(day, ent->d_name, 8);
            day[8] = '\0';
            cJSON_AddStringToObject(o, "day", day);
            cJSON_AddNumberToObject(o, "attempts", attempts);
            cJSON_AddBoolToObject(o, "needs_attention",
                                  stalled || attempts >= PENDING_MAX_ATTEMPTS);
            cJSON_AddItemToArray(arr, o);
        }
        closedir(dir);
    }

    *out_json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return *out_json ? ESP_OK : ESP_ERR_NO_MEM;
}

/* ── Post-stop pipeline task ──────────────────────────────────────── */

static void sw_post_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "post worker started on core %d (idle; waiting for jobs)",
             xPortGetCoreID());

    while (1) {
        sw_post_job_t job;
        /* A timed wait rather than portMAX_DELAY: when there is no session to
         * finalise, the idle worker is where recovered days get exported.
         * Real post-stop jobs always take priority — they arrive on the
         * queue and are handled before the next idle pass. */
        if (xQueueReceive(s_post_q, &job, pdMS_TO_TICKS(SW_POST_IDLE_MS)) != pdTRUE) {
            pending_export_service();
            continue;
        }
        session_writer_t *s = job.s;
        if (!s) {
            __atomic_sub_fetch(&s_post_in_flight, 1, __ATOMIC_SEQ_CST);
            continue;
        }
        psram_work_begin("post-start", 24 * 1024);

        /* 1. Establish drift with honest provenance.
         *
         * The stop-time GetDateTime RPC is the authoritative source, but it
         * is unavailable exactly when the link dropped — which is the common
         * case for a timed-out session.  Never block on it there.
         *
         * Drift provenance (Phase B.1 in .ai/RECONNECT/PLAN.md): drift is
         * "AS11 clock vs NTP clock at the same instant", so it must be
         * computed from the wall-clock time at which the AS11 reading was
         * taken — NOT from job.end_epoch_ms.  On the split path end_epoch_ms
         * is deliberately back-dated to the start of the data gap (the
         * correct session boundary), which on a 520 incident is ~14 s before
         * the clock read; pairing the two would fold the whole gap into the
         * stored drift (ronmis: -201637 saved vs -187863 true). */
        int64_t drift_ms = 0;
        bool drift_valid = false;
        const char *drift_source = "none";
        int64_t drift_at = job.end_epoch_ms;

        if (job.allow_ble) {
            int64_t as11_ms = 0;
            int64_t meas_ms = 0;
            if (as11_ble_get_datetime_ex(&as11_ms, &meas_ms) == ESP_OK) {
                drift_ms = meas_ms - as11_ms;
                drift_at = meas_ms;
                drift_valid = true;
                drift_source = "measured_stop";
                ESP_LOGI(TAG, "clock_drift_ms = %lld (measured at %lld, "
                         "session end %lld)",
                         (long long)drift_ms, (long long)meas_ms,
                         (long long)job.end_epoch_ms);
            } else if (as11_ble_get_clock_drift(&drift_ms) == ESP_OK) {
                drift_valid = true;
                drift_source = "measured_prestream";
                ESP_LOGI(TAG, "clock_drift_ms = %lld (pre-stream)", (long long)drift_ms);
            }
        }
        if (!drift_valid) {
            time_drift_snapshot_t snap;
            if (time_sync_get_drift_snapshot(&snap) && snap.available) {
                drift_ms = snap.drift_ms;
                drift_at = snap.measured_at_ms;
                drift_source = snap.source;   /* "nvs" | "sd" */
                ESP_LOGW(TAG, "clock_drift_ms = %lld (estimate from %s)",
                         (long long)drift_ms, drift_source);
            } else {
                ESP_LOGW(TAG, "clock_drift_ms unavailable");
            }
        }

        /* 2. Hand the drift to the storage worker and wait for the files to
         * be finalised, so the manifest is complete before anything reads it. */
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        sw_cmd_t fin = {
            .type = SW_CMD_FINALIZE,
            .s = s,
            .end_epoch_ms = job.end_epoch_ms,
            .clock_drift_ms = drift_ms,
            .drift_valid = drift_valid,
            .drift_source = drift_source,
            .drift_measured_at_ms = drift_at,
            .state = job.state,
            .done = done,
        };
        xQueueSend(s_storage_q, &fin, portMAX_DELAY);
        if (done) {
            xSemaphoreTake(done, pdMS_TO_TICKS(60000));
            vSemaphoreDelete(done);
        }

        /* 3. Persist drift only when the clock was NTP-authoritative, else a
         * degraded-mode session would feed its own estimate back in.
         * Persisted with drift_at (the measurement instant), not the
         * back-dated session end — same provenance rule as above. */
        if (drift_valid && time_source_get() == TIME_SRC_NTP) {
            time_sync_save_drift(drift_ms, drift_at);
        }

        char session_dir[MAX_SESSION_DIR_LEN];
        char session_id[40];
        strlcpy(session_dir, s->dir, sizeof(session_dir));
        strlcpy(session_id, s->session_id, sizeof(session_id));
        int64_t start_epoch_ms = s->start_epoch_ms;
        int64_t end_epoch_ms = s->end_epoch_ms;
        int64_t stop_boot_us = s->end_time_us;
        bool storage_failed = s->storage_failed;
        bool aborted_empty = s->aborted_empty;

        free(s);
        s = NULL;

        bool aborted = (job.state && strncmp(job.state, "aborted_", 8) == 0) ||
                       aborted_empty;
        if (storage_failed || aborted) {
            __atomic_sub_fetch(&s_post_in_flight, 1, __ATOMIC_SEQ_CST);
            psram_work_end(storage_failed ? "post-storage-failed" : "post-aborted",
                           24 * 1024);
            if (storage_failed) {
                ESP_LOGE(TAG, "post: storage failed for %s — skipping export",
                         session_id);
            } else {
                ESP_LOGI(TAG, "post: %s (%s) — skipping export/upload",
                         session_id,
                         aborted_empty ? "aborted_no_stream" : job.state);
            }
            if (!bsp_display_is_therapy_active()) uploader_request_scan();
            continue;
        }

        /* 4. Post-therapy collection (BLE spool pulls + Get RPC).
         * s_post_active brackets the BLE work so the disconnect-context
         * telemetry and the deferred incident diagnostics can see when
         * this flow is in flight. */
        bool spool_current = false;
        psram_work_phase("post-collection", 24 * 1024);
        if (job.allow_ble) {
            s_post_active = true;
            ESP_LOGI(TAG, "post: starting post-therapy collection");
            post_therapy_collect(session_dir, session_id, start_epoch_ms,
                                 drift_ms, end_epoch_ms, &spool_current);
            if (!spool_current) {
                ESP_LOGI(TAG, "post: waiting for Summary spool to become current");
                bool fresh = post_therapy_wait_spool_current(end_epoch_ms, drift_ms);
                int64_t elapsed_ms = (esp_timer_get_time() - stop_boot_us) / 1000;
                ESP_LOGI(TAG, "post: spool %s after %lld ms from stop",
                         fresh ? "CURRENT" : "STALE (timeout)",
                         (long long)elapsed_ms);
            }
            s_post_active = false;
        } else {
            ESP_LOGW(TAG, "post: BLE unavailable, skipping spool collection for %s",
                     session_id);
        }

        /* 5. EDF generation + upload trigger.  Runs here rather than in a
         * per-stop task: one persistent worker means no allocation can fail
         * at the exact moment a session needs exporting.  Release the
         * post-stop hold just before notifying the uploader so EV_EXPORT sees
         * the hold cleared and the complete day's EDFs already on disk. */
        psram_work_phase("post-export", 24 * 1024);
        esp_err_t ret = edf_gen_generate(session_dir, session_id,
                                        start_epoch_ms, end_epoch_ms, drift_ms);
        __atomic_sub_fetch(&s_post_in_flight, 1, __ATOMIC_SEQ_CST);
        char day_folder[32];
        as11_time_noon_day(start_epoch_ms - drift_ms, day_folder, sizeof(day_folder));
        if (ret == ESP_OK) {
            uploader_on_export_complete(day_folder);
        } else if (ret == ESP_ERR_TIMEOUT || ret == ESP_ERR_NO_MEM) {
            /* The export lease was held by a long upload run (edf_gen_generate
             * gives up after 120 s).  Nothing is wrong with the session itself,
             * so leave a pending-export marker and let the idle worker rebuild
             * the day rather than losing the night.
             *
             * PSRAM exhaustion is also transient. Malformed sessions and
             * invalid timestamps still fail rather than burning retries. */
            ESP_LOGW(TAG, "post: export unavailable (%s), marking day %s "
                     "for deferred export", esp_err_to_name(ret), day_folder);
            pending_export_mark(day_folder);
        } else {
            ESP_LOGW(TAG, "post: EDF generation failed (%s), not triggering upload",
                     esp_err_to_name(ret));
        }

        /* 5b. Queue post-session sleep staging for the finalized sa2 stream
         * after EDF export completes so the two passes do not contend for the
         * card or fire a stage-only upload scan ahead of the session's EDFs. */
        somno_ml_enqueue_as11(session_dir, session_id);

        UBaseType_t free_bytes = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
        if (free_bytes < 2048) {
            ESP_LOGW(TAG, "post worker: LOW STACK — %u bytes free at peak",
                     (unsigned)free_bytes);
        } else {
            ESP_LOGI(TAG, "post worker: peak stack headroom %u bytes",
                     (unsigned)free_bytes);
        }
        psram_work_end("post-done", 24 * 1024);
    }
}

/* ── Public API ───────────────────────────────────────────────────── */

esp_err_t session_writer_init(void)
{
    if (s_ready) return ESP_OK;

    sw_stream_guard_init(&s_stream_guard);

    s_active_mutex = xSemaphoreCreateMutex();
    if (!s_active_mutex) return ESP_ERR_NO_MEM;

    s_storage_q = xQueueCreate(SW_STORAGE_QUEUE_LEN, sizeof(sw_cmd_t));
    s_post_q = xQueueCreate(SW_POST_QUEUE_LEN, sizeof(sw_post_job_t));
    if (!s_storage_q || !s_post_q) {
        ESP_LOGE(TAG, "session writer queue alloc failed");
        return ESP_ERR_NO_MEM;
    }

    /* Persistent workers, created once.  If either cannot be created the
     * caller disables recording visibly, rather than discovering the
     * problem at TherapyStop when the night is already lost. */
    s_storage_task = psram_task_create(sw_storage_task, "sw_storage", 24 * 1024,
                                       NULL, 8, tskNO_AFFINITY, NULL, NULL);
    if (!s_storage_task) {
        ESP_LOGE(TAG, "storage worker creation failed");
        return ESP_ERR_NO_MEM;
    }
    s_post_task = psram_task_create(sw_post_task, "sw_post", 24 * 1024,
                                    NULL, 5, 1, NULL, NULL);
    if (!s_post_task) {
        ESP_LOGE(TAG, "post worker creation failed");
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    ESP_LOGI(TAG, "session writer initialised (commit interval %d ms, "
             "stale timeout %d ms)", SW_COMMIT_INTERVAL_MS, SW_STALE_TIMEOUT_MS);
    return ESP_OK;
}

static session_writer_t *start_recording(bool event_start)
{
    if (!s_ready) {
        ESP_LOGE(TAG, "cannot start session: writer not initialised");
        return NULL;
    }
    if (!sd_storage_is_ready()) {
        ESP_LOGE(TAG, "cannot start session: SD not ready");
        return NULL;
    }
    if (!sd_storage_reserve_for_recording()) {
        ESP_LOGE(TAG, "cannot start session: insufficient free space");
        return NULL;
    }

    /* Rotate any previous session through the normal stop pipeline. */
    xSemaphoreTake(s_active_mutex, portMAX_DELAY);
    session_writer_t *prev = s_active;
    s_active = NULL;
    xSemaphoreGive(s_active_mutex);
    if (prev) {
        ESP_LOGW(TAG, "session already active, rotating");
        prev->active = false;
        sw_request_finalize(prev, "rotated", sw_now_epoch_ms(), true);
    }

    session_writer_t *s = heap_caps_calloc(1, sizeof(session_writer_t), MALLOC_CAP_SPIRAM);
    if (!s) s = calloc(1, sizeof(session_writer_t));
    if (!s) return NULL;

    s->event_start = event_start;
    s->fill_mutex = xSemaphoreCreateMutex();
    if (!s->fill_mutex) { free(s); return NULL; }
    if (!batch_pool_create(s)) {
        batch_pool_destroy(s);
        vSemaphoreDelete(s->fill_mutex);
        free(s);
        return NULL;
    }

    s->pld_countdown = 1;
    s->sa2_countdown = 1;
    s->clock_drift_source = "none";
    s->start_time_us = esp_timer_get_time();
    s->start_epoch_ms = sw_now_epoch_ms();
    s->last_stream_us = s->start_time_us;

    make_session_id(s->session_id, sizeof(s->session_id));
    /* Leave a breadcrumb in RTC memory: if the firmware dies mid-session, the
     * next boot can name the session that was recording even when no core
     * dump could be written. */
    crash_diag_note_session(s->session_id);
    crash_diag_note_activity("session_open");

    int64_t drift_ms = 0;
    as11_ble_get_clock_drift(&drift_ms);

    char noon_day[16];
    as11_time_noon_day(s->start_epoch_ms - drift_ms, noon_day, sizeof(noon_day));
    snprintf(s->dir, sizeof(s->dir), "%s/%s", SD_STREAMS_DIR, noon_day);
    somno_ml_set_as11_active(s->dir, s->session_id, true);

    s->active = true;
    /* Declare the recording so destructive maintenance actions are refused
     * for its duration (raw capture outranks derived output). */
    sd_storage_recording_begin();

    /* Publish before the files exist on purpose.  The producer can start
     * filling immediately while the worker creates and syncs the headers,
     * so the notifications that arrive during file setup are buffered
     * rather than dropped — mid-therapy auto-start is detected from the
     * very first StreamData notification. */
    xSemaphoreTake(s_active_mutex, portMAX_DELAY);
    s_active = s;
    xSemaphoreGive(s_active_mutex);

    sw_cmd_t cmd = { .type = SW_CMD_OPEN, .s = s };
    if (xQueueSend(s_storage_q, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGE(TAG, "failed to enqueue session open");
        xSemaphoreTake(s_active_mutex, portMAX_DELAY);
        if (s_active == s) s_active = NULL;
        xSemaphoreGive(s_active_mutex);
        s->active = false;
        somno_ml_set_as11_active(s->dir, s->session_id, false);
        sd_storage_recording_end();
        batch_pool_destroy(s);
        vSemaphoreDelete(s->fill_mutex);
        free(s);
        return NULL;
    }

    return s;
}

session_writer_t *session_writer_start(void)
{
    return start_recording(false);
}

/* Request finalisation.  Never performs I/O or BLE work in the caller's
 * context: the storage worker closes the files and the post worker runs the
 * export pipeline. */
static void sw_request_finalize(session_writer_t *s, const char *state,
                                int64_t end_epoch_ms, bool allow_ble)
{
    if (!s) return;

    /* Clear s_active first so a TherapyStart arriving during the stop
     * pipeline creates a fresh session instead of writing into this one. */
    xSemaphoreTake(s_active_mutex, portMAX_DELAY);
    bool was_active = s->active;
    s->active = false;
    if (s_active == s) s_active = NULL;
    xSemaphoreGive(s_active_mutex);
    /* Claim the post-stop hold BEFORE releasing sd_storage_recording_active()
     * so upload_capture_hold() sees no gap between raw capture ending and the
     * post-therapy BLE collection / EDF export pipeline running. */
    __atomic_add_fetch(&s_post_in_flight, 1, __ATOMIC_SEQ_CST);
    if (was_active) sd_storage_recording_end();

    crash_diag_note_activity(state ? state : "finalize");
    crash_diag_note_session(NULL);

    /* Hand off whatever the producer still holds, before FINALIZE is queued;
     * the queue is FIFO, so the batch is written first. */
    producer_commit(s);

    sw_post_job_t job = {
        .s = s,
        .end_epoch_ms = end_epoch_ms,
        .state = state,
        .allow_ble = allow_ble,
    };
    if (xQueueSend(s_post_q, &job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        __atomic_sub_fetch(&s_post_in_flight, 1, __ATOMIC_SEQ_CST);
        /* Post queue full: finalise the files anyway so the raw data is never
         * left unfinished, and let the day rebuild handle the export. */
        ESP_LOGE(TAG, "post queue full — finalising files without export");
        sw_cmd_t fin = {
            .type = SW_CMD_FINALIZE, .s = s,
            .end_epoch_ms = end_epoch_ms,
            .drift_source = "none",
            .state = state,
            .free_session = true,   /* nobody downstream owns it now */
        };
        /* The stale-session watchdog runs ON the storage worker.  Queueing to
         * our own queue with portMAX_DELAY would self-deadlock if it were
         * full, so finalise inline when we are already that task. */
        if (xTaskGetCurrentTaskHandle() == s_storage_task) {
            storage_finalize(s, &fin);
            free(s);
        } else if (xQueueSend(s_storage_q, &fin, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ESP_LOGE(TAG, "storage queue full — session %s left unfinalised "
                     "(recovery will repair it on next boot)", s->session_id);
        }
    }
}

esp_err_t session_writer_stop(session_writer_t *s)
{
    if (!s) return ESP_OK;
    sw_request_finalize(s, "completed", sw_now_epoch_ms(), true);
    return ESP_OK;
}

bool session_writer_is_active(const session_writer_t *s)
{
    return s && s->active;
}

session_writer_t *session_writer_get_active(void)
{
    return s_active;
}

bool session_writer_post_active(void)
{
    return s_post_active ||
           __atomic_load_n(&s_post_in_flight, __ATOMIC_SEQ_CST) > 0;
}

bool session_writer_active_start_epoch_ms(int64_t *out)
{
    if (!out) return false;
    if (s_active_mutex &&
        xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        session_writer_t *s = s_active;
        if (s) {
            *out = s->start_epoch_ms;
            xSemaphoreGive(s_active_mutex);
            return true;
        }
        xSemaphoreGive(s_active_mutex);
    }
    return false;
}

uint32_t session_writer_get_duration_min(void)
{
    /* s_active is finalized and freed on other tasks — snapshot under
     * s_active_mutex so we never dereference a struct being released. */
    int64_t start_us = 0;
    if (s_active_mutex &&
        xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        session_writer_t *s = s_active;
        if (s && s->active) start_us = s->start_time_us;
        xSemaphoreGive(s_active_mutex);
    }
    if (!start_us) return 0;
    int64_t dur_us = esp_timer_get_time() - start_us;
    if (dur_us < 0) return 0;
    return (uint32_t)(dur_us / 60000000ULL);
}

void session_writer_set_device_info(const char *addr, const char *client_id)
{
    if (addr) strlcpy(s_device_addr, addr, sizeof(s_device_addr));
    if (client_id) strlcpy(s_client_id, client_id, sizeof(s_client_id));
}

bool session_writer_snc_changed(int64_t *out_value)
{
    if (!s_snc_changed) return false;
    s_snc_changed = false;
    if (out_value) *out_value = s_snc_value;
    return true;
}

/* ── Event queueing (no I/O on the notification path) ─────────────── */

static void queue_event_json(session_writer_t *s, char *json_str)
{
    if (!s || !json_str) { free(json_str); return; }
    sw_cmd_t cmd = { .type = SW_CMD_EVENT, .s = s, .event_json = json_str };
    if (xQueueSend(s_storage_q, &cmd, 0) != pdTRUE) {
        s->event_dropped++;
        free(json_str);
    }
}

static void write_event(session_writer_t *s, const cJSON *msg)
{
    if (!s || !s->active) return;
    queue_event_json(s, cJSON_PrintUnformatted(msg));
}

/* ── Notification parsing ─────────────────────────────────────────── */

/* ── Fast-path StreamData parser (bypasses cJSON) ─────────────────── */

enum {
    KEY_PATIENT_FLOW = 0,
    KEY_MASK_PRESSURE,
    KEY_MASK_PRESSURE_2S,
    KEY_INSP_PRESSURE_2S,
    KEY_EXPR_PRESSURE_2S,
    KEY_LEAK,
    KEY_RR2,
    KEY_TD2,
    KEY_MV2,
    KEY_TGT,
    KEY_IE2,
    KEY_SNI,
    KEY_FFL,
    KEY_INT,
    KEY_HEART_RATE,
    KEY_SPO2,
    KEY_COUNT
};

typedef struct { const char *name; int len; int id; } key_entry_t;
static const key_entry_t s_keys[] = {
    {"SpO2",                          4,  KEY_SPO2},
    {"Leak",                          4,  KEY_LEAK},
    {"_RR2",                          4,  KEY_RR2},
    {"_TD2",                          4,  KEY_TD2},
    {"_MV2",                          4,  KEY_MV2},
    {"_TGT",                          4,  KEY_TGT},
    {"_IE2",                          4,  KEY_IE2},
    {"HeartRate",                     9,  KEY_HEART_RATE},
    {"SnoreIndex",                   10,  KEY_SNI},
    {"PatientFlow",                  11,  KEY_PATIENT_FLOW},
    {"MaskPressure",                 12,  KEY_MASK_PRESSURE},
    {"FlowLimitation",               14,  KEY_FFL},
    {"InspiratoryDuration",          19,  KEY_INT},
    {"MaskPressure-TwoSecond",       22,  KEY_MASK_PRESSURE_2S},
    {"ExpiratoryPressure-TwoSecond", 28,  KEY_EXPR_PRESSURE_2S},
    {"InspiratoryPressure-TwoSecond",29,  KEY_INSP_PRESSURE_2S},
};
#define N_KEYS (int)(sizeof(s_keys) / sizeof(s_keys[0]))

static int parse_scaled_array(const char **p, const char *end, int16_t *out, int max_out)
{
    const char *s = *p;
    while (s < end && *s != '[') s++;
    if (s >= end || *s != '[') { *p = s; return 0; }
    s++;
    int count = 0;
    while (s < end && *s != ']' && count < max_out) {
        while (s < end && (*s == ' ' || *s == ',' || *s == '\t' || *s == '\n')) s++;
        if (s >= end || *s == ']') break;

        if (s + 3 < end && s[0] == 'n' && s[1] == 'u' && s[2] == 'l' && s[3] == 'l') {
            out[count++] = SNT_MISSING;
            s += 4;
            continue;
        }

        bool neg = false;
        if (s < end && (*s == '-' || *s == '+')) { neg = (*s == '-'); s++; }

        long ip = 0;
        while (s < end && *s >= '0' && *s <= '9') { ip = ip * 10 + (*s - '0'); s++; }

        int frac = 0, fd = 0;
        if (s < end && *s == '.') {
            s++;
            while (s < end && *s >= '0' && *s <= '9') {
                if (fd < 2) { frac = frac * 10 + (*s - '0'); fd++; }
                s++;
            }
        }

        long scaled = ip * 100;
        if (fd == 1) scaled += frac * 10;
        else if (fd == 2) scaled += frac;
        if (neg) scaled = -scaled;
        if (scaled > 32767) scaled = 32767;
        if (scaled < -32768) scaled = -32768;
        out[count++] = (int16_t)scaled;
    }
    while (s < end && *s != ']') s++;
    if (s < end && *s == ']') s++;
    *p = s;
    return count;
}

static int match_key(const char *key, int klen)
{
    for (int i = 0; i < N_KEYS; i++) {
        if (s_keys[i].len != klen) continue;
        if (strncmp(key, s_keys[i].name, klen) == 0) return s_keys[i].id;
    }
    return -1;
}

static int64_t parse_starttime_ms(const char *s, int len)
{
    if (len < 24) return -1;
    if (s[11] < '0' || s[11] > '9') return -1;
    int h   = (s[11] - '0') * 10 + (s[12] - '0');
    int m   = (s[14] - '0') * 10 + (s[15] - '0');
    int sec = (s[17] - '0') * 10 + (s[18] - '0');
    int ms  = (s[20] - '0') * 100 + (s[21] - '0') * 10 + (s[22] - '0');
    return (int64_t)h * 3600000 + m * 60000 + sec * 1000 + ms;
}

void session_writer_on_stream_data_raw(const char *json, int len)
{
    session_writer_t *s = session_writer_get_active();

    static bool s_first_logged = false;
    if (!s_first_logged) {
        s_first_logged = true;
        ESP_LOGI(TAG, "first StreamData (%d bytes): %.*s", len,
                 len > 512 ? 512 : len, json);
    }

    {
        int64_t silence_ms = 0;
        bool recovered = false;
        int64_t now_ms = esp_timer_get_time() / 1000;
        portENTER_CRITICAL(&s_stream_guard_mux);
        sw_stream_guard_on_rx(&s_stream_guard, now_ms, &silence_ms, &recovered);
        portEXIT_CRITICAL(&s_stream_guard_mux);
        if (recovered) {
            ESP_LOGI(TAG, "StreamData recovered after recovery trigger");
        } else if (silence_ms > 0) {
            ESP_LOGI(TAG, "StreamData resumed after %lld s of standby silence",
                     (long long)(silence_ms / 1000));
        }
    }

    const char *p = json;
    const char *end = json + len;

    int16_t flow_vals[32], press_vals[32], leak_vals[32];
    int flow_n = 0, press_n = 0, leak_n = 0;
    int16_t hr_val = -1, spo2_val = -1;
    bool hr_found = false, spo2_found = false;
    int16_t pld_vals[12];
    bool pld_found[12] = {false};
    for (int i = 0; i < 12; i++) pld_vals[i] = -1;

    int64_t cur_stream_ms = -1;
    {
        const char *st = strstr(json, "\"startTime\"");
        if (st) {
            const char *q = strchr(st + 11, '"');
            if (q) {
                q++;
                const char *qe = strchr(q, '"');
                if (qe) cur_stream_ms = parse_starttime_ms(q, (int)(qe - q));
            }
        }
    }

    while (p < end) {
        while (p < end && *p != '"') p++;
        if (p >= end) break;
        p++;
        const char *key_start = p;
        while (p < end && *p != '"') p++;
        if (p >= end) break;
        int klen = (int)(p - key_start);
        p++;

        while (p < end && (*p == ' ' || *p == ':')) p++;
        if (p >= end) break;
        if (*p != '[') continue;

        int id = match_key(key_start, klen);
        if (id < 0) continue;

        int16_t vals[32];
        int n = parse_scaled_array(&p, end, vals, 32);
        if (n <= 0) continue;

        switch (id) {
        case KEY_PATIENT_FLOW:
            memcpy(flow_vals, vals, n * sizeof(int16_t));
            flow_n = n;
            break;
        case KEY_MASK_PRESSURE:
            memcpy(press_vals, vals, n * sizeof(int16_t));
            press_n = n;
            break;
        case KEY_LEAK:
            memcpy(leak_vals, vals, n * sizeof(int16_t));
            leak_n = n;
            pld_vals[3] = vals[n - 1];
            pld_found[3] = true;
            break;
        case KEY_HEART_RATE:
            hr_val = vals[n - 1];
            hr_found = true;
            break;
        case KEY_SPO2:
            spo2_val = vals[n - 1];
            spo2_found = true;
            break;
        default:
            if (id >= KEY_MASK_PRESSURE_2S && id <= KEY_INT) {
                int pld_idx = id - KEY_MASK_PRESSURE_2S;
                pld_vals[pld_idx] = vals[n - 1];
                pld_found[pld_idx] = true;
            }
            break;
        }
    }

    /* PatientFlow: push to display */
    for (int j = 0; j < flow_n; j++) {
        bsp_display_push_flow(flow_vals[j] / 100.0f);
    }

    int64_t now_mono_ms = esp_timer_get_time() / 1000;

    /* Auto-start only on sustained therapy pressure + flow variation (blocks
     * standby baselines and post-cooldown pressure blips). */
    if (sw_detect_should_autostart(&s_detect,
                                   (s && session_writer_is_active(s)),
                                   flow_vals, flow_n,
                                   press_vals, press_n,
                                   now_mono_ms)) {
        ESP_LOGI(TAG, ">>> THERAPY detected via sustained flow+pressure (reboot mid-therapy?)");
        bsp_display_set_therapy_active(true);
        bsp_display_set_therapy_start_time(esp_timer_get_time());
        mqtt_manager_on_therapy_start();
        s = session_writer_start();
        if (s) {
            sw_detect_on_session_open(&s_detect, false, now_mono_ms);
        } else {
            ESP_LOGW(TAG, "session_writer_start() failed — "
                     "graph active but NOT recording to SD");
        }
    }

    /* Push leak rate to display for info panel mode.
     * PLD channel 3 = Leak, stored as value*100 in L/s (same raw format
     * as .snt files).  Convert to L/min: dig * 0.6f, matching
     * pld_leak_phys() in session_graph.c. */
    for (int j = 0; j < leak_n; j++) {
        if (leak_vals[j] >= 0) bsp_display_push_leak(leak_vals[j] * 0.6f);
    }
    if (pld_found[0] && pld_vals[0] >= 0)
        bsp_display_push_pressure(pld_vals[0] / 100.0f);

    if (!s || !session_writer_is_active(s)) return;

    /* If StreamData finally arrived into an empty session whose StartStream
     * stall lasted >= SW_SPLIT_GAP_MS, abort the empty shell and rotate to a
     * fresh session aligned to `now` so waveforms are never back-dated. */
    if (s->stream_notifications == 0 &&
        (esp_timer_get_time() - s->start_time_us) / 1000 >= SW_SPLIT_GAP_MS) {
        ESP_LOGW(TAG, "first StreamData arrived after %lld ms stall — rotating empty session %s",
                 (long long)((esp_timer_get_time() - s->start_time_us) / 1000),
                 s->session_id);
        sw_request_finalize(s, "aborted_no_stream", sw_now_epoch_ms(), false);
        s = session_writer_start();
        if (!s) return;
        sw_detect_on_session_open(&s_detect, true, now_mono_ms);
    }

    /* Close false/stuck sessions when MaskPressure stays in standby. */
    sw_watchdog_action_t wd = sw_detect_check_active_stream(
        &s_detect, press_vals, press_n, now_mono_ms);
    if (wd != SW_WATCHDOG_OK) {
        bool abort_no_therapy = (wd == SW_WATCHDOG_ABORT_NO_THERAPY);
        const char *wd_state = abort_no_therapy ? "aborted_no_therapy" : "timed_out";
        ESP_LOGW(TAG, "standby pressure timeout — closing session (%s)", wd_state);
        bsp_display_set_therapy_active(false);
        therapy_alert_on_therapy_stop();
        mqtt_manager_on_therapy_stop();
        sw_request_finalize(s, wd_state, sw_now_epoch_ms(),
                            !abort_no_therapy);
        return;
    }

    s->last_stream_us = esp_timer_get_time();

    xSemaphoreTake(s->fill_mutex, portMAX_DELAY);

    s->stream_notifications++;
    stream_batch_t *b = s->fill;

    /* ── Missing-packet compensation ───────────────────────────────
     * Short gaps (< SW_SPLIT_GAP_MS) hold the previous value,
     * absorbing AirSense 11 internal SD card write latency (cluster allocation,
     * directory updates, flash erase/write stalls) without losing 25 Hz waveform
     * phase. Long gaps (>= SW_SPLIT_GAP_MS) are true radio dropouts and are NOT padded:
     * fabricated physiological data would manufacture artificial apneas in
     * clinical scoring (OSCAR / SleepHQ). Beyond SW_SPLIT_GAP_MS the session
     * is split. */
    bool want_split = false;
    int64_t gap = 0;
    if (cur_stream_ms >= 0 && s->prev_stream_ms_valid) {
        gap = cur_stream_ms - s->prev_stream_ms;
        if (gap < 0) gap += 86400000;
        int missing = 0;
        sw_gap_action_t action = sw_gap_action(gap, &missing);
        if (action != SW_GAP_NONE) {
            if (action == SW_GAP_PAD) {
                ESP_LOGW(TAG, "StreamData gap: %lldms (%d missing notifications), "
                         "inserting compensation", (long long)gap, missing);
                s->gap_events++;
                s->gap_missing_total += missing;

                for (int m = 0; m < missing; m++) {
                    uint32_t base = b->n_brp;
                    if (base + 5 <= BRP_CAP && s->last_brp_valid) {
                        for (int j = 0; j < 5; j++) {
                            b->brp_flow[base + j] = s->last_flow;
                            b->brp_press[base + j] = s->last_press;
                        }
                        b->n_brp = base + 5;
                    } else if (s->last_brp_valid) {
                        s->brp_dropped += 5;
                    }
                }
                for (int m = 0; m < missing; m++) {
                    if (s->sa2_countdown <= 1) {
                        s->sa2_countdown = 5;
                        if (b->n_sa2 < SA2_CAP) {
                            b->sa2_hr[b->n_sa2] = s->last_hr_valid ? s->last_hr : SNT_MISSING;
                            b->sa2_spo2[b->n_sa2] = s->last_spo2_valid ? s->last_spo2 : SNT_MISSING;
                            b->n_sa2++;
                        } else {
                            s->sa2_dropped++;
                        }
                    } else {
                        s->sa2_countdown--;
                    }
                }
                for (int m = 0; m < missing; m++) {
                    if (s->pld_countdown <= 1) {
                        s->pld_countdown = 10;
                        if (s->last_pld_valid && b->n_pld < PLD_CAP) {
                            for (int k = 0; k < 12; k++)
                                b->pld[b->n_pld][k] = s->last_pld[k];
                            b->n_pld++;
                        } else if (s->last_pld_valid) {
                            s->pld_dropped++;
                        }
                    } else {
                        s->pld_countdown--;
                    }
                }
            } else if (action == SW_GAP_SPLIT) {
                /* Uncompensated discontinuity — record it honestly. */
                int64_t offset_ms = s->start_epoch_ms > 0
                    ? (esp_timer_get_time() - s->start_time_us) / 1000 : 0;
                s->gap_long_events++;
                s->gap_long_ms_total += (uint64_t)gap;
                if (s->gap_long_first_ms == 0) s->gap_long_first_ms = offset_ms;
                s->gap_long_last_ms = offset_ms;
                ESP_LOGW(TAG, "long StreamData gap: %lld ms (%d notifications) — "
                         "not compensated", (long long)gap, missing);
                want_split = true;
            }
        }
    }

    if (cur_stream_ms >= 0) {
        s->prev_stream_ms = cur_stream_ms;
        s->prev_stream_ms_valid = true;
    }

    if (want_split) {
        /* Split rather than emit a continuous-looking timeline across a
         * radio drop.  .snt assumes uniform sampling, so a gap this large
         * cannot be represented honestly inside one session without
         * fabricating false physiological data. */
        xSemaphoreGive(s->fill_mutex);
        ESP_LOGW(TAG, "splitting session at long gap (%lld ms)", (long long)gap);
        /* Latch the incident for the deferred diagnostic pull (Phase C in
         * .ai/RECONNECT/PLAN.md).  A gap this large is either a
         * supervision-timeout drop (already latched by the disconnect
         * handler — mark() is idempotent) or a silent AS11 stall that
         * survived without one; both qualify for end-of-night
         * diagnostics.  Collection itself never happens here — the split
         * path is mid-therapy and the new session must start streaming
         * immediately. */
        as11_ble_incident_mark("long_gap");
        int64_t now_ms = sw_now_epoch_ms();
        int64_t end_epoch_ms = now_ms - gap;
        if (end_epoch_ms < s->start_epoch_ms) {
            end_epoch_ms = s->start_epoch_ms;
        }
        sw_request_finalize(s, "split", end_epoch_ms, true);
        s = session_writer_start();
        if (!s) return;
        sw_detect_on_session_open(&s_detect, s_detect.started_from_event,
                                  now_mono_ms);
        xSemaphoreTake(s->fill_mutex, portMAX_DELAY);
        b = s->fill;
        s->prev_stream_ms = cur_stream_ms;
        s->prev_stream_ms_valid = true;
    }

    /* BRP: flow + pressure appended in lockstep at the same buffer index. */
    {
        uint32_t base = b->n_brp;
        int n_pairs = flow_n > press_n ? flow_n : press_n;
        int room = (int)(BRP_CAP - base);
        int added = n_pairs;
        if (added > room) {
            s->brp_dropped += (uint32_t)(added - room);
            added = room;
        }
        for (int j = 0; j < added; j++) {
            b->brp_flow[base + j]  = (j < flow_n)  ? flow_vals[j]  : SNT_MISSING;
            b->brp_press[base + j] = (j < press_n) ? press_vals[j] : SNT_MISSING;
        }
        b->n_brp = base + (uint32_t)added;
        if (added > 0) {
            s->last_flow = b->brp_flow[b->n_brp - 1];
            s->last_press = b->brp_press[b->n_brp - 1];
            s->last_brp_valid = true;
        }
    }

    /* SA2: 1 Hz, decimated from the 5 Hz report. */
    if (--s->sa2_countdown == 0) {
        s->sa2_countdown = 5;
        if (b->n_sa2 < SA2_CAP) {
            b->sa2_hr[b->n_sa2] = hr_found ? hr_val : SNT_MISSING;
            b->sa2_spo2[b->n_sa2] = spo2_found ? spo2_val : SNT_MISSING;
            b->n_sa2++;
        } else {
            s->sa2_dropped++;
        }
        if (hr_found) { s->last_hr = hr_val; s->last_hr_valid = true; }
        if (spo2_found) { s->last_spo2 = spo2_val; s->last_spo2_valid = true; }
    } else if (spo2_found && b->n_sa2 > 0) {
        b->sa2_spo2[b->n_sa2 - 1] = spo2_val;
        s->last_spo2 = spo2_val;
        s->last_spo2_valid = true;
    }

    /* PLD: 12 channels at 0.5 Hz, decimated from the 5 Hz report. */
    if (--s->pld_countdown == 0) {
        s->pld_countdown = 10;
        bool any_found = false;
        for (int k = 0; k < 12; k++) {
            if (pld_found[k]) { any_found = true; break; }
        }
        if (any_found) {
            if (b->n_pld < PLD_CAP) {
                for (int k = 0; k < 12; k++)
                    b->pld[b->n_pld][k] = pld_found[k] ? pld_vals[k] : SNT_MISSING;
                b->n_pld++;
                for (int k = 0; k < 12; k++)
                    s->last_pld[k] = b->pld[b->n_pld - 1][k];
                s->last_pld_valid = true;
            } else {
                s->pld_dropped++;
            }
        }
    }

    /* Hand off to the storage worker before anything can be clipped.  No
     * file I/O happens here — only a pointer swap. */
    if (b->n_brp >= BRP_COMMIT_THRESHOLD ||
        b->n_sa2 >= SA2_CAP - 5 ||
        b->n_pld >= PLD_CAP - 20) {
        swap_and_enqueue_locked(s);
    }

    xSemaphoreGive(s->fill_mutex);
}

/* ── Notification dispatch ────────────────────────────────────────── */

void session_writer_on_notification(session_writer_t *s, const cJSON *msg)
{
    if (!msg) return;

    cJSON *method = cJSON_GetObjectItem(msg, "method");
    const char *method_str = method ? method->valuestring : NULL;
    if (!method_str) return;

    ESP_LOGD(TAG, "notification: %s", method_str);

    if (strcmp(method_str, "EventNotification") == 0) {
        const char *report = NULL;
        as11_event_t ev_type = check_event_notification(msg, &report);

        if (ev_type == AS11_EV_THERAPY_STOP) {
            ESP_LOGI(TAG, ">>> THERAPY STOP detected");
            crash_diag_note_activity("therapy_stop");
            sw_detect_on_therapy_stop(&s_detect);
            bsp_display_set_therapy_active(false);
            therapy_alert_on_therapy_stop();
            mqtt_manager_on_therapy_stop();
            if (s && s->active) {
                s->stop_reason = "event";
                write_event(s, msg);
                sw_request_finalize(s, "completed",
                                    sw_now_epoch_ms(), true);
                s = NULL;
            }
            return;
        }
        if (ev_type == AS11_EV_THERAPY_START) {
            ESP_LOGI(TAG, ">>> THERAPY START detected");
            crash_diag_note_activity("therapy_start");
            sw_detect_on_therapy_start(&s_detect);
            therapy_alert_on_therapy_start();
            bsp_display_set_therapy_active(true);

            int64_t now_us = esp_timer_get_time();
            bool duplicate = false;
            if (report && report[0] && strcmp(report, s_last_start_report) == 0) {
                duplicate = true;
            } else if (s && s->active &&
                       (now_us - s->start_time_us) / 1000 < SW_START_DEBOUNCE_MS) {
                duplicate = true;
            }
            if (report && report[0])
                strlcpy(s_last_start_report, report, sizeof(s_last_start_report));
            if (!duplicate) bsp_display_set_therapy_start_time(now_us);
            mqtt_manager_on_therapy_start();

            if (s && s->active && !duplicate) {
                /* A genuine TherapyStart while a session is still open means
                 * the TherapyStop was missed (BLE dropout across the end of
                 * therapy).  Rotate: without this the sessions glue together,
                 * and an inactivity watchdog never fires because the new
                 * therapy's StreamData keeps resetting it. */
                ESP_LOGW(TAG, "TherapyStart while session active — "
                         "missed TherapyStop, rotating session");
                sw_request_finalize(s, "rotated",
                                    sw_now_epoch_ms(), true);
                s = NULL;
            } else if (duplicate && s && s->active) {
                ESP_LOGI(TAG, "duplicate TherapyStart ignored (echo)");
            }

            bool opened_new = (!s || !s->active);
            if (opened_new) {
                s = start_recording(true);
            }
            if (s) {
                if (opened_new) {
                    sw_detect_on_session_open(&s_detect, true, now_us / 1000);
                } else {
                    s_detect.started_from_event = true;
                }
                write_event(s, msg);
            } else {
                ESP_LOGW(TAG, "session_writer_start() failed — "
                         "graph active but NOT recording to SD");
            }

            {
                bool ble_conn = as11_ble_is_connected();
                portENTER_CRITICAL(&s_stream_guard_mux);
                sw_stream_action_t act = sw_stream_guard_on_therapy_trigger(
                    &s_stream_guard, now_us / 1000, ble_conn);
                portEXIT_CRITICAL(&s_stream_guard_mux);
                if (act == SW_STREAM_ACT_REARM) {
                    ESP_LOGW(TAG, "THERAPY START with silent StreamData — requesting StartStream re-arm");
                    as11_ble_request_stream_rearm("therapy_start");
                }
            }
            return;
        }
        if (ev_type == AS11_EV_MASK_FIT_START) {
            ESP_LOGI(TAG, ">>> MASK FIT / DIAGNOSTIC START detected (suppressing therapy)");
            sw_detect_on_mask_fit_start(&s_detect);
            bsp_display_set_therapy_active(false);
            mqtt_manager_on_therapy_stop();
            /* If a session was started by flow heuristic within the last 15 seconds
             * before the MaskFit event arrived, abort the false session. */
            if (s && s->active && !s_detect.started_from_event) {
                int64_t dur_ms = (esp_timer_get_time() - s->start_time_us) / 1000;
                if (dur_ms < 15000) {
                    ESP_LOGW(TAG, "aborting false session opened by Mask Fit airflow (%lld ms)",
                             (long long)dur_ms);
                    sw_request_finalize(s, "aborted_mask_fit",
                                        sw_now_epoch_ms(), false);
                    s = NULL;
                }
            }
            return;
        }
        if (ev_type == AS11_EV_MASK_FIT_STOP) {
            ESP_LOGI(TAG, ">>> MASK FIT / DIAGNOSTIC STOP detected");
            sw_detect_on_mask_fit_stop(&s_detect);
            return;
        }
        if (ev_type == AS11_EV_COOLDOWN_START) {
            ESP_LOGI(TAG, ">>> COOLDOWN (tube drying) STARTED");
            sw_detect_on_cooldown_start(&s_detect);
            bsp_display_set_therapy_active(false);
            therapy_alert_on_therapy_stop();
            mqtt_manager_on_therapy_stop();
            if (s && s->active) {
                ESP_LOGI(TAG, "finalizing therapy session on CooldownStarted");
                s->stop_reason = "standby";
                write_event(s, msg);
                sw_request_finalize(s, "completed",
                                    sw_now_epoch_ms(), true);
                s = NULL;
            }
            return;
        }
        if (ev_type == AS11_EV_COOLDOWN_STOP) {
            ESP_LOGI(TAG, ">>> COOLDOWN (tube drying) STOPPED");
            sw_detect_on_cooldown_stop(&s_detect);
            return;
        }
        if (ev_type == AS11_EV_STANDBY_START) {
            ESP_LOGD(TAG, ">>> STANDBY STARTED");
            sw_detect_on_standby_start(&s_detect);
            if (s && s->active) {
                ESP_LOGI(TAG, "finalizing therapy session on StandbyStarted");
                s->stop_reason = "standby";
                bsp_display_set_therapy_active(false);
                therapy_alert_on_therapy_stop();
                mqtt_manager_on_therapy_stop();
                write_event(s, msg);
                sw_request_finalize(s, "completed",
                                    sw_now_epoch_ms(), true);
                s = NULL;
            }
            return;
        }
        if (ev_type != AS11_EV_NONE) return;

        cJSON *params = cJSON_GetObjectItem(msg, "params");
        if (params) {
            cJSON *data_id = cJSON_GetObjectItem(params, "dataId");
            if (data_id && cJSON_IsString(data_id) &&
                strcmp(data_id->valuestring, "_SNC") == 0) {
                cJSON *events = cJSON_GetObjectItem(params, "events");
                if (events && cJSON_IsArray(events)) {
                    cJSON *ev = cJSON_GetArrayItem(events, 0);
                    if (ev) {
                        cJSON *val = cJSON_GetObjectItem(ev, "value");
                        if (val && cJSON_IsNumber(val)) {
                            s_snc_value = (int64_t)val->valuedouble;
                            s_snc_changed = true;
                            ESP_LOGI(TAG, ">>> _SNC ValueChange: %lld",
                                     (long long)s_snc_value);
                        }
                    }
                }
                return;
            }
            /* _ZLE ValueChange — the AS11 omits reportTime here, so capture
             * the NTP time at receipt and inject it.  The pair (AS11 event +
             * ntpTimeMs) is also what lets crash recovery derive a
             * session-local drift instead of trusting a stale estimate. */
            if (data_id && cJSON_IsString(data_id) &&
                strcmp(data_id->valuestring, "_ZLE") == 0) {
                int zle_val = -1;
                cJSON *events = cJSON_GetObjectItem(params, "events");
                if (events && cJSON_IsArray(events)) {
                    cJSON *ev = cJSON_GetArrayItem(events, 0);
                    if (ev) {
                        cJSON *val = cJSON_GetObjectItem(ev, "value");
                        if (val && cJSON_IsNumber(val))
                            zle_val = (int)val->valuedouble;
                    }
                }
                if (s && s->active) {
                    cJSON *zle_copy = cJSON_Duplicate(msg, 1);
                    if (zle_copy) {
                        cJSON *zp = cJSON_GetObjectItem(zle_copy, "params");
                        if (zp) {
                            cJSON *ze = cJSON_GetObjectItem(zp, "events");
                            if (ze && cJSON_IsArray(ze)) {
                                cJSON *zev = cJSON_GetArrayItem(ze, 0);
                                if (zev) {
                                    int64_t ntp_ms = sw_now_epoch_ms();
                                    cJSON_AddNumberToObject(zev, "ntpTimeMs",
                                                            (double)ntp_ms);
                                }
                            }
                        }
                        queue_event_json(s, cJSON_PrintUnformatted(zle_copy));
                        cJSON_Delete(zle_copy);
                    }
                }
                sw_detect_on_zle(&s_detect, zle_val, (s && s->active));
                ESP_LOGI(TAG, ">>> _ZLE ValueChange: %d (%s)",
                         zle_val, zle_val == 1 ? "rising edge" : "falling edge");
                if (zle_val == 1) {
                    int64_t now_ms = esp_timer_get_time() / 1000;
                    bool ble_conn = as11_ble_is_connected();
                    portENTER_CRITICAL(&s_stream_guard_mux);
                    sw_stream_action_t act = sw_stream_guard_on_therapy_trigger(
                        &s_stream_guard, now_ms, ble_conn);
                    portEXIT_CRITICAL(&s_stream_guard_mux);
                    if (act == SW_STREAM_ACT_REARM) {
                        ESP_LOGW(TAG, "_ZLE=1 with silent StreamData — requesting StartStream re-arm");
                        as11_ble_request_stream_rearm("zle_rising");
                    }
                }
                return;
            }
        }

        if (s && s->active) write_event(s, msg);
        return;
    }

    if (s && s->active) write_event(s, msg);
}

/* ════════════════════════════════════════════════════════════════════
 *  Crash recovery
 *
 *  Physical records are authoritative, not the header count: the
 *  buffer-full path used to write records without updating the header, so
 *  a crash can leave a stale-LOW header with complete, readable records
 *  beyond it.  Taking min(header, physical) would deliberately discard
 *  them — and because both convert_snt_to_edf() and the "no therapy"
 *  suppression read the header count, a stale-low header does not just
 *  under-report: it truncates the export or drops the session entirely.
 * ════════════════════════════════════════════════════════════════════ */

typedef struct {
    uint32_t records;
    int64_t  start_epoch_ms;
    bool     valid;
    bool     repaired;
} snt_scan_t;

/* Validate geometry, count complete records from the file size, and repair
 * the header in both directions. */
static snt_scan_t scan_and_repair_snt(const char *path, uint8_t want_ch,
                                      uint16_t want_hz)
{
    snt_scan_t r = {0};
    FILE *f = fopen(path, "r+b");
    if (!f) return r;

    snt_header_t hdr;
    if (fread(&hdr, 1, SNT_HEADER_SIZE, f) != SNT_HEADER_SIZE ||
        hdr.magic != SNT_MAGIC) {
        fclose(f);
        return r;
    }
    /* Reject implausible geometry rather than computing nonsense from it. */
    if (hdr.version == 0 || hdr.version > SNT_VERSION ||
        hdr.n_channels == 0 || hdr.n_channels > 16 ||
        hdr.sample_bytes != 2 || hdr.sample_hz_x10 == 0) {
        ESP_LOGW(TAG, "recover: %s has implausible geometry "
                 "(v=%u ch=%u sb=%u hz10=%u)", path,
                 hdr.version, hdr.n_channels, hdr.sample_bytes,
                 hdr.sample_hz_x10);
        fclose(f);
        return r;
    }
    if (want_ch && hdr.n_channels != want_ch) {
        ESP_LOGW(TAG, "recover: %s channel mismatch (%u != %u)",
                 path, hdr.n_channels, want_ch);
    }
    if (want_hz && hdr.sample_hz_x10 != want_hz) {
        ESP_LOGW(TAG, "recover: %s rate mismatch (%u != %u)",
                 path, hdr.sample_hz_x10, want_hz);
    }

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return r; }
    long size = ftell(f);
    if (size < (long)SNT_HEADER_SIZE) { fclose(f); return r; }

    uint32_t rec_bytes = snt_record_bytes(&hdr);
    uint64_t payload = (uint64_t)size - SNT_HEADER_SIZE;
    uint32_t physical = (uint32_t)(payload / rec_bytes);
    uint64_t partial = payload % rec_bytes;
    if (partial) {
        ESP_LOGW(TAG, "recover: %s has a %llu-byte partial trailing record "
                 "(ignored)", path, (unsigned long long)partial);
    }

    r.records = physical;
    r.start_epoch_ms = hdr.start_epoch_ms;
    r.valid = true;

    if (hdr.sample_count != physical) {
        ESP_LOGW(TAG, "recover: %s header says %u records, %u are present — "
                 "repairing header", path,
                 (unsigned)hdr.sample_count, (unsigned)physical);
        if (fseek(f, offsetof(snt_header_t, sample_count), SEEK_SET) == 0 &&
            fwrite(&physical, sizeof(uint32_t), 1, f) == 1 &&
            fflush(f) == 0) {
            fsync(fileno(f));
            r.repaired = true;
        } else {
            ESP_LOGE(TAG, "recover: header repair failed for %s", path);
        }
    }

    fclose(f);
    return r;
}

/* Parse "YYYY-MM-DDTHH:MM:SS[.mmm]Z" to epoch ms.
 *
 * reportTime is UTC in the AS11 clock domain, so it must NOT go through
 * mktime() (which would apply the local timezone offset and put the derived
 * drift hours out).  Uses the same civil-from-days algorithm as
 * edf_gen.c:parse_iso8601_utc_ms() so both agree exactly. */
static int64_t parse_iso8601_utc_ms(const char *iso_str)
{
    if (!iso_str) return -1;
    int year = 0, mon = 0, mday = 0, hour = 0, min = 0, sec = 0, ms = 0;
    int n = sscanf(iso_str, "%d-%d-%dT%d:%d:%d.%dZ",
                   &year, &mon, &mday, &hour, &min, &sec, &ms);
    if (n < 6) {
        n = sscanf(iso_str, "%d-%d-%dT%d:%d:%dZ",
                   &year, &mon, &mday, &hour, &min, &sec);
        if (n < 6) return -1;
        ms = 0;
    }
    /* Howard Hinnant's days-from-civil algorithm (public domain). */
    int y = year;
    int m = mon;
    int d = mday;
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int)doe - 719468;
    int64_t secs = days * 86400 + hour * 3600 + min * 60 + sec;
    return secs * 1000 + ms;
}

/* Allocate helper prioritizing PSRAM to conserve internal DRAM. */
static inline void *psram_or_heap_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(sz);
    return p;
}

static inline void *psram_or_heap_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(n, sz);
    return p;
}

/* Derive a session-local drift from a durable event carrying both the AS11
 * reportTime and the NTP time captured at receipt.  Preferred over any
 * persisted estimate because it belongs to *this* session. */
static bool drift_from_events(const char *events_path, int64_t *out_drift,
                              int64_t *out_at)
{
    FILE *f = fopen(events_path, "r");
    if (!f) return false;

    char *line = psram_or_heap_malloc(2048);
    if (!line) {
        fclose(f);
        return false;
    }
    bool found = false;
    while (fgets(line, 2048, f)) {
        if (!strstr(line, "ntpTimeMs")) continue;
        cJSON *root = cJSON_Parse(line);
        if (!root) continue;
        cJSON *params = cJSON_GetObjectItem(root, "params");
        cJSON *events = params ? cJSON_GetObjectItem(params, "events") : NULL;
        cJSON *ev = (events && cJSON_IsArray(events)) ?
                     cJSON_GetArrayItem(events, 0) : NULL;
        cJSON *ntp = ev ? cJSON_GetObjectItem(ev, "ntpTimeMs") : NULL;
        cJSON *rt = ev ? cJSON_GetObjectItem(ev, "reportTime") : NULL;
        if (ntp && cJSON_IsNumber(ntp) && rt && cJSON_IsString(rt)) {
            int64_t as11_ms = parse_iso8601_utc_ms(rt->valuestring);
            if (as11_ms > 0) {
                int64_t ntp_ms = (int64_t)ntp->valuedouble;
                int64_t drift = ntp_ms - as11_ms;
                /* Sanity: a plausible AS11 drift is minutes, not days.  A
                 * wild value means the pair is not trustworthy, so fall
                 * through to the persisted estimate instead. */
                if (drift > -86400000LL && drift < 86400000LL) {
                    *out_drift = drift;
                    *out_at = ntp_ms;
                    found = true;
                }
            }
        }
        cJSON_Delete(root);
        if (found) break;
    }
    free(line);
    fclose(f);
    return found;
}

/* Read an existing manifest and decide whether the session is already
 * final.  Presence alone must not suppress recovery: a crash can leave a
 * truncated or half-written file. */
static bool manifest_is_final(const char *path, const char **start_reason)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 16384) { fclose(f); return false; }

    char *buf = psram_or_heap_malloc(size + 1);
    if (!buf) { fclose(f); return false; }
    size_t rd = fread(buf, 1, size, f);
    fclose(f);
    buf[rd] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        ESP_LOGW(TAG, "recover: %s is not valid JSON — treating as unfinished",
                 path);
        return false;
    }
    const char *reason = cJSON_GetStringValue(cJSON_GetObjectItem(root, "start_reason"));
    if (reason && !strcmp(reason, "event")) *start_reason = "event";
    if (reason && !strcmp(reason, "heuristic")) *start_reason = "heuristic";
    cJSON *state = cJSON_GetObjectItem(root, "state");
    bool final = false;
    if (state && cJSON_IsString(state)) {
        const char *v = state->valuestring;
        final = (strcmp(v, "completed") == 0 || strcmp(v, "interrupted") == 0 ||
                 strcmp(v, "timed_out") == 0 || strcmp(v, "rotated") == 0 ||
                 strcmp(v, "split") == 0 || strcmp(v, "storage_failed") == 0 ||
                 strncmp(v, "aborted_", 8) == 0);
    }
    cJSON_Delete(root);
    return final;
}

typedef struct {
    char day_path[300];
    char tmp_path[420];
    char json_path[420];
    char path[420];
    char tmp[440];
    char prefix[40];
    char iso_start[32];
    snt_scan_t flow_s;
    snt_scan_t press_s;
    snt_scan_t mm_s;
    snt_scan_t sa2_s;
    snt_scan_t pld_s;
    snt_ckpt_t ck;
} recover_ctx_t;

static void scan_snt4_file_counts(const char *path,
                                  uint32_t *flow_cnt, uint32_t *press_cnt,
                                  uint32_t *mm_cnt, uint32_t *pld_cnt, uint32_t *sa2_cnt,
                                  int64_t *earliest_ms, bool *has_any_block,
                                  bool *drift_found, int64_t *out_drift, int64_t *out_at)
{
    uint64_t trimmed = 0;
    if (snt4_truncate_torn_tail(path, &trimmed) == 0 && trimmed > 0) {
        ESP_LOGW(TAG, "recover: truncated %llu torn bytes from %s",
                 (unsigned long long)trimmed, path);
    }

    snt4_reader_t *r = snt4_reader_open(path);
    if (!r) return;

    snt4_record_t rec;
    while (snt4_reader_next(r, &rec) > 0) {
        if (rec.type == SNT4_REC_DATA_BLOCK && rec.stream) {
            if (has_any_block) *has_any_block = true;
            if (earliest_ms && *earliest_ms <= 0 && rec.block.start_epoch_us > 0) {
                *earliest_ms = rec.block.start_epoch_us / 1000LL;
            }
            const char *st = rec.stream->stream_type;
            if (flow_cnt  && strcmp(st, "cpap.flow") == 0)    *flow_cnt  += rec.block.n_samples;
            if (press_cnt && strcmp(st, "cpap.press") == 0)   *press_cnt += rec.block.n_samples;
            if (mm_cnt    && strcmp(st, "cpap.flow_mm") == 0) *mm_cnt    += rec.block.n_samples;
            if (pld_cnt   && strcmp(st, "cpap.pld") == 0)     *pld_cnt   += rec.block.n_samples;
            if (sa2_cnt   && strcmp(st, "cpap.sa2") == 0)     *sa2_cnt   += rec.block.n_samples;
        } else if (rec.type == SNT4_REC_EVENT_BLOCK && drift_found && !*drift_found && rec.payload && rec.payload_len > 0) {
            const char *p = (const char *)rec.payload;
            const char *end = p + rec.payload_len;
            while (p < end && !*drift_found) {
                const char *nl = memchr(p, '\n', (size_t)(end - p));
                size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
                if (llen > 0) {
                    char *line = psram_or_heap_malloc(llen + 1u);
                    if (line) {
                        memcpy(line, p, llen);
                        line[llen] = '\0';
                        if (strstr(line, "ntpTimeMs")) {
                            cJSON *root = cJSON_Parse(line);
                            if (root) {
                                cJSON *data = cJSON_GetObjectItem(root, "data");
                                cJSON *obj = (data && cJSON_IsObject(data)) ? data : root;
                                cJSON *ntp = cJSON_GetObjectItem(obj, "ntpTimeMs");
                                cJSON *rt  = cJSON_GetObjectItem(obj, "reportTime");
                                if (cJSON_IsNumber(ntp) && cJSON_IsString(rt)) {
                                    int64_t as11_ms = parse_iso8601_utc_ms(rt->valuestring);
                                    if (as11_ms > 0) {
                                        int64_t ntp_ms = (int64_t)ntp->valuedouble;
                                        int64_t drift = ntp_ms - as11_ms;
                                        if (drift > -86400000LL && drift < 86400000LL) {
                                            *out_drift = drift;
                                            *out_at = ntp_ms;
                                            *drift_found = true;
                                        }
                                    }
                                }
                                cJSON_Delete(root);
                            }
                        }
                        free(line);
                    }
                }
                p = nl ? (nl + 1) : end;
            }
        }
    }
    snt4_reader_close(r);
}

void session_writer_recover(void)
{
    if (!sd_storage_is_ready()) return;

    /* A day rebuild that was interrupted while publishing left the export tree
     * for that day incomplete.  Re-queue it before touching anything else. */
    {
        char day[16];
        if (edf_gen_take_interrupted_rebuild(day, sizeof(day))) {
            ESP_LOGW(TAG, "day %s was mid-publish when the device restarted — "
                     "re-queueing its export", day);
            pending_export_mark(day);
        }
    }

    recover_ctx_t *ctx = psram_or_heap_calloc(1, sizeof(recover_ctx_t));
    if (!ctx) {
        ESP_LOGE(TAG, "recover: failed to allocate recovery context");
        return;
    }

    DIR *dir = opendir(SD_STREAMS_DIR);
    if (!dir) {
        free(ctx);
        return;
    }

    struct dirent *ent;
    int recovered = 0;

    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strlen(ent->d_name) != 8) continue;  /* YYYYMMDD */

        snprintf(ctx->day_path, sizeof(ctx->day_path), "%s/%s", SD_STREAMS_DIR, ent->d_name);

        DIR *day_dir = opendir(ctx->day_path);
        if (!day_dir) continue;

        struct dirent *day_ent;
        while ((day_ent = readdir(day_dir)) != NULL) {
            if (day_ent->d_name[0] == '.') continue;

            const char *flow_suffix = strstr(day_ent->d_name, "_flow.snt");
            const char *brp_suffix  = strstr(day_ent->d_name, "_brp.snt");
            const char *suffix = flow_suffix ? flow_suffix : brp_suffix;
            if (!suffix || strcmp(suffix, flow_suffix ? "_flow.snt" : "_brp.snt") != 0)
                continue;
            bool is_v2 = (flow_suffix != NULL);

            size_t prefix_len = suffix - day_ent->d_name;
            if (prefix_len >= sizeof(ctx->prefix)) continue;
            memcpy(ctx->prefix, day_ent->d_name, prefix_len);
            ctx->prefix[prefix_len] = '\0';

            /* An unfinished EDF import carries a .importing marker and will
             * be cleaned + re-imported from IMPORT/ by edf_import — never
             * fabricate a live "interrupted" manifest for it. */
            snprintf(ctx->tmp_path, sizeof(ctx->tmp_path), "%s/%s_session.json.importing",
                     ctx->day_path, ctx->prefix);
            struct stat imp_st;
            if (stat(ctx->tmp_path, &imp_st) == 0) continue;

            /* Leftover temp manifest from a crash mid-rename. */
            snprintf(ctx->tmp_path, sizeof(ctx->tmp_path), "%s/%s_session.json.tmp",
                     ctx->day_path, ctx->prefix);
            if (unlink(ctx->tmp_path) == 0) {
                ESP_LOGW(TAG, "recover: removed stale temp manifest for %s", ctx->prefix);
            }

            snprintf(ctx->json_path, sizeof(ctx->json_path), "%s/%s_session.json",
                     ctx->day_path, ctx->prefix);
            const char *start_reason = NULL;
            if (manifest_is_final(ctx->json_path, &start_reason)) continue;

            ESP_LOGW(TAG, "found interrupted session: %s/%s — recovering",
                     ent->d_name, ctx->prefix);

            int64_t start_epoch_ms = 0;
            memset(&ctx->flow_s, 0, sizeof(ctx->flow_s));
            memset(&ctx->press_s, 0, sizeof(ctx->press_s));
            memset(&ctx->mm_s, 0, sizeof(ctx->mm_s));
            memset(&ctx->sa2_s, 0, sizeof(ctx->sa2_s));
            memset(&ctx->pld_s, 0, sizeof(ctx->pld_s));

            snprintf(ctx->tmp_path, sizeof(ctx->tmp_path), "%s/%s_overview.snt",
                     ctx->day_path, ctx->prefix);
            snprintf(ctx->path, sizeof(ctx->path), "%s/%s_flow.snt",
                     ctx->day_path, ctx->prefix);
            struct stat ov_st;
            bool is_v4 = is_v2 && (snt4_file_is_gzip(ctx->path) || stat(ctx->tmp_path, &ov_st) == 0);

            int64_t v4_drift_ms = 0, v4_drift_at = 0;
            bool v4_drift_found = false;

            if (is_v4) {
                int64_t flow_start_ms = 0;
                bool flow_any = false, press_any = false, ov_any = false;
                scan_snt4_file_counts(ctx->path, &ctx->flow_s.records, NULL, NULL, NULL, NULL,
                                      &flow_start_ms, &flow_any, NULL, NULL, NULL);
                ctx->flow_s.valid = flow_any;
                ctx->flow_s.start_epoch_ms = flow_start_ms;

                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_press.snt", ctx->day_path, ctx->prefix);
                scan_snt4_file_counts(ctx->path, NULL, &ctx->press_s.records, NULL, NULL, NULL,
                                      &flow_start_ms, &press_any, NULL, NULL, NULL);
                ctx->press_s.valid = press_any;

                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_overview.snt", ctx->day_path, ctx->prefix);
                scan_snt4_file_counts(ctx->path, NULL, NULL,
                                      &ctx->mm_s.records, &ctx->pld_s.records, &ctx->sa2_s.records,
                                      &flow_start_ms, &ov_any,
                                      &v4_drift_found, &v4_drift_ms, &v4_drift_at);
                if (!ctx->flow_s.valid && flow_start_ms > 0) {
                    ctx->flow_s.start_epoch_ms = flow_start_ms;
                    ctx->flow_s.valid = true;
                }
                if (ctx->flow_s.start_epoch_ms > 0) start_epoch_ms = ctx->flow_s.start_epoch_ms;
            } else if (is_v2) {
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_flow.snt", ctx->day_path, ctx->prefix);
                ctx->flow_s = scan_and_repair_snt(ctx->path, 1, 250);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_press.snt", ctx->day_path, ctx->prefix);
                ctx->press_s = scan_and_repair_snt(ctx->path, 1, 250);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_flow_mm.snt", ctx->day_path, ctx->prefix);
                ctx->mm_s = scan_and_repair_snt(ctx->path, 2, 10);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_sa2.snt", ctx->day_path, ctx->prefix);
                ctx->sa2_s = scan_and_repair_snt(ctx->path, 2, 10);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_pld.snt", ctx->day_path, ctx->prefix);
                ctx->pld_s = scan_and_repair_snt(ctx->path, 12, 5);
                if (ctx->flow_s.valid) start_epoch_ms = ctx->flow_s.start_epoch_ms;
            } else {
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_brp.snt", ctx->day_path, ctx->prefix);
                ctx->flow_s = scan_and_repair_snt(ctx->path, 0, 0);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_brp_mm.snt", ctx->day_path, ctx->prefix);
                ctx->mm_s = scan_and_repair_snt(ctx->path, 0, 0);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_sa2.snt", ctx->day_path, ctx->prefix);
                ctx->sa2_s = scan_and_repair_snt(ctx->path, 2, 10);
                snprintf(ctx->path, sizeof(ctx->path), "%s/%s_pld.snt", ctx->day_path, ctx->prefix);
                ctx->pld_s = scan_and_repair_snt(ctx->path, 12, 5);
                if (ctx->flow_s.valid) start_epoch_ms = ctx->flow_s.start_epoch_ms;
            }

            /* v2/v4 pair: the exported lockstep length is the shorter of the
             * two, and a mismatch is worth saying out loud. */
            uint32_t brp_records = ctx->flow_s.records;
            if ((is_v2 || is_v4) && ctx->press_s.valid) {
                if (ctx->press_s.records != ctx->flow_s.records) {
                    ESP_LOGW(TAG, "recover: flow/press count mismatch "
                             "(%u vs %u) — using the smaller",
                             (unsigned)ctx->flow_s.records, (unsigned)ctx->press_s.records);
                }
                brp_records = ctx->flow_s.records < ctx->press_s.records
                            ? ctx->flow_s.records : ctx->press_s.records;
            }

            /* Checkpoint: newest valid slot. */
            bool have_ckpt = false;
            snprintf(ctx->path, sizeof(ctx->path), "%s/%s.ckpt", ctx->day_path, ctx->prefix);
            memset(&ctx->ck, 0, sizeof(ctx->ck));
            have_ckpt = ckpt_read_best(ctx->path, &ctx->ck);
            if (have_ckpt && start_epoch_ms <= 0)
                start_epoch_ms = ctx->ck.start_epoch_ms;

            /* Last resort: reconstruct the start from the session id so the
             * day bucketing stays correct instead of defaulting to epoch 0
             * and producing a 19691231 folder. */
            if (start_epoch_ms <= 0) {
                struct tm tm_id = {0};
                int y, mo, d, h, mi, sec;
                if (sscanf(ctx->prefix, "%4d%2d%2d_%2d%2d%2d",
                           &y, &mo, &d, &h, &mi, &sec) == 6) {
                    tm_id.tm_year = y - 1900; tm_id.tm_mon = mo - 1;
                    tm_id.tm_mday = d; tm_id.tm_hour = h;
                    tm_id.tm_min = mi; tm_id.tm_sec = sec;
                    tm_id.tm_isdst = -1;
                    time_t t_id = mktime(&tm_id);
                    if (t_id > 0) start_epoch_ms = (int64_t)t_id * 1000;
                }
                if (start_epoch_ms <= 0) {
                    ESP_LOGW(TAG, "skipping %s/%s — no valid header, no "
                             "checkpoint, unparseable id", ent->d_name, ctx->prefix);
                    continue;
                }
                ESP_LOGW(TAG, "recover: start time reconstructed from id for %s",
                         ctx->prefix);
            }

            /* End time, with provenance. */
            int64_t end_epoch_ms = 0;
            const char *end_source = "none";
            if (have_ckpt && ctx->ck.elapsed_us > 0) {
                end_epoch_ms = start_epoch_ms + ctx->ck.elapsed_us / 1000;
                end_source = "checkpoint";
                if (brp_records > ctx->ck.flow_count) {
                    /* Records exist beyond the checkpoint: recover them and
                     * extend the estimate by their duration rather than
                     * discarding the tail or pretending it was observed. */
                    uint32_t extra = brp_records - ctx->ck.flow_count;
                    end_epoch_ms += (int64_t)extra * 1000 / 25;
                    end_source = "checkpoint_extrapolated";
                    ESP_LOGW(TAG, "recover: %u records past checkpoint — "
                             "end extrapolated", (unsigned)extra);
                }
            } else if (brp_records > 0) {
                end_epoch_ms = start_epoch_ms + (int64_t)brp_records * 1000 / 25;
                end_source = "sample_estimate";
            }

            /* Drift: session-local first, persisted snapshot as fallback. */
            int64_t drift_ms = 0, drift_at = 0;
            const char *drift_source = "none";
            bool drift_usable = false;
            snprintf(ctx->path, sizeof(ctx->path), "%s/%s_events.snt", ctx->day_path, ctx->prefix);
            if (is_v4 && v4_drift_found) {
                drift_ms = v4_drift_ms;
                drift_at = v4_drift_at;
                drift_source = "session_events";
                drift_usable = true;
                ESP_LOGI(TAG, "recover: drift %lld ms from v4 session events",
                         (long long)drift_ms);
            } else if (!is_v4 && drift_from_events(ctx->path, &drift_ms, &drift_at)) {
                drift_source = "session_events";
                drift_usable = true;
                ESP_LOGI(TAG, "recover: drift %lld ms from session events",
                         (long long)drift_ms);
            } else {
                time_drift_snapshot_t snap;
                if (time_sync_get_drift_snapshot(&snap) && snap.available) {
                    drift_ms = snap.drift_ms;
                    drift_at = snap.measured_at_ms;
                    drift_source = snap.source;
                    drift_usable = true;
                    ESP_LOGW(TAG, "recover: drift %lld ms estimated from %s",
                             (long long)drift_ms, drift_source);
                }
            }

            /* Mark the day for automatic export BEFORE the manifest becomes
             * final.  If the order were reversed, a reset in between would
             * leave a session that recovery skips (final manifest) and that
             * nothing schedules for export — the silent loss this fixes. */
            pending_export_mark(ent->d_name);

            /* Write the manifest atomically. */
            snprintf(ctx->tmp, sizeof(ctx->tmp), "%s.tmp", ctx->json_path);
            FILE *f = fopen(ctx->tmp, "w");
            if (!f) {
                ESP_LOGE(TAG, "recover: cannot create %s", ctx->tmp);
                continue;
            }

            ctx->iso_start[0] = '\0';
            {
                time_t st = (time_t)(start_epoch_ms / 1000);
                struct tm tm;
                localtime_r(&st, &tm);
                strftime(ctx->iso_start, sizeof(ctx->iso_start), "%Y-%m-%dT%H:%M:%S", &tm);
            }

            fprintf(f, "{\"id\":\"%s\",\"state\":\"interrupted\","
                       "\"start_epoch_ms\":%lld",
                    ctx->prefix, (long long)start_epoch_ms);
            if (start_reason)
                fprintf(f, ",\"start_reason\":\"%s\",\"stop_reason\":\"interrupted\",\"recovered\":true",
                        start_reason);
            if (end_epoch_ms > 0)
                fprintf(f, ",\"end_epoch_ms\":%lld", (long long)end_epoch_ms);
            fprintf(f, ",\"end_source\":\"%s\"", end_source);
            fprintf(f, ",\"clock_drift_ms\":%lld,\"clock_drift_valid\":false",
                    (long long)drift_ms);
            fprintf(f, ",\"clock_drift_source\":\"%s\"", drift_source);
            fprintf(f, ",\"clock_drift_usable\":%s", drift_usable ? "true" : "false");
            if (drift_at > 0)
                fprintf(f, ",\"clock_drift_measured_at_ms\":%lld", (long long)drift_at);
            fprintf(f, ",\"brp_samples\":%u,\"brp_mm_samples\":%u,"
                       "\"sa2_samples\":%u,\"pld_samples\":%u",
                    (unsigned)brp_records, (unsigned)ctx->mm_s.records,
                    (unsigned)ctx->sa2_s.records, (unsigned)ctx->pld_s.records);
            if (is_v4)
                fprintf(f, ",\"fmt\":4,\"press_samples\":%u",
                        (unsigned)ctx->press_s.records);
            else if (is_v2)
                fprintf(f, ",\"fmt\":2,\"press_samples\":%u",
                        (unsigned)ctx->press_s.records);
            if (have_ckpt)
                fprintf(f, ",\"checkpoint_seq\":%u", (unsigned)ctx->ck.seq);
            if (ctx->iso_start[0])
                fprintf(f, ",\"start_iso\":\"%s\"", ctx->iso_start);
            if (s_device_addr[0])
                fprintf(f, ",\"as11_device\":\"%s\"", s_device_addr);
            if (s_client_id[0])
                fprintf(f, ",\"as11_client_id\":\"%s\"", s_client_id);
            fprintf(f, "}\n");

            bool ok = (fflush(f) == 0) && (fsync(fileno(f)) == 0);
            if (fclose(f) != 0) ok = false;
            if (ok) {
                unlink(ctx->json_path);
                ok = (rename(ctx->tmp, ctx->json_path) == 0);
            }
            if (!ok) {
                unlink(ctx->tmp);
                ESP_LOGE(TAG, "recover: failed to write %s", ctx->json_path);
                continue;
            }

            ESP_LOGI(TAG, "recovered %s: brp=%u end_source=%s drift=%s",
                     ctx->prefix, (unsigned)brp_records, end_source, drift_source);
            recovered++;
        }
        closedir(day_dir);
    }

    closedir(dir);
    free(ctx);

    if (recovered > 0) {
        ESP_LOGI(TAG, "recovered %d interrupted session(s)", recovered);
        ESP_LOGI(TAG, "their day(s) are queued for automatic export; the "
                 "rebuild runs once recording is idle");
    }
}
