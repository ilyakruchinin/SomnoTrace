/*
 * SomnoTrace - O2 Ring (Legacy/Gen1) BLE protocol codec and session
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 *
 * Clean-room Legacy BLE protocol for Wellue O2 Ring (Gen1) / ViaTom rings.
 * Protocol studied from published documentation; no third-party source
 * code copied.
 */

#include "oximeter.h"
#include "oximeter_internal.h"
#include "oximetry_live_guard.h"
#include "ox_link_stats.h"
#include "legacy_file_list.h"
#include "legacy_ppg_schedule.h"
#include "legacy_ppg_time.h"
#include "legacy_reply.h"
#include "oxyii_codec.h"
#include "sd_storage.h"
#include "as11_ble.h"
#include "psram_task.h"
#include "nvs_writer.h"
#include "oximetry_canonical.h"
#include "ppg_writer.h"
#include "snt4_gzip.h"
#include "time_sync.h"
#include "upload_sched.h"
#include "log_stream.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "nimble/nimble_port.h"
#include "host/ble_hs.h"
#include "host/util/util.h"

static const char *TAG = "ox_legacy";

/* ── Store forward declarations (oximeter_store.c) ─────────────────── */
void ox_store_ensure_dirs(void);
bool ox_store_load_paired(char *serial, size_t serial_sz,
                          char *firmware, size_t fw_sz,
                          char *name_prefix, size_t prefix_sz,
                          char *last_addr, size_t addr_sz,
                          char *driver, size_t driver_sz,
                          char *ble_name, size_t ble_name_sz);
void ox_store_save_paired(const char *serial, const char *firmware,
                          const char *name_prefix, const char *last_addr,
                          const char *driver, const char *ble_name);
void ox_store_delete_paired(void);
int  ox_store_index_check(const char *serial, const char *name);
int  ox_store_index_conversion_check(const char *serial, const char *name);
void ox_store_index_add(const char *serial, const char *name,
                        uint32_t bytes, bool finalised);
void ox_store_index_mark_converted(const char *serial, const char *name,
                                   bool converted, const char *error);
long ox_store_part_size(const char *name);
esp_err_t ox_store_part_append(const char *name, const uint8_t *data, size_t len);
bool ox_store_promote_vld3(const char *serial, const char *name);
bool ox_store_finalize_native(const char *serial, const char *name,
                              long declared_size);
void ox_store_part_remove(const char *name);

/* ── Legacy protocol constants ──────────────────────────────────────── */
#define LEGACY_REQ_LEAD     0xAA
#define LEGACY_RSP_LEAD     0x55
#define LEGACY_HEADER_LEN   7   /* sync | cmd | cmd^0xFF | block(2) | len(2) */
#define LEGACY_MAX_FRAME    2048
#define LEGACY_BLE_CHUNK    20  /* max bytes per BLE write */

/* Command codes */
#define CMD_FILE_OPEN       0x03
#define CMD_FILE_READ       0x04
#define CMD_FILE_CLOSE      0x05
#define CMD_INFO            0x14
#define CMD_PING            0x15
#define CMD_CONFIG          0x16
#define CMD_RT_PARAM        0x17
#define CMD_RT_WAVE         0x1B
#define CMD_PPG_RT          0x1C

#define LEGACY_ASK_MS               2000 /* longest wait for vitals or raw PPG */
#define LEGACY_FIRST_PING_MS        1000 /* the same for a ping, if none was ever answered */
#define LEGACY_NO_STATUS            0xFF /* in s_resp_status: no answer yet */
#define LEGACY_LIVE_OFF_FINGER_DEBOUNCE 12
#define LEGACY_LIVE_RESUME_WINDOW_MS    (30 * 60 * 1000)
#define LEGACY_LIVE_MIN_FREE_BYTES      (10ULL * 1024ULL * 1024ULL)
#define LEGACY_LIVE_ACTIVE_MARKER       SD_PPG_DIR "/.active_legacy.json"

/* VLD3 file format constants */
#define VLD3_HEADER_LEN     40
#define VLD3_RECORD_LEN     5
#define VLD3_NO_FINGER      0xFF

/* Legacy GATT UUIDs (128-bit, stored little-endian for NimBLE).
 * Service:  14839ac4-7d7e-415c-9a42-167340cf2339
 * Write:    8b00ace7-eb0b-49b0-bbe9-9aee0a26e1a3
 * Notify:   0734594a-a8e7-4b1a-a6b1-cd5243059a57 */
static const ble_uuid128_t LEGACY_SVC_UUID =
    BLE_UUID128_INIT(0x39, 0x23, 0xcf, 0x40, 0x73, 0x16, 0x42, 0x9a,
                     0x5c, 0x41, 0x7e, 0x7d, 0xc4, 0x9a, 0x83, 0x14);
static const ble_uuid128_t LEGACY_WRITE_UUID =
    BLE_UUID128_INIT(0xa3, 0xe1, 0x26, 0x0a, 0xee, 0x9a, 0xe9, 0xbb,
                     0xb0, 0x49, 0x0b, 0xeb, 0xe7, 0xac, 0x00, 0x8b);
static const ble_uuid128_t LEGACY_NOTIFY_UUID =
    BLE_UUID128_INIT(0x57, 0x9a, 0x05, 0x43, 0x52, 0xcd, 0xb1, 0xa6,
                     0x1a, 0x4b, 0xe7, 0xa8, 0x4a, 0x59, 0x34, 0x07);

/* ── CRC8 (poly=0x07, init=0) — same as OxyII ──────────────────────── */
static uint8_t legacy_crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 0x80) crc = (crc << 1) ^ 0x07;
            else            crc <<= 1;
        }
    }
    return crc;
}

/* ── Frame codec ───────────────────────────────────────────────────── */
/* Encode a Legacy request frame into buf.  Returns total frame length.
 * Request: 0xAA | cmd | cmd^0xFF | block(LE16) | len(LE16) | data | crc8 */
static int legacy_encode(uint8_t *buf, int bufsz, uint8_t cmd,
                         uint16_t block,
                         const uint8_t *payload, int payload_len)
{
    int total = LEGACY_HEADER_LEN + payload_len + 1;
    if (total > bufsz) return -1;

    buf[0] = LEGACY_REQ_LEAD;
    buf[1] = cmd;
    buf[2] = cmd ^ 0xFF;
    buf[3] = block & 0xFF;
    buf[4] = (block >> 8) & 0xFF;
    buf[5] = payload_len & 0xFF;
    buf[6] = (payload_len >> 8) & 0xFF;
    if (payload && payload_len > 0)
        memcpy(buf + 7, payload, payload_len);
    buf[total - 1] = legacy_crc8(buf, total - 1);
    return total;
}

/* Try to decode a Legacy response frame from buf.
 * Response: 0x55 | status | status^0xFF | block(LE16) | len(LE16) | data | crc8
 * Returns total frame length on success, -1 if incomplete, -2 if invalid. */
static int legacy_try_decode(const uint8_t *buf, int len,
                              uint8_t *status, uint16_t *block,
                              uint8_t *payload, int *payload_len,
                              int payload_cap)
{
    if (len < LEGACY_HEADER_LEN) return -1;
    if (buf[0] != LEGACY_RSP_LEAD) return -2;
    if ((uint8_t)(buf[1] ^ 0xFF) != buf[2]) return -2;

    int plen = buf[5] | (buf[6] << 8);
    int total = LEGACY_HEADER_LEN + plen + 1;
    if (len < total) return -1;

    if (legacy_crc8(buf, total - 1) != buf[total - 1]) return -2;

    if (status) *status = buf[1];
    if (block)  *block = buf[3] | (buf[4] << 8);
    if (payload && payload_cap > 0) {
        int n = plen < payload_cap ? plen : payload_cap;
        memcpy(payload, buf + 7, n);
    }
    if (payload_len) *payload_len = plen;
    return total;
}

/* ── Module state ──────────────────────────────────────────────────── */
#define OX_SCAN_MAX 16

struct ox_scan_result {
    ble_addr_t addr;
    char name[32];
    int rssi;
};

/* Argument passed to pair_task (must be freed by the task). */
struct pair_arg {
    char addr_str[24];
    char ble_name[40];
};

static SemaphoreHandle_t s_state_mtx;
static SemaphoreHandle_t s_ops_mtx;
static SemaphoreHandle_t s_op_sem;
static SemaphoreHandle_t s_conn_sem;
static SemaphoreHandle_t s_resp_sem;
static SemaphoreHandle_t s_scan_done;
static volatile int s_op_status;
static volatile int s_conn_status;
static bool s_initialized;

static char s_status[24] = OX_STATUS_IDLE;
static char s_error[128];

static char s_serial[32];
static char s_firmware[16];
static char s_name_prefix[16];
static char s_ble_name[40];      /* BLE advertised name or constructed display name */
static char s_paired_addr[18];
static bool s_paired = false;
static bool s_presence_served = false;
static bool s_synced_this_idle = false;
static bool s_ring_present = false;
static TickType_t s_served_at;
static int s_pull_fail_count = 0;   /* consecutive failed pulls in this presence */
static int s_connect_fail_count = 0; /* consecutive connect failures in this presence */
static int s_absent_scans = 0;       /* consecutive missed scans before declaring ring gone */
#define OX_PULL_MAX_FAST_RETRIES 3  /* quick retries before applying curfew */
#define OX_CONNECT_MAX_RETRIES 3   /* connect failures before cooldown curfew */

/* BLE connection state */
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_connect_event_handle = BLE_HS_CONN_HANDLE_NONE; /* saved in CONNECT event before DISCONNECT can overwrite */
static volatile bool s_connecting = false;
static volatile ox_probe_mode_t s_probe_mode = OX_PROBE_PERSISTENT;
static uint16_t s_write_handle;
static uint8_t s_write_props;
static bool s_force_write_no_rsp = false;
static uint16_t s_notify_handle;
static uint16_t s_cccd_handle;
static uint16_t s_svc_start, s_svc_end;
static volatile uint32_t s_rx_notify_pkts = 0;
static volatile int64_t s_rx_first_us = 0;   /* when the first of them came */
static volatile uint32_t s_rx_notify_bytes = 0;
static uint8_t s_rx_first_bytes[8];

/* Scan state */
static struct ox_scan_result *s_scan;
static int s_scan_count;

/* Notification accumulation & TX buffers — PSRAM-allocated at init */
static uint8_t *s_resp_buf;
static int s_resp_len;
static uint8_t s_resp_status;
/* Lost and late data of the live stream, for the log only. */
static EXT_RAM_BSS_ATTR ox_link_stats_t s_link;
static EXT_RAM_BSS_ATTR legacy_use_t s_use, s_use_rec;   /* this minute, this recording */
static legacy_result_t s_last_req;
static EXT_RAM_BSS_ATTR legacy_match_t s_match;
static uint16_t s_resp_block;
static uint8_t *s_resp_payload;
static int s_resp_payload_len;
static uint8_t *s_tx_frame_buf;

/* ── Helpers ───────────────────────────────────────────────────────── */
static void set_state(const char *st)
{
    xSemaphoreTake(s_state_mtx, portMAX_DELAY);
    strlcpy(s_status, st, sizeof(s_status));
    xSemaphoreGive(s_state_mtx);
    log_stream_request_ox_push();
}

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(s_state_mtx, portMAX_DELAY);
    vsnprintf(s_error, sizeof(s_error), fmt, ap);
    strlcpy(s_status, OX_STATUS_ERROR, sizeof(s_status));
    xSemaphoreGive(s_state_mtx);
    va_end(ap);
}

static void clear_op_sem(void)
{
    while (xSemaphoreTake(s_op_sem, 0) == pdTRUE) { }
}

static int wait_op(int timeout_ms)
{
    if (xSemaphoreTake(s_op_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
        return BLE_HS_ETIMEOUT;
    return s_op_status;
}

/* Check if raw BLE advertisement data contains the Gen1 Legacy service UUID
 * 14839ac4-7d7e-415c-9a42-167340cf2339.
 * In BLE AD data, 128-bit service UUIDs are stored as 16-byte LE sequences
 * under AD type 0x06 (incomplete) or 0x07 (complete). */
static const uint8_t LEGACY_SVC_UUID_LE[16] = {
    0xc4, 0x9a, 0x83, 0x14, 0x7e, 0x7d, 0x5c, 0x41,
    0x42, 0x9a, 0x73, 0x16, 0xcf, 0x40, 0x23, 0x39
};

static bool adv_has_legacy_service_uuid(const uint8_t *raw, int raw_len)
{
    for (int off = 0; off + 1 < raw_len; ) {
        uint8_t ad_len = raw[off];
        if (ad_len == 0 || off + 1 + ad_len > raw_len) break;
        uint8_t ad_type = raw[off + 1];
        const uint8_t *ad_data = raw + off + 2;
        int ad_data_len = ad_len - 1;

        if ((ad_type == 0x06 || ad_type == 0x07) && ad_data_len >= 16) {
            for (int i = 0; i + 16 <= ad_data_len; i += 16) {
                if (memcmp(ad_data + i, LEGACY_SVC_UUID_LE, 16) == 0)
                    return true;
            }
        }
        off += 1 + ad_len;
    }
    return false;
}

static bool name_is_legacy(const char *name)
{
    if (!name || !name[0]) return false;
    char up[32];
    int i;
    for (i = 0; i < 31 && name[i]; i++)
        up[i] = toupper((unsigned char)name[i]);
    up[i] = '\0';

    /* Explicitly exclude Gen2 OxyII names */
    if (strncmp(up, "S8-AW", 5) == 0 ||
        strncmp(up, "SHQO2PRO", 8) == 0 ||
        strncmp(up, "T8520", 5) == 0)
        return false;

    if (strstr(up, "O2") != NULL ||
        strstr(up, "OXYFIT") != NULL ||
        strstr(up, "OXYLINK") != NULL ||
        strstr(up, "CMRING") != NULL ||
        strstr(up, "KIDSO2") != NULL ||
        strstr(up, "CHECKME") != NULL ||
        strstr(up, "SLEEPU") != NULL)
        return true;

    return false;
}

static void addr_to_str(const ble_addr_t *a, char *out, size_t outsz)
{
    snprintf(out, outsz, "%02x:%02x:%02x:%02x:%02x:%02x",
             a->val[5], a->val[4], a->val[3], a->val[2], a->val[1], a->val[0]);
}

static bool parse_addr(const char *str, ble_addr_t *out)
{
    unsigned int v[6];
    int n = sscanf(str, "%x:%x:%x:%x:%x:%x",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    if (n != 6) return false;
    out->val[5] = v[0]; out->val[4] = v[1]; out->val[3] = v[2];
    out->val[2] = v[3]; out->val[1] = v[4]; out->val[0] = v[5];
    out->type = (v[0] & 0xC0) == 0xC0 ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    return true;
}

/* Find the scan result matching the paired ring (by MAC, saved BLE name,
 * or 4-digit serial suffix).  Returns the index, or -1 if not found. */
static int find_paired_in_scan(void)
{
    char addr_strs[OX_SCAN_MAX][18];
    ox_scan_cand_t cands[OX_SCAN_MAX];
    int n = s_scan_count < OX_SCAN_MAX ? s_scan_count : OX_SCAN_MAX;
    for (int i = 0; i < n; i++) {
        addr_to_str(&s_scan[i].addr, addr_strs[i], sizeof(addr_strs[i]));
        cands[i].addr = addr_strs[i];
        cands[i].name = s_scan[i].name;
    }
    return ox_find_paired_scan_idx(cands, n,
                                   s_paired_addr, s_ble_name, s_serial);
}

/* ── GAP event handler ─────────────────────────────────────────────── */
static int gap_event(struct ble_gap_event *event, void *arg);

static void handle_notify_rx(const uint8_t *data, int len)
{
    uint32_t prev_bytes = s_rx_notify_bytes;
    for (int i = 0; i < len && prev_bytes + (uint32_t)i < sizeof(s_rx_first_bytes); i++) {
        s_rx_first_bytes[prev_bytes + (uint32_t)i] = data[i];
    }
    if (s_rx_notify_pkts == 0) s_rx_first_us = esp_timer_get_time();
    s_rx_notify_pkts++;
    s_rx_notify_bytes = prev_bytes + (uint32_t)len;

    if (s_resp_len + len > LEGACY_MAX_FRAME) {
        ESP_LOGW(TAG, "notify overflow: resp_len=%d + %d > %d",
                 s_resp_len, len, LEGACY_MAX_FRAME);
        s_link.now.overflow++;
        s_resp_len = 0;
    }
    memcpy(s_resp_buf + s_resp_len, data, len);
    s_resp_len += len;

    /* Try to decode as many complete frames as are in the buffer. */
    while (s_resp_len > 0) {
        uint8_t status;
        uint16_t block;
        int plen;
        int rc = legacy_try_decode(s_resp_buf, s_resp_len, &status, &block,
                                   s_resp_payload, &plen, LEGACY_MAX_FRAME);
        if (rc > 0) {
            s_resp_status = status;
            s_resp_block = block;
            s_resp_payload_len = plen;
            /* Shift leftover bytes to front */
            int remaining = s_resp_len - rc;
            if (remaining > 0)
                memmove(s_resp_buf, s_resp_buf + rc, remaining);
            s_resp_len = remaining;
            xSemaphoreGive(s_resp_sem);
            return;
        }
        if (rc == -1) {
            /* Incomplete frame — wait for more data */
            return;
        }
        /* rc == -2: invalid frame — skip to next 0x55 lead byte */
        s_link.now.bad_frames++;
        int skip = 1;
        while (skip < s_resp_len && s_resp_buf[skip] != 0x55)
            skip++;
        ESP_LOGD(TAG, "notify decode error, skipping %d byte(s) to resync", skip);
        int remaining = s_resp_len - skip;
        if (remaining > 0)
            memmove(s_resp_buf, s_resp_buf + skip, remaining);
        s_resp_len = remaining;
    }
}

/* Decode HCI disconnect reason to a human-readable string for logging.
 * NimBLE wraps HCI error codes with BLE_HS_EHCI (0x200), so we mask. */
static const char *hci_err_str(int reason)
{
    switch (reason & 0xFF) {
    case 0x08: return "Conn Already Exists";
    case 0x13: return "Remote User Terminated";
    case 0x16: return "Terminated by Local Host";
    case 0x22: return "LMP Response Timeout";
    case 0x28: return "Instant Passed";
    case 0x3B: return "Unacceptable Connection Parameters";
    case 0x44: return "Conn Fail to Be Established";
    default:   return "Unknown";
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        char addr_str[18];
        addr_to_str(&event->disc.addr, addr_str, sizeof(addr_str));

        struct ble_hs_adv_fields f;
        char name[32] = {0};
        const uint8_t *raw = event->disc.data;
        int raw_len = event->disc.length_data;

        memset(&f, 0, sizeof(f));
        if (ble_hs_adv_parse_fields(&f, raw, raw_len) != 0) {
            for (int off = 0; off + 1 < raw_len; ) {
                uint8_t ad_len = raw[off];
                if (ad_len == 0 || off + 1 + ad_len > raw_len) break;
                uint8_t ad_type = raw[off + 1];
                const uint8_t *ad_data = raw + off + 2;
                int ad_data_len = ad_len - 1;
                if (ad_type == 0x09 || ad_type == 0x08) {
                    int nl = ad_data_len < 31 ? ad_data_len : 31;
                    memcpy(name, ad_data, nl);
                    name[nl] = '\0';
                } else if (ad_type == 0xFF && ad_data_len >= 2) {
                    f.mfg_data = ad_data;
                    f.mfg_data_len = ad_data_len;
                }
                off += 1 + ad_len;
            }
        } else {
            if (f.name && f.name_len > 0) {
                int nl = f.name_len < 31 ? f.name_len : 31;
                memcpy(name, f.name, nl);
                name[nl] = '\0';
            }
        }

        uint16_t cid = 0;
        if (f.mfg_data && f.mfg_data_len >= 2)
            cid = f.mfg_data[0] | (f.mfg_data[1] << 8);

        bool has_uuid = adv_has_legacy_service_uuid(raw, raw_len);
        bool paired_match = (s_paired && s_paired_addr[0] != '\0' &&
                             strcmp(addr_str, s_paired_addr) == 0);
        bool name_match = name_is_legacy(name);

        /* Exclude Gen2 OxyII sync advertisements (0xF34E) unless this is our
         * paired Gen1 MAC or a known Gen1 name (e.g. Oxyfit advertises
         * mfg 0xF34E with name "Oxyfit XXXX" and no service UUID). */
        if (cid == 0xF34E && !paired_match && !name_match)
            return 0;

        /* Match Gen1 rings using multi-criteria matching:
         * 1. 128-bit Legacy Service UUID in advertisement data (14839ac4-...)
         * 2. Known paired MAC address match (resilient across name/UUID variations)
         * 3. Gen1 device name pattern (with Gen2 name/mfg exclusions) */
        bool is_legacy = has_uuid || paired_match || name_match;
        if (!is_legacy) return 0;
        if (name[0] == '\0')
            strlcpy(name, "O2Ring", sizeof(name));

        /* Dedupe by address */
        for (int i = 0; i < s_scan_count; i++) {
            if (memcmp(&s_scan[i].addr, &event->disc.addr,
                       sizeof(ble_addr_t)) == 0) {
                s_scan[i].rssi = event->disc.rssi;
                if (name[0])
                    strlcpy(s_scan[i].name, name, sizeof(s_scan[i].name));
                return 0;
            }
        }
        if (s_scan_count < OX_SCAN_MAX) {
            s_scan[s_scan_count].addr = event->disc.addr;
            strlcpy(s_scan[s_scan_count].name, name,
                    sizeof(s_scan[s_scan_count].name));
            s_scan[s_scan_count].rssi = event->disc.rssi;
            s_scan_count++;
            ESP_LOGD(TAG, "scan: '%s' rssi=%d addr=%s",
                     name, event->disc.rssi, addr_str);
        }
        return 0;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        xSemaphoreGive(s_scan_done);
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        if (!s_connecting) {
            /* Late connection completion after do_connect_and_discover()
             * already timed out (#302).  Terminate immediately so the
             * connection slot in NimBLE is not leaked. */
            if (event->connect.status == 0 &&
                event->connect.conn_handle != BLE_HS_CONN_HANDLE_NONE) {
                ESP_LOGW(TAG, "late connect after timeout (handle=%d) — terminating",
                         event->connect.conn_handle);
                ble_gap_terminate(event->connect.conn_handle,
                                  BLE_ERR_REM_USER_CONN_TERM);
            }
            return 0;
        }
        s_connect_event_handle = event->connect.conn_handle;
        s_conn_handle = event->connect.conn_handle;
        s_conn_status = event->connect.status;
        ESP_LOGD(TAG, "gap CONNECT: handle=%d status=%d",
                 event->connect.conn_handle, event->connect.status);
        xSemaphoreGive(s_conn_sem);
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected (reason=%d / 0x%02X %s)",
                 event->disconnect.reason,
                 event->disconnect.reason & 0xFF,
                 hci_err_str(event->disconnect.reason));
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        xSemaphoreGive(s_resp_sem);
        xSemaphoreGive(s_conn_sem);
        return 0;

    case BLE_GAP_EVENT_L2CAP_UPDATE_REQ:
        ESP_LOGD(TAG, "accepting L2CAP connection parameter update request");
        return 0;  /* 0 = accept */

    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
            ESP_LOGI(TAG, "conn params updated: itvl=%d (%.1fms) latency=%d timeout=%d (%dms)",
                     desc.conn_itvl, desc.conn_itvl * 1.25f,
                     desc.conn_latency,
                     desc.supervision_timeout, desc.supervision_timeout * 10);
        }
        return 0;
    }

    case BLE_GAP_EVENT_NOTIFY_RX: {
        if (event->notify_rx.conn_handle != s_conn_handle)
            return 0;
        int len = OS_MBUF_PKTLEN(event->notify_rx.om);
        if (len <= 0) return 0;
        uint8_t *data = malloc(len);
        if (!data) {
            s_link.now.no_mem++;
            return 0;
        }
        os_mbuf_copydata(event->notify_rx.om, 0, len, data);
        handle_notify_rx(data, len);
        free(data);
        return 0;
    }
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU: %d", event->mtu.value);
        return 0;
    default:
        return 0;
    }
}

/* ── GATT discovery callbacks ──────────────────────────────────────── */
static int on_mtu(uint16_t conn, const struct ble_gatt_error *err,
                  uint16_t mtu, void *arg)
{
    (void)conn; (void)mtu; (void)arg;
    s_op_status = err ? err->status : 0;
    xSemaphoreGive(s_op_sem);
    return 0;
}

static int on_disc_svc(uint16_t conn, const struct ble_gatt_error *err,
                       const struct ble_gatt_svc *svc, void *arg)
{
    (void)conn; (void)arg;
    if (err && err->status == 0 && svc) {
        s_svc_start = svc->start_handle;
        s_svc_end = svc->end_handle;
    }
    if (err && (err->status == BLE_HS_EDONE || err->status != 0)) {
        s_op_status = (err->status == BLE_HS_EDONE) ? 0 : err->status;
        xSemaphoreGive(s_op_sem);
    }
    return 0;
}

static int on_disc_chr(uint16_t conn, const struct ble_gatt_error *err,
                       const struct ble_gatt_chr *chr, void *arg)
{
    (void)conn; (void)arg;
    if (err && err->status == 0 && chr) {
        if (ble_uuid_cmp(&chr->uuid.u, &LEGACY_WRITE_UUID.u) == 0) {
            s_write_handle = chr->val_handle;
            s_write_props = chr->properties;
        } else if (ble_uuid_cmp(&chr->uuid.u, &LEGACY_NOTIFY_UUID.u) == 0) {
            s_notify_handle = chr->val_handle;
        }
    }
    if (err && (err->status == BLE_HS_EDONE || err->status != 0)) {
        s_op_status = (err->status == BLE_HS_EDONE) ? 0 : err->status;
        xSemaphoreGive(s_op_sem);
    }
    return 0;
}

static int on_disc_dsc(uint16_t conn, const struct ble_gatt_error *err,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc,
                       void *arg)
{
    (void)conn; (void)chr_val_handle; (void)arg;
    if (err && err->status == 0 && dsc) {
        const ble_uuid16_t cccd = BLE_UUID16_INIT(0x2902);
        if (ble_uuid_cmp(&dsc->uuid.u, &cccd.u) == 0 && s_cccd_handle == 0)
            s_cccd_handle = dsc->handle;
    }
    if (err && (err->status == BLE_HS_EDONE || err->status != 0)) {
        s_op_status = (err->status == BLE_HS_EDONE) ? 0 : err->status;
        xSemaphoreGive(s_op_sem);
    }
    return 0;
}

static int on_write_done(uint16_t conn, const struct ble_gatt_error *err,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    s_op_status = err ? err->status : 0;
    xSemaphoreGive(s_op_sem);
    return 0;
}

/* ── Connect and discover GATT services ────────────────────────────── */
static void do_disconnect(void)
{
    if (ble_gap_conn_active()) {
        ble_gap_conn_cancel();
        xSemaphoreTake(s_conn_sem, pdMS_TO_TICKS(1000));
    }
    uint16_t h = s_conn_handle;
    if (h == BLE_HS_CONN_HANDLE_NONE)
        h = s_connect_event_handle;
    if (h != BLE_HS_CONN_HANDLE_NONE) {
        if (ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM) == 0)
            xSemaphoreTake(s_conn_sem, pdMS_TO_TICKS(3000));
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_connect_event_handle = BLE_HS_CONN_HANDLE_NONE;
    }
}

static esp_err_t do_connect_and_discover(ble_addr_t *target)
{
    /* Ensure any leftover connection or in-flight connect procedure from a
     * previous attempt is torn down before clearing s_conn_handle (#302). */
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE ||
        s_connect_event_handle != BLE_HS_CONN_HANDLE_NONE ||
        ble_gap_conn_active()) {
        do_disconnect();
    }

    s_write_handle = s_notify_handle = s_cccd_handle = 0;
    s_write_props = 0;
    s_svc_start = s_svc_end = 0;
    s_resp_len = 0;

    /* Drain any stale s_conn_sem token left by a previous remote
     * disconnect.  Without this, xSemaphoreTake below returns
     * immediately on the stale token and we proceed with a dead
     * handle (BLE_HS_CONN_HANDLE_NONE), causing every subsequent
     * GATT operation to fail with "Legacy service not found". */
    while (xSemaphoreTake(s_conn_sem, 0) == pdTRUE) { }
    s_conn_status = -1;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_connect_event_handle = BLE_HS_CONN_HANDLE_NONE;

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(target->type, &own_addr_type);
    if (rc != 0) {
        set_error("addr infer failed: %d", rc);
        return ESP_FAIL;
    }
    clear_op_sem();
    s_connecting = true;
    const struct ble_gap_conn_params *cparams = NULL;
    struct ble_gap_conn_params fast_cp;
    if (s_probe_mode == OX_PROBE_LIVE_PPG) {
        fast_cp = (struct ble_gap_conn_params){
            .scan_itvl = 0x0010,
            .scan_window = 0x0010,
            .itvl_min = 12,  /* 15.0 ms */
            .itvl_max = 16,  /* 20.0 ms */
            .latency = 0,
            .supervision_timeout = 400, /* 4000 ms */
            .min_ce_len = 0,
            .max_ce_len = 0,
        };
        cparams = &fast_cp;
    }
    rc = ble_gap_connect(own_addr_type, target,
                         15000, cparams, gap_event, NULL);
    if (rc != 0) {
        s_connecting = false;
        set_error("connect start failed: %d", rc);
        return ESP_FAIL;
    }
    if (xSemaphoreTake(s_conn_sem, pdMS_TO_TICKS(16000)) != pdTRUE) {
        s_connecting = false;
        ble_gap_conn_cancel();
        /* Wait briefly for cancel/connect completion and clean up if the
         * link established just as the timeout fired (#302). */
        xSemaphoreTake(s_conn_sem, pdMS_TO_TICKS(1000));
        do_disconnect();
        set_error("connect timeout");
        return ESP_FAIL;
    }
    s_connecting = false;
    if (s_conn_status != 0 || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        /* Race: the ring connected and immediately disconnected (e.g.
         * 0x3B "Unacceptable Connection Parameters") before we woke up.
         * s_conn_handle was overwritten to NONE by the DISCONNECT event.
         * Terminate the orphaned connection using the handle saved in
         * the CONNECT event, so it doesn't linger for ~98s until the
         * ring's internal timeout fires. */
        if (s_conn_status == 0 && s_connect_event_handle != BLE_HS_CONN_HANDLE_NONE) {
            ESP_LOGW(TAG, "connect/disconnect race — terminating orphaned handle=%d",
                     s_connect_event_handle);
            ble_gap_terminate(s_connect_event_handle, BLE_ERR_REM_USER_CONN_TERM);
            xSemaphoreTake(s_conn_sem, pdMS_TO_TICKS(2000));
        }
        set_error("connect failed: status=%d handle=%d",
                  s_conn_status, s_conn_handle);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "connected, handle=%d", s_conn_handle);

    /* Log negotiated connection parameters for diagnostics. */
    struct ble_gap_conn_desc cdesc;
    if (ble_gap_conn_find(s_conn_handle, &cdesc) == 0) {
        ESP_LOGI(TAG, "conn params: itvl=%d (%.1fms) latency=%d timeout=%d (%dms)",
                 cdesc.conn_itvl, cdesc.conn_itvl * 1.25f,
                 cdesc.conn_latency,
                 cdesc.supervision_timeout, cdesc.supervision_timeout * 10);
    }

    /* Best-effort MTU exchange (Checkme O2 Max sends large INFO replies;
     * older Gen1 rings may decline while keeping 20-byte writes safe). */
    clear_op_sem();
    if (ble_gattc_exchange_mtu(s_conn_handle, on_mtu, NULL) == 0) {
        (void)wait_op(1500);
    }
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        set_error("disconnected during MTU exchange");
        return ESP_FAIL;
    }

    /* Discover Legacy service by UUID */
    clear_op_sem();
    rc = ble_gattc_disc_svc_by_uuid(s_conn_handle, &LEGACY_SVC_UUID.u,
                                     on_disc_svc, NULL);
    if (rc != 0 || wait_op(10000) != 0) {
        set_error("Legacy service not found"); return ESP_FAIL;
    }
    if (s_svc_start == 0) { set_error("service range empty"); return ESP_FAIL; }
    ESP_LOGI(TAG, "service: 0x%04x-0x%04x", s_svc_start, s_svc_end);

    /* Discover characteristics */
    clear_op_sem();
    rc = ble_gattc_disc_all_chrs(s_conn_handle, s_svc_start, s_svc_end,
                                 on_disc_chr, NULL);
    if (rc != 0 || wait_op(10000) != 0) {
        set_error("characteristic discovery failed"); return ESP_FAIL;
    }
    if (s_write_handle == 0 || s_notify_handle == 0) {
        set_error("write/notify char not found"); return ESP_FAIL;
    }
    ESP_LOGI(TAG, "write=%d (props=0x%02x) notify=%d",
             s_write_handle, s_write_props, s_notify_handle);

    /* Discover CCCD for notify characteristic */
    clear_op_sem();
    rc = ble_gattc_disc_all_dscs(s_conn_handle, s_notify_handle, s_svc_end,
                                 on_disc_dsc, NULL);
    if (rc != 0 || wait_op(10000) != 0) {
        set_error("CCCD discovery failed"); return ESP_FAIL;
    }
    if (s_cccd_handle == 0) { set_error("CCCD not found"); return ESP_FAIL; }

    /* Enable notifications */
    uint8_t cccd_val[2] = { 0x01, 0x00 };
    clear_op_sem();
    rc = ble_gattc_write_flat(s_conn_handle, s_cccd_handle,
                              cccd_val, 2, on_write_done, NULL);
    if (rc != 0 || wait_op(5000) != 0) {
        set_error("enable notify failed"); return ESP_FAIL;
    }
    ESP_LOGI(TAG, "notifications enabled (cccd=%d)", s_cccd_handle);
    /* Give slower peripherals (e.g. Checkme O2 Max) a short settle window
     * after enabling CCCD before dispatching the first command. */
    vTaskDelay(pdMS_TO_TICKS(500));
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        set_error("disconnected after enable notify");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void log_response_timeout(uint8_t cmd, bool use_no_rsp)
{
    uint32_t pkts = s_rx_notify_pkts;
    uint32_t bytes = s_rx_notify_bytes;
    if (bytes == 0) {
        ESP_LOGE(TAG, "response timeout cmd=0x%02x (props=0x%02x no_rsp=%d rx=0 bytes)",
                 cmd, s_write_props, use_no_rsp ? 1 : 0);
        return;
    }
    char head[3 * sizeof(s_rx_first_bytes) + 1];
    size_t n = bytes < sizeof(s_rx_first_bytes) ? bytes : sizeof(s_rx_first_bytes);
    size_t pos = 0;
    for (size_t i = 0; i < n && pos + 3 < sizeof(head); i++) {
        pos += (size_t)snprintf(head + pos, sizeof(head) - pos,
                                i ? " %02x" : "%02x", s_rx_first_bytes[i]);
    }
    head[pos] = '\0';
    ESP_LOGE(TAG, "response timeout cmd=0x%02x (props=0x%02x no_rsp=%d rx=%lu pkts/%lu bytes head=%s)",
             cmd, s_write_props, use_no_rsp ? 1 : 0,
             (unsigned long)pkts, (unsigned long)bytes, head);
}

/* ── Protocol request/response ─────────────────────────────────────── */
/* Send a Legacy request and optionally wait for a response.
 * Uses write-with-response by default when WRITE is advertised, falling back
 * to write-without-response when only WRITE_NO_RSP is advertised or after
 * an initial CMD_INFO timeout fallback. Frames > 20 bytes are split. */
static esp_err_t legacy_request_once(uint8_t cmd, uint16_t block,
                                 const uint8_t *payload, int plen,
                                 bool expect_reply, int timeout_ms)
{
    if (!s_tx_frame_buf) return ESP_ERR_NO_MEM;
    int flen = legacy_encode(s_tx_frame_buf, LEGACY_MAX_FRAME, cmd, block,
                              payload, plen);
    if (flen < 0) return ESP_FAIL;

    if (expect_reply) {
        while (xSemaphoreTake(s_resp_sem, 0) == pdTRUE) { s_link.now.req_stray++; }
        if (s_resp_len > 0) s_link.now.bad_frames++;   /* an answer that never got complete */
        s_resp_len = 0;
        s_rx_notify_pkts = 0;
        s_rx_notify_bytes = 0;
        memset(s_rx_first_bytes, 0, sizeof(s_rx_first_bytes));
    }

    bool can_no_rsp = (s_write_props & BLE_GATT_CHR_PROP_WRITE_NO_RSP) != 0u;
    bool can_write  = (s_write_props & BLE_GATT_CHR_PROP_WRITE) != 0u;
    bool use_no_rsp = can_no_rsp && (!can_write || s_force_write_no_rsp);
    int offset = 0;
    while (offset < flen) {
        int chunk = flen - offset;
        if (chunk > LEGACY_BLE_CHUNK) chunk = LEGACY_BLE_CHUNK;

        if (use_no_rsp) {
            int rc = ble_gattc_write_no_rsp_flat(s_conn_handle, s_write_handle,
                                                  s_tx_frame_buf + offset, chunk);
            if (rc != 0) {
                ESP_LOGE(TAG, "write_no_rsp failed cmd=0x%02x offset=%d rc=%d",
                         cmd, offset, rc);
                return ESP_FAIL;
            }
        } else {
            clear_op_sem();
            int rc = ble_gattc_write_flat(s_conn_handle, s_write_handle,
                                           s_tx_frame_buf + offset, chunk,
                                           on_write_done, NULL);
            if (rc != 0) {
                ESP_LOGE(TAG, "write failed cmd=0x%02x offset=%d rc=%d",
                         cmd, offset, rc);
                return ESP_FAIL;
            }
            if (wait_op(5000) != 0) {
                ESP_LOGE(TAG, "write timeout cmd=0x%02x offset=%d", cmd, offset);
                return ESP_FAIL;
            }
        }
        offset += chunk;
    }

    if (!expect_reply) return ESP_OK;

    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (true) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            log_response_timeout(cmd, use_no_rsp);
            return ESP_ERR_TIMEOUT;
        }
        if (xSemaphoreTake(s_resp_sem, deadline - now) != pdTRUE) {
            log_response_timeout(cmd, use_no_rsp);
            return ESP_ERR_TIMEOUT;
        }
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE)
            return ESP_FAIL;
        /* Legacy protocol: any response with status 0 is accepted.
         * The status byte indicates success (0) or failure. */
        if (s_resp_status == 0)
            return ESP_OK;
        ESP_LOGW(TAG, "response status=%d for cmd=0x%02x", s_resp_status, cmd);
        return ESP_FAIL;
    }
}

static esp_err_t legacy_request(uint8_t cmd, uint16_t block,
                                 const uint8_t *payload, int plen,
                                 bool expect_reply, int timeout_ms)
{
    esp_err_t rc = legacy_request_once(cmd, block, payload, plen, expect_reply, timeout_ms);
    s_link.now.req++;
    if (rc == ESP_ERR_TIMEOUT) s_link.now.req_timeout++;
    else if (rc != ESP_OK) s_link.now.req_fail++;
    return rc;
}

/* ── CMD_INFO: get device info as JSON ─────────────────────────────── */
static esp_err_t legacy_get_info(char *serial, size_t serial_sz,
                                  char *firmware, size_t fw_sz,
                                  char *file_list, size_t file_list_sz,
                                  char *current_time, size_t current_time_sz,
                                  bool *file_list_truncated)
{
    esp_err_t err = legacy_request(CMD_INFO, 0, NULL, 0, true, 5000);
    if (err == ESP_ERR_TIMEOUT && s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        if ((s_write_props & BLE_GATT_CHR_PROP_WRITE) != 0u &&
            (s_write_props & BLE_GATT_CHR_PROP_WRITE_NO_RSP) != 0u &&
            !s_force_write_no_rsp) {
            s_force_write_no_rsp = true;
            ESP_LOGW(TAG, "CMD_INFO timed out with WRITE_REQ — retrying with WRITE_NO_RSP");
        } else {
            ESP_LOGW(TAG, "CMD_INFO timed out — retrying once");
        }
        err = legacy_request(CMD_INFO, 0, NULL, 0, true, 5000);
    }
    if (err != ESP_OK)
        return ESP_FAIL;

    /* Response is ASCII JSON.  Parse it. */
    if (s_resp_payload_len <= 0) return ESP_FAIL;

    /* Ensure null-terminated */
    char *json_str = heap_caps_malloc(s_resp_payload_len + 1, MALLOC_CAP_SPIRAM);
    if (!json_str) json_str = malloc(s_resp_payload_len + 1);
    if (!json_str) return ESP_ERR_NO_MEM;
    memcpy(json_str, s_resp_payload, s_resp_payload_len);
    json_str[s_resp_payload_len] = '\0';

    cJSON *j = cJSON_Parse(json_str);
    free(json_str);
    if (!j) {
        ESP_LOGE(TAG, "CMD_INFO: JSON parse failed");
        return ESP_FAIL;
    }

    esp_err_t ret = ESP_FAIL;
    cJSON *sn = cJSON_GetObjectItem(j, "SN");
    if (sn && cJSON_IsString(sn) && serial) {
        strlcpy(serial, sn->valuestring, serial_sz);
        ret = ESP_OK;
    }
    cJSON *fw = cJSON_GetObjectItem(j, "Model");
    if (fw && cJSON_IsString(fw) && firmware)
        strlcpy(firmware, fw->valuestring, fw_sz);
    cJSON *fl = cJSON_GetObjectItem(j, "FileList");
    if (fl && cJSON_IsString(fl) && file_list) {
        /* strlcpy truncates in silence, and its return value — the length it
         * WANTED — is the only evidence that happened.  A cut list ends
         * mid-name, so this is not cosmetic: the fragment left behind would be
         * pulled as if it were a recording.  Report it and let the parser drop
         * it (legacy_parse_file_list). */
        size_t want = strlen(fl->valuestring);
        if (want >= file_list_sz) {
            ESP_LOGW(TAG, "CMD_INFO: FileList truncated (%u bytes into %u) — "
                          "recordings on the ring are not visible to this sync",
                     (unsigned)want, (unsigned)file_list_sz);
            if (file_list_truncated) *file_list_truncated = true;
        }
        strlcpy(file_list, fl->valuestring, file_list_sz);
    }
    cJSON *ct = cJSON_GetObjectItem(j, "CurTIME");
    if (ct && cJSON_IsString(ct) && current_time)
        strlcpy(current_time, ct->valuestring, current_time_sz);

    cJSON_Delete(j);
    return ret;
}

/* ── CMD_CONFIG: set device time ───────────────────────────────────── */
static esp_err_t legacy_set_time(void)
{
    if (!time_is_usable()) {
        ESP_LOGW(TAG, "not setting ring clock: host time is unusable");
        return ESP_ERR_INVALID_STATE;
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char time_str[80];
    snprintf(time_str, sizeof(time_str), "%04d-%02d-%02d,%02d:%02d:%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);

    /* Build JSON config: {"SetTIME":"YYYY-MM-DD,HH:MM:SS"} */
    char json[128];
    snprintf(json, sizeof(json), "{\"SetTIME\":\"%s\"}", time_str);

    return legacy_request(CMD_CONFIG, 0, (uint8_t *)json, strlen(json),
                          true, 5000);
}

static time_t legacy_time_value(const char *value)
{
    if (!value) return (time_t)-1;
    int year, month, day, hour, minute, second;
    if (sscanf(value, "%d-%d-%d,%d:%d:%d", &year, &month, &day,
               &hour, &minute, &second) != 6)
        return (time_t)-1;
    struct tm tm = {0};
    tm.tm_year = year - 1900; tm.tm_mon = month - 1; tm.tm_mday = day;
    tm.tm_hour = hour; tm.tm_min = minute; tm.tm_sec = second; tm.tm_isdst = -1;
    time_t result = mktime(&tm);
    struct tm check;
    if (result == (time_t)-1 || !localtime_r(&result, &check) ||
        check.tm_year != year - 1900 || check.tm_mon != month - 1 ||
        check.tm_mday != day || check.tm_hour != hour ||
        check.tm_min != minute || check.tm_sec != second)
        return (time_t)-1;
    return result;
}

static esp_err_t legacy_sync_time_if_needed(const char *ring_time,
                                             const char *expected_serial)
{
    if (!time_is_usable()) return ESP_ERR_INVALID_STATE;
    time_t now = time(NULL);
    time_t device = legacy_time_value(ring_time);
    if (device != (time_t)-1 && llabs((long long)(now - device)) <= 2)
        return ESP_OK;
    if (legacy_set_time() != ESP_OK) return ESP_FAIL;

    char serial[32] = {0}, verify_time[32] = {0};
    if (legacy_get_info(serial, sizeof(serial), NULL, 0, NULL, 0,
                        verify_time, sizeof(verify_time), NULL) != ESP_OK ||
        !expected_serial || strcmp(serial, expected_serial) != 0)
        return ESP_FAIL;
    device = legacy_time_value(verify_time);
    now = time(NULL);
    if (device == (time_t)-1 || llabs((long long)(now - device)) > 5) {
        ESP_LOGW(TAG, "ring clock verification failed: '%s'", verify_time);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "ring clock synchronized and verified");
    return ESP_OK;
}

/* ── File download: FILE_OPEN / FILE_READ / FILE_CLOSE ─────────────── */

static esp_err_t legacy_convert_stored(const char *name)
{
    char source_path[640];
    char recording_id[32];
    strlcpy(recording_id, name, sizeof(recording_id));
    char *dot = strrchr(recording_id, '.');
    if (dot) *dot = '\0';
    snprintf(source_path, sizeof(source_path), SD_OXIMETRY_DIR "/files/%s/%s",
             s_serial, name);
    esp_err_t conversion = oximetry_canonical_convert_vld3(s_serial, recording_id, source_path);
    if (conversion != ESP_OK) {
        ESP_LOGW(TAG, "canonical conversion pending for '%s': %s", name,
                 esp_err_to_name(conversion));
        ox_store_index_mark_converted(s_serial, name, false, esp_err_to_name(conversion));
        return ESP_ERR_INVALID_STATE;
    }
    ox_store_index_mark_converted(s_serial, name, true, NULL);
    upload_sched_request_scan();
    return ESP_OK;
}

static esp_err_t legacy_pull_file(const char *name)
{
    /* FILE_OPEN: payload = filename + null terminator */
    uint8_t open_pl[32];
    int name_len = strlen(name);
    if (name_len > 30) return ESP_FAIL;
    memcpy(open_pl, name, name_len);
    open_pl[name_len] = '\0';
    int open_pl_len = name_len + 1;

    if (legacy_request(CMD_FILE_OPEN, 0, open_pl, open_pl_len, true, 5000) != ESP_OK)
        return ESP_FAIL;

    uint32_t file_size = 0;
    if (s_resp_payload_len >= 4)
        file_size = s_resp_payload[0] | (s_resp_payload[1] << 8) |
                    (s_resp_payload[2] << 16) | (s_resp_payload[3] << 24);
    ESP_LOGI(TAG, "pulling '%s' (%lu bytes)", name, (unsigned long)file_size);

    if (file_size == 0) {
        ESP_LOGW(TAG, "file '%s' has zero size", name);
        legacy_request(CMD_FILE_CLOSE, 0, NULL, 0, true, 2000);
        return ESP_FAIL;
    }

    /* Gen1 FILE_READ is sequential (no random access by offset).
     * If a .part exists, we must re-download from scratch.
     * Files are small (~10-15KB for 8h at 4s/sample), so this is acceptable. */
    long prior = ox_store_part_size(name);
    if (prior > 0) {
        ESP_LOGI(TAG, "discarding %ld bytes of .part (Gen1 has no resume)", prior);
        ox_store_part_remove(name);
    }

    uint32_t offset = 0;
    uint16_t block = 0;
    int empty_count = 0;

    while (offset < file_size) {
        if (legacy_request(CMD_FILE_READ, block, NULL, 0, true, 10000) != ESP_OK) {
            ESP_LOGW(TAG, "file read timeout at block=%u offset=%lu",
                     block, (unsigned long)offset);
            break;
        }

        /* Verify block number matches (documented framing collision issue) */
        if (s_resp_block != block) {
            ESP_LOGW(TAG, "block mismatch: got %u, expected %u — retrying",
                     s_resp_block, block);
            if (++empty_count > 3) break;
            continue;
        }

        int chunk_len = s_resp_payload_len;
        if (chunk_len <= 0) {
            if (++empty_count > 3) break;
            continue;
        }
        empty_count = 0;

        if ((uint64_t)offset + chunk_len > file_size) {
            ESP_LOGW(TAG, "data past file size at offset=%lu",
                     (unsigned long)offset);
            /* Truncate to file_size */
            chunk_len = file_size - offset;
        }

        if (ox_store_part_append(name, s_resp_payload, chunk_len) != ESP_OK) {
            ESP_LOGE(TAG, "SD write failed at offset=%lu", (unsigned long)offset);
            break;
        }
        offset += chunk_len;
        block++;
    }

    /* FILE_CLOSE — always, even on error */
    legacy_request(CMD_FILE_CLOSE, 0, NULL, 0, true, 2000);

    if (offset != file_size) {
        ESP_LOGW(TAG, "incomplete '%s': %lu/%lu bytes; retaining .part",
                 name, (unsigned long)offset, (unsigned long)file_size);
        return ESP_FAIL;
    }

    bool finalised = ox_store_finalize_native(s_serial, name, (long)file_size);
    ESP_LOGI(TAG, "pulled '%s': %lu bytes, finalised=%d",
             name, (unsigned long)offset, finalised);
    if (!finalised) return ESP_FAIL;

    /* Convert to canonical SNT v3 format */
    return legacy_convert_stored(name);
}

/* ── NVS persistence ───────────────────────────────────────────────── */
#define OX_NVS_NS "oximeter"

struct ox_nvs_arg {
    char serial[32];
    char firmware[16];
    char name_prefix[16];
    char ble_name[40];
    char last_addr[18];
};

static esp_err_t do_save_nvs(void *arg)
{
    const struct ox_nvs_arg *a = arg;
    struct ox_nvs_arg local = *a;
    nvs_handle_t h;
    esp_err_t e = nvs_open(OX_NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    nvs_set_str(h, "serial", local.serial);
    nvs_set_str(h, "firmware", local.firmware);
    nvs_set_str(h, "name_prefix", local.name_prefix);
    nvs_set_str(h, "ble_name", local.ble_name);
    nvs_set_str(h, "last_addr", local.last_addr);
    nvs_set_u8(h, "driver", (uint8_t)OX_DRIVER_LEGACY);
    e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static esp_err_t do_erase_nvs(void *arg)
{
    (void)arg;
    nvs_handle_t h;
    esp_err_t e = nvs_open(OX_NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    nvs_erase_key(h, "serial");
    nvs_erase_key(h, "firmware");
    nvs_erase_key(h, "name_prefix");
    nvs_erase_key(h, "ble_name");
    nvs_erase_key(h, "last_addr");
    nvs_erase_key(h, "driver");
    e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static void load_paired_from_nvs(void)
{
    nvs_handle_t h;
    nvs_writer_lock();
    if (nvs_open(OX_NVS_NS, NVS_READONLY, &h) != ESP_OK) { nvs_writer_unlock(); return; }
    size_t len;

    uint8_t drv;
    bool driver_matches = nvs_get_u8(h, "driver", &drv) == ESP_OK && drv == OX_DRIVER_LEGACY;
    len = sizeof(s_serial);
    if (driver_matches && nvs_get_str(h, "serial", s_serial, &len) == ESP_OK && s_serial[0]) {
        s_paired = true;
        len = sizeof(s_firmware);
        nvs_get_str(h, "firmware", s_firmware, &len);
        len = sizeof(s_name_prefix);
        nvs_get_str(h, "name_prefix", s_name_prefix, &len);
        len = sizeof(s_ble_name);
        nvs_get_str(h, "ble_name", s_ble_name, &len);
        len = sizeof(s_paired_addr);
        nvs_get_str(h, "last_addr", s_paired_addr, &len);
    } else {
        s_serial[0] = '\0';
    }
    nvs_close(h);
    nvs_writer_unlock();

    /* Also try loading from paired.json (SD) as fallback */
    if (!s_paired) {
        char serial[32], fw[16], prefix[16], addr[18], drv[16], bname[40];
        if (ox_store_load_paired(serial, sizeof(serial),
                                 fw, sizeof(fw),
                                 prefix, sizeof(prefix),
                                 addr, sizeof(addr),
                                 drv, sizeof(drv),
                                 bname, sizeof(bname))) {
            if (strcmp(drv, "wellue_legacy") == 0) {
                strlcpy(s_serial, serial, sizeof(s_serial));
                strlcpy(s_firmware, fw, sizeof(s_firmware));
                strlcpy(s_name_prefix, prefix, sizeof(s_name_prefix));
                strlcpy(s_ble_name, bname, sizeof(s_ble_name));
                strlcpy(s_paired_addr, addr, sizeof(s_paired_addr));
                s_paired = true;
            }
        }
    }
}

/* ── Pair task ─────────────────────────────────────────────────────── */
static void pair_task(void *arg)
{
    struct pair_arg *pa = (struct pair_arg *)arg;
    const char *addr_str = pa->addr_str;
    const char *ble_name = pa->ble_name;
    ble_addr_t target;

    xSemaphoreTake(s_ops_mtx, portMAX_DELAY);
    set_state(OX_STATUS_CONNECTING);
    s_force_write_no_rsp = false;

    if (!parse_addr(addr_str, &target)) {
        set_error("invalid address: %s", addr_str);
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    if (do_connect_and_discover(&target) != ESP_OK) {
        do_disconnect();
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    /* No AUTH/SETUP needed for Legacy — just CMD_INFO */
    char serial[32] = {0}, firmware[16] = {0}, file_list[512] = {0}, ring_time[32] = {0};
    bool fl_truncated = false;
    if (legacy_get_info(serial, sizeof(serial), firmware, sizeof(firmware),
                        file_list, sizeof(file_list), ring_time, sizeof(ring_time),
                        &fl_truncated) != ESP_OK) {
        set_error("get_info failed");
        do_disconnect();
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    if (serial[0] == '\0') {
        set_error("empty serial");
        do_disconnect();
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    /* Validate serial format: must be at least 4 chars and printable ASCII */
    size_t slen = strlen(serial);
    bool valid_serial = (slen >= 4);
    for (size_t i = 0; i < slen; i++) {
        if ((unsigned char)serial[i] < 0x20 || (unsigned char)serial[i] > 0x7E) {
            valid_serial = false;
            break;
        }
    }
    if (!valid_serial) {
        set_error("invalid serial format");
        do_disconnect();
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    /* Sanitize firmware string */
    for (int i = 0; firmware[i] != '\0'; i++) {
        if ((unsigned char)firmware[i] < 0x20 || (unsigned char)firmware[i] > 0x7E) {
            firmware[i] = '\0';
            break;
        }
    }

    if (legacy_sync_time_if_needed(ring_time, serial) != ESP_OK)
        ESP_LOGW(TAG, "pairing completed but ring clock could not be verified");

    /* Derive name_prefix from model name in serial (first 6 chars typically) */
    char prefix[16];
    /* Use the model name from the serial if possible (e.g. "O2Ring") */
    strlcpy(prefix, serial, sizeof(prefix));
    /* If serial starts with a known pattern, use a shorter prefix */
    if (strncmp(serial, "O2Ring", 6) == 0)
        strlcpy(prefix, "O2Ring", sizeof(prefix));
    else if (strncmp(serial, "KidsO2", 6) == 0)
        strlcpy(prefix, "KidsO2", sizeof(prefix));
    else if (ble_name && (strncmp(ble_name, "O2M", 3) == 0 ||
                          strstr(ble_name, "Checkme") != NULL ||
                          strstr(ble_name, "CHECKME") != NULL))
        strlcpy(prefix, "CheckmeO2", sizeof(prefix));
    else
        strlcpy(prefix, "O2Ring", sizeof(prefix));

    /* Build a human-readable display name.  For Gen1 rings the advertised
     * name is typically just "O2Ring" or "CMRing" without a serial suffix,
     * so we append the last 4 digits of the serial for uniqueness. */
    char display_name[40];
    if (ble_name && ble_name[0] && strstr(ble_name, serial) != NULL) {
        /* Advertised name already contains the serial — use it as-is */
        strlcpy(display_name, ble_name, sizeof(display_name));
    } else {
        int slen = (int)strlen(serial);
        char last4[5];
        if (slen >= 4) {
            memcpy(last4, serial + slen - 4, 4);
            last4[4] = '\0';
        } else {
            strlcpy(last4, serial, sizeof(last4));
        }
        snprintf(display_name, sizeof(display_name), "%s %s", prefix, last4);
    }

    /* Save to NVS */
    struct ox_nvs_arg nvs_arg;
    strlcpy(nvs_arg.serial, serial, sizeof(nvs_arg.serial));
    strlcpy(nvs_arg.firmware, firmware, sizeof(nvs_arg.firmware));
    strlcpy(nvs_arg.name_prefix, prefix, sizeof(nvs_arg.name_prefix));
    strlcpy(nvs_arg.ble_name, display_name, sizeof(nvs_arg.ble_name));
    strlcpy(nvs_arg.last_addr, addr_str, sizeof(nvs_arg.last_addr));
    nvs_writer_run(do_save_nvs, &nvs_arg);

    /* Save to paired.json on SD */
    ox_store_save_paired(serial, firmware, prefix, addr_str, "wellue_legacy", display_name);

    /* Update in-RAM state */
    strlcpy(s_serial, serial, sizeof(s_serial));
    strlcpy(s_firmware, firmware, sizeof(s_firmware));
    strlcpy(s_name_prefix, prefix, sizeof(s_name_prefix));
    strlcpy(s_ble_name, display_name, sizeof(s_ble_name));
    strlcpy(s_paired_addr, addr_str, sizeof(s_paired_addr));
    s_paired = true;
    s_presence_served = false;
    s_synced_this_idle = false;
    s_pull_fail_count = 0;
    s_connect_fail_count = 0;
    s_force_write_no_rsp = false;
    s_absent_scans = 0;

    do_disconnect();
    set_state(OX_STATUS_PAIRED);
    ESP_LOGI(TAG, "paired: serial=%s fw=%s name=%s", serial, firmware, display_name);

    free(pa);
    xSemaphoreGive(s_ops_mtx);
    vTaskDelete(NULL);
}

/* ── Low-duty scan (caller holds s_ops_mtx) ─────────────────────────── */
static esp_err_t do_scan(int timeout_sec)
{
    s_scan_count = 0;

    struct ble_gap_disc_params dp = {
        .itvl = 160,
        .window = 48,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,  /* Active scan: requests SCAN_RSP for complete UUID/name */
    };

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(BLE_ADDR_RANDOM, &own_addr_type);
    if (rc != 0) own_addr_type = as11_ble_get_own_addr_type();

    while (xSemaphoreTake(s_scan_done, 0) == pdTRUE) { }

    rc = ble_gap_disc(own_addr_type,
                      timeout_sec * 1000, &dp, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "scan start failed: %d", rc);
        return ESP_FAIL;
    }

    xSemaphoreTake(s_scan_done, pdMS_TO_TICKS((timeout_sec + 2) * 1000));
    return ESP_OK;
}

/* ── File pull helper ──────────────────────────────────────────────── */
static bool do_pull_and_mark(bool *pulled_any, const char *cand_addr)
{
    if (pulled_any) *pulled_any = false;
    set_state(OX_STATUS_PULLING);

    /* Get device info with file list */
    char serial[32] = {0}, firmware[16] = {0}, file_list[512] = {0}, ring_time[32] = {0};
    bool fl_truncated = false;
    if (legacy_get_info(serial, sizeof(serial), firmware, sizeof(firmware),
                        file_list, sizeof(file_list), ring_time, sizeof(ring_time),
                        &fl_truncated) != ESP_OK) {
        ESP_LOGW(TAG, "CMD_INFO failed during pull");
        return false;
    }

    /* Verify serial matches paired device */
    if (serial[0] == '\0' || strcmp(serial, s_serial) != 0) {
        ESP_LOGW(TAG, "serial mismatch (got '%s', want '%s')",
                 serial, s_serial);
        return false;
    }
    if (cand_addr && cand_addr[0] != '\0')
        strlcpy(s_paired_addr, cand_addr, sizeof(s_paired_addr));
    if (legacy_sync_time_if_needed(ring_time, serial) != ESP_OK)
        ESP_LOGW(TAG, "ring clock sync unavailable — files will retain source time provenance");

    /* Parse file list.  Gen1 has no delete command, so the ring's list grows
     * until its own retention prunes it — every ceiling here is reachable, and
     * each one used to lose recordings without a word in the log. */
    char names[32][LEGACY_FILE_NAME_MAX];
    legacy_file_list_stats_t fl_stats;
    int count = legacy_parse_file_list(file_list, fl_truncated, names, 32, &fl_stats);
    ESP_LOGI(TAG, "file list: %d files", count);
    if (!legacy_file_list_complete(&fl_stats)) {
        ESP_LOGW(TAG, "file list INCOMPLETE: %s%s%d unusable entr%s — the ring "
                      "holds recordings this sync cannot fetch",
                 fl_stats.source_truncated ? "response truncated; " : "",
                 fl_stats.overflow ? "more files than the parser can hold; " : "",
                 fl_stats.skipped, fl_stats.skipped == 1 ? "y" : "ies");
    }

    bool pull_ok = true;
    for (int i = 0; i < count; i++) {
        if (names[i][0] == '\0') continue;

        /* Strip .vld extension for index check */
        char base_name[32];
        strlcpy(base_name, names[i], sizeof(base_name));
        char *dot = strrchr(base_name, '.');
        if (dot) *dot = '\0';

        int idx = ox_store_index_check(s_serial, base_name);
        if (idx != 1) idx = ox_store_index_check(s_serial, names[i]);
        if (idx == 1) {
            if (ox_store_index_conversion_check(s_serial, names[i]) != 1 &&
                legacy_convert_stored(names[i]) != ESP_OK) {
                ESP_LOGW(TAG, "conversion still pending for '%s'", names[i]);
                pull_ok = false;
            } else {
                ESP_LOGD(TAG, "skip '%s' (already finalised and converted)", names[i]);
            }
            continue;
        }

        ESP_LOGI(TAG, "pulling file %d/%d: '%s'", i + 1, count, names[i]);
        esp_err_t result = legacy_pull_file(names[i]);
        if (result != ESP_OK) {
            pull_ok = false;
            if (result == ESP_ERR_INVALID_STATE) {
                if (pulled_any) *pulled_any = true;
                ESP_LOGW(TAG, "downloaded '%s'; conversion deferred", names[i]);
                continue;
            }
            ESP_LOGW(TAG, "transfer failed for '%s' — ending this sync attempt", names[i]);
            break;
        }
        if (pulled_any) *pulled_any = true;
    }
    return pull_ok;
}

/* ── Live PPG (.ppg.gz) + metrics CSV session (OX_PROBE_LIVE_PPG) ─── */
typedef struct {
    FILE *f_metrics;
    char recording_id[16];
    char raw_path[256];
    char metrics_path[256];
    int64_t start_utc_ms;
    uint32_t raw_sample_idx;
    uint32_t metrics_rows;
    uint32_t valid_metrics_rows;
    legacy_time_t time;          /* when the raw samples were measured */
    uint32_t last_life_ms;
    uint32_t sec_ppg_cnt;
    TickType_t last_sample_tick;
    bool active;
    bool resumable;
    bool raw_ppg_unsupported;
} legacy_live_rec_t;

static EXT_RAM_BSS_ATTR legacy_live_rec_t s_live_rec;
/* Kept outside s_live_rec so legacy_live_reset() never leaks PSRAM allocations. */
static ppg_writer_t *s_ppg_writer = NULL;
static uint32_t *s_ppg_ch1 = NULL;
static uint32_t *s_ppg_ch2 = NULL;
static uint8_t *s_ppg_flg = NULL;

static bool legacy_ensure_ppg_buffers(void)
{
    if (!s_ppg_writer)
        s_ppg_writer = ppg_writer_create();
    if (!s_ppg_ch1)
        s_ppg_ch1 = heap_caps_malloc(LEGACY_TIME_CAP * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!s_ppg_ch2)
        s_ppg_ch2 = heap_caps_malloc(LEGACY_TIME_CAP * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!s_ppg_flg)
        s_ppg_flg = heap_caps_malloc(LEGACY_TIME_CAP * sizeof(uint8_t), MALLOC_CAP_SPIRAM);
    return s_ppg_writer && s_ppg_ch1 && s_ppg_ch2 && s_ppg_flg;
}

static void legacy_live_unlink_files(const legacy_live_rec_t *rec)
{
    if (!rec) return;
    if (rec->raw_path[0]) unlink(rec->raw_path);
    if (rec->metrics_path[0]) unlink(rec->metrics_path);
}

static uint32_t legacy_live_now_ms(void)
{
    return pdTICKS_TO_MS(xTaskGetTickCount());
}

static int64_t legacy_live_wall_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000LL + (int64_t)tv.tv_usec;
}

static ox_live_state_t legacy_live_state(const legacy_live_rec_t *rec)
{
    if (rec->active) return OX_LIVE_OPEN;
    return rec->resumable &&
           (xTaskGetTickCount() - rec->last_sample_tick) < pdMS_TO_TICKS(LEGACY_LIVE_RESUME_WINDOW_MS)
               ? OX_LIVE_PAUSED : OX_LIVE_CLOSED;
}

/* Writes the raw samples that were held back.  They are the first `count` in the
 * buffers. */
static int legacy_live_write_raw(uint32_t count, const legacy_span_t *span)
{
    int rc = ppg_writer_push_batch(s_ppg_writer, span->start_us, span->duration_us,
                                   s_ppg_ch1, s_ppg_ch2, s_ppg_flg, (uint16_t)count,
                                   span->hole ? PPG_FLAG_DISCONTINUITY : 0);
    if (rc != 0)
        ESP_LOGE(TAG, "live PPG SD write error — closing files");
    return rc;
}

/* The held samples cannot wait for an answer that tells their time. */
static int legacy_live_write_rest(legacy_live_rec_t *rec)
{
    uint32_t held = rec->time.held;
    legacy_span_t span;
    return legacy_time_rest(&rec->time, &span) ? legacy_live_write_raw(held, &span) : 0;
}

static void legacy_live_pause(legacy_live_rec_t *rec)
{
    if (!rec) return;
    if (s_ppg_writer && ppg_writer_is_open(s_ppg_writer)) {
        legacy_live_write_rest(rec);
        ppg_writer_close(s_ppg_writer);
    }
    if (rec->f_metrics) {
        fflush(rec->f_metrics);
        fsync(fileno(rec->f_metrics));
        fclose(rec->f_metrics);
        rec->f_metrics = NULL;
    }
    if (rec->active) {
        char link[OX_LINK_LINE_MAX];
        ox_link_pause(&s_link, legacy_live_wall_us());
        for (int i = 0; i < OX_LINK_LINES; i++) {
            ox_link_line(&s_link, i, link, sizeof(link));
            ESP_LOGI(TAG, "%s", link);
        }
        char use[LEGACY_USE_LINE];
        legacy_use_move(&s_use_rec, &s_use, esp_timer_get_time());
        legacy_use_line(&s_use_rec, use, sizeof(use));
        ESP_LOGI(TAG, "ring requests, recording: %s", use);
        ESP_LOGI(TAG, "live PPG paused/saved id=%s metrics=%lu valid=%lu raw_ppg=%lu",
                 rec->recording_id,
                 (unsigned long)rec->metrics_rows,
                 (unsigned long)rec->valid_metrics_rows,
                 (unsigned long)rec->raw_sample_idx);
        rec->active = false;
    }
    if (rec->resumable &&
        !ox_live_can_keep_paused(rec->valid_metrics_rows)) {
        ESP_LOGI(TAG, "live PPG: discarding empty paused session %s (valid=0)",
                 rec->recording_id);
        legacy_live_unlink_files(rec);
        unlink(LEGACY_LIVE_ACTIVE_MARKER);
        memset(rec, 0, sizeof(*rec));
    }
}

static void legacy_live_reset(legacy_live_rec_t *rec)
{
    if (!rec) return;
    bool recorded = rec->resumable;
    legacy_live_pause(rec);
    if (recorded) {
        char link[OX_LINK_LINE_MAX];
        ox_link_total(&s_link, link, sizeof(link));
        ESP_LOGI(TAG, "%s", link);
    }
    unlink(LEGACY_LIVE_ACTIVE_MARKER);
    memset(rec, 0, sizeof(*rec));
}

static bool legacy_live_finalize_fallback(const legacy_live_rec_t *rec)
{
    if (!rec || !rec->metrics_path[0] || !rec->recording_id[0] || !s_serial[0])
        return false;
    if (!ox_live_can_finalize(rec->metrics_rows, rec->valid_metrics_rows)) {
        if (rec->metrics_rows > 0 || rec->raw_sample_idx > 0) {
            ESP_LOGI(TAG, "live PPG: discarding unusable session %s (metrics=%lu valid=%lu raw_ppg=%lu)",
                     rec->recording_id,
                     (unsigned long)rec->metrics_rows,
                     (unsigned long)rec->valid_metrics_rows,
                     (unsigned long)rec->raw_sample_idx);
            legacy_live_unlink_files(rec);
        }
        return false;
    }
    if (oximetry_canonical_convert_live_metrics(s_serial, rec->recording_id,
                                                rec->metrics_path,
                                                rec->start_utc_ms) == ESP_OK) {
        ESP_LOGI(TAG, "live PPG fallback converted %lu samples to SNTv4 (%s)",
                 (unsigned long)rec->metrics_rows, rec->recording_id);
        upload_sched_request_scan();
        return true;
    }
    return false;
}

static void legacy_live_write_active_marker(const legacy_live_rec_t *rec)
{
    if (!rec || !rec->recording_id[0] || !rec->metrics_path[0] ||
        rec->start_utc_ms <= 0 || !s_serial[0])
        return;
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;
    cJSON_AddStringToObject(obj, "device_id", s_serial);
    cJSON_AddStringToObject(obj, "recording_id", rec->recording_id);
    if (rec->raw_path[0])
        cJSON_AddStringToObject(obj, "raw_path", rec->raw_path);
    cJSON_AddStringToObject(obj, "metrics_path", rec->metrics_path);
    cJSON_AddNumberToObject(obj, "start_utc_ms", (double)rec->start_utc_ms);
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!txt) return;
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", LEGACY_LIVE_ACTIVE_MARKER);
    FILE *f = fopen(tmp, "w");
    if (f) {
        size_t len = strlen(txt);
        bool ok = fwrite(txt, 1, len, f) == len && fflush(f) == 0 &&
                  fsync(fileno(f)) == 0;
        if (fclose(f) != 0) ok = false;
        if (ok) {
            unlink(LEGACY_LIVE_ACTIVE_MARKER);
            if (rename(tmp, LEGACY_LIVE_ACTIVE_MARKER) != 0) unlink(tmp);
        } else {
            unlink(tmp);
        }
    }
    cJSON_free(txt);
}

static void legacy_live_recover_orphan_on_boot(void)
{
    if (!sd_storage_is_ready() || !s_ops_mtx) return;
    if (xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(5000)) != pdTRUE) return;
    if (s_live_rec.active || s_live_rec.resumable) {
        xSemaphoreGive(s_ops_mtx);
        return;
    }
    struct stat st;
    if (stat(LEGACY_LIVE_ACTIVE_MARKER, &st) != 0 || st.st_size <= 0 || st.st_size > 1024) {
        xSemaphoreGive(s_ops_mtx);
        return;
    }
    FILE *f = fopen(LEGACY_LIVE_ACTIVE_MARKER, "r");
    if (!f) {
        xSemaphoreGive(s_ops_mtx);
        return;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(f);
        xSemaphoreGive(s_ops_mtx);
        return;
    }
    size_t rd = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    buf[rd] = '\0';
    cJSON *obj = cJSON_Parse(buf);
    free(buf);
    if (obj) {
        cJSON *dev = cJSON_GetObjectItemCaseSensitive(obj, "device_id");
        cJSON *rid = cJSON_GetObjectItemCaseSensitive(obj, "recording_id");
        cJSON *rpath = cJSON_GetObjectItemCaseSensitive(obj, "raw_path");
        cJSON *mpath = cJSON_GetObjectItemCaseSensitive(obj, "metrics_path");
        cJSON *stms = cJSON_GetObjectItemCaseSensitive(obj, "start_utc_ms");
        if (cJSON_IsString(rpath) && rpath->valuestring[0]) {
            uint64_t trimmed = 0;
            if (snt4_truncate_torn_tail(rpath->valuestring, &trimmed) == 0 && trimmed > 0) {
                ESP_LOGW(TAG, "live PPG boot recovery trimmed %llu torn bytes from %s",
                         (unsigned long long)trimmed, rpath->valuestring);
            }
        }
        if (cJSON_IsString(dev) && dev->valuestring[0] &&
            cJSON_IsString(rid) && rid->valuestring[0] &&
            cJSON_IsString(mpath) && mpath->valuestring[0] &&
            cJSON_IsNumber(stms) && stms->valuedouble > 0) {
            FILE *mf = fopen(mpath->valuestring, "r");
            uint32_t rows = 0;
            if (mf) {
                char line[128];
                bool first = true;
                while (fgets(line, sizeof(line), mf)) {
                    if (first) {
                        first = false;
                        if (strncmp(line, "unix_ts", 7) == 0) continue;
                    }
                    if (line[0] && line[0] != '\n') rows++;
                }
                fclose(mf);
            }
            int64_t start_ms = (int64_t)stms->valuedouble;
            int64_t end_ms = start_ms + (int64_t)rows * 1000LL;
            if (rows >= 10 &&
                !oximetry_canonical_has_overlapping_recording(dev->valuestring,
                                                              start_ms, end_ms)) {
                if (oximetry_canonical_convert_live_metrics(dev->valuestring,
                                                            rid->valuestring,
                                                            mpath->valuestring,
                                                            start_ms) == ESP_OK) {
                    ESP_LOGI(TAG, "live PPG boot recovery converted %lu samples (%s)",
                             (unsigned long)rows, rid->valuestring);
                    upload_sched_request_scan();
                }
            }
        }
        cJSON_Delete(obj);
    }
    unlink(LEGACY_LIVE_ACTIVE_MARKER);
    xSemaphoreGive(s_ops_mtx);
}

static esp_err_t legacy_live_open_or_resume(legacy_live_rec_t *rec)
{
    if (!sd_storage_is_ready() || !legacy_ensure_ppg_buffers())
        return ESP_FAIL;

    if (legacy_live_state(rec) == OX_LIVE_PAUSED && rec->raw_path[0] && rec->metrics_path[0]) {
        if (ppg_writer_open(s_ppg_writer, rec->raw_path, true,
                            PPG_FLAG_GEN1_OXY, 1500) == 0) {
            rec->f_metrics = fopen(rec->metrics_path, "a");
            if (rec->f_metrics) {
                legacy_time_reset(&rec->time);
                rec->sec_ppg_cnt = 0;
                rec->active = true;
                ox_link_open(&s_link, false, legacy_live_wall_us());
                ESP_LOGI(TAG, "live PPG resumed id=%s (metrics=%lu raw_ppg=%lu)",
                         rec->recording_id,
                         (unsigned long)rec->metrics_rows,
                         (unsigned long)rec->raw_sample_idx);
                return ESP_OK;
            }
            ppg_writer_close(s_ppg_writer);
        }
        ESP_LOGW(TAG, "live PPG resume failed (%s) — finalizing previous segment before starting fresh",
                 strerror(errno));
        if (rec->metrics_path[0]) {
            legacy_live_finalize_fallback(rec);
        }
        legacy_live_reset(rec);
    }

    if (rec->resumable && rec->metrics_path[0]) {
        ESP_LOGI(TAG, "live PPG: expired paused session %s — running fallback conversion",
                 rec->recording_id);
        legacy_live_finalize_fallback(rec);
    }
    unlink(LEGACY_LIVE_ACTIVE_MARKER);
    memset(rec, 0, sizeof(*rec));
    rec->last_life_ms = legacy_live_now_ms();
    if (!time_is_usable()) {
        static TickType_t s_last_clk_warn = 0;
        TickType_t now_t = xTaskGetTickCount();
        if (s_last_clk_warn == 0 || (now_t - s_last_clk_warn) > pdMS_TO_TICKS(30000)) {
            ESP_LOGW(TAG, "live PPG waiting for usable clock sync before opening files");
            s_last_clk_warn = now_t;
        }
        return ESP_ERR_INVALID_STATE;
    }

    struct timeval tv;
    gettimeofday(&tv, NULL);

    uint64_t free_bytes = 0;
    if (sd_storage_get_free(&free_bytes, NULL) == ESP_OK && free_bytes < LEGACY_LIVE_MIN_FREE_BYTES) {
        ESP_LOGE(TAG, "live PPG: low SD free space (%llu bytes) — skipping file creation",
                 (unsigned long long)free_bytes);
        return ESP_FAIL;
    }

    time_t now_s = tv.tv_sec;
    rec->start_utc_ms = (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000);

    struct tm tm_now, tm_day;
    localtime_r(&now_s, &tm_now);
    time_t noon_s = now_s - 43200;
    localtime_r(&noon_s, &tm_day);

    char day[9];
    if (strftime(rec->recording_id, sizeof(rec->recording_id), "%Y%m%d%H%M%S", &tm_now) != 14 ||
        strftime(day, sizeof(day), "%Y%m%d", &tm_day) != 8) {
        return ESP_FAIL;
    }

    mkdir(SD_PPG_DIR, 0775);
    char day_dir[128];
    snprintf(day_dir, sizeof(day_dir), "%s/%s", SD_PPG_DIR, day);
    mkdir(day_dir, 0775);

    snprintf(rec->raw_path, sizeof(rec->raw_path), "%s/raw_ppg_%s.snt", day_dir, rec->recording_id);
    snprintf(rec->metrics_path, sizeof(rec->metrics_path), "%s/metrics_%s.csv", day_dir, rec->recording_id);

    if (ppg_writer_open(s_ppg_writer, rec->raw_path, false,
                        PPG_FLAG_GEN1_OXY, 1500) != 0) {
        ESP_LOGW(TAG, "live PPG open failed (%s): %s", rec->raw_path, strerror(errno));
        legacy_live_reset(rec);
        return ESP_FAIL;
    }
    rec->f_metrics = fopen(rec->metrics_path, "w");
    if (!rec->f_metrics) {
        ESP_LOGW(TAG, "live metrics open failed (%s): %s", rec->metrics_path, strerror(errno));
        legacy_live_reset(rec);
        return ESP_FAIL;
    }

    fprintf(rec->f_metrics, "unix_ts,pkt_cnt,state,rec_flag,spo2_pct,hr_bpm,motion,motion_2,pi_raw,battery_pct,ppg_cnt\n");
    fflush(rec->f_metrics);

    legacy_time_reset(&rec->time);
    rec->active = true;
    rec->resumable = true;
    ox_link_open(&s_link, true, legacy_live_wall_us());
    memset(&s_use_rec, 0, sizeof(s_use_rec));
    rec->last_sample_tick = xTaskGetTickCount();
    legacy_live_write_active_marker(rec);
    ESP_LOGI(TAG, "live PPG recording started: %s", rec->raw_path);
    return ESP_OK;
}

static void legacy_negotiate_fast_link(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) return;
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(s_conn_handle, &desc) == 0 && desc.conn_itvl > 16) {
        /* Request 15-20 ms BLE connection interval (preserves 15 ms AS11 coexistence
         * floor while finishing 0x17 + 0x1C inside 1 s). */
        struct ble_gap_upd_params params = {
            .itvl_min = 12,
            .itvl_max = 16,
            .latency  = 0,
            .supervision_timeout = 400,
            .min_ce_len = 0,
            .max_ce_len = 0,
        };
        int rc = ble_gap_update_params(s_conn_handle, &params);
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "live PPG: conn param update rc=%d", rc);
        }
    }
    /* Non-fatal MTU probe (BLE_GAP_EVENT_MTU logs if remote accepts >23). */
    ble_gattc_exchange_mtu(s_conn_handle, NULL, NULL);
}

/* Time is up for a request that started at start_us?  Otherwise waits for the
 * next answer. */
static esp_err_t legacy_next_reply(int64_t start_us, int limit_ms)
{
    s_link.now.req_stray++;
    int64_t left_ms = limit_ms - (esp_timer_get_time() - start_us) / 1000;
    if (left_ms <= 0 || s_conn_handle == BLE_HS_CONN_HANDLE_NONE ||
        xSemaphoreTake(s_resp_sem, pdMS_TO_TICKS(left_ms)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    return s_resp_status == 0 ? ESP_OK : ESP_FAIL;
}

/* An answer to an earlier request can still come.  Waits until it cannot any more. */
static esp_err_t legacy_settle(void)
{
    int64_t start_us = esp_timer_get_time();
    int limit_ms = s_match.ping_known ? LEGACY_ASK_MS : LEGACY_FIRST_PING_MS;
    s_resp_status = LEGACY_NO_STATUS;
    esp_err_t rc = legacy_request(CMD_PING, 0, NULL, 0, true, limit_ms);
    while (rc == ESP_OK || (rc == ESP_FAIL && s_resp_status != LEGACY_NO_STATUS)) {
        if (legacy_match_ping(&s_match, s_resp_status, s_resp_payload_len)) return ESP_OK;
        rc = legacy_next_reply(start_us, limit_ms);
    }
    return rc == ESP_ERR_TIMEOUT && legacy_match_silence(&s_match) ? ESP_OK : rc;
}

/* One request for vitals or raw PPG in live mode, with its times in s_last_req.
 * An answer that does not fit is put aside, and the right one is waited for.
 * ESP_ERR_NOT_SUPPORTED: the ring refused. */
static esp_err_t legacy_ask(legacy_do_t what)
{
    static const uint8_t mode_arg = 0x00;
    bool raw = what == LEGACY_DO_RAW;
    legacy_result_t *r = &s_last_req;
    *r = (legacy_result_t){ .what = what, .start_us = esp_timer_get_time() };
    esp_err_t rc = s_match.unsure ? legacy_settle() : ESP_OK;
    if (rc == ESP_OK) {
        r->start_us = esp_timer_get_time();
        s_resp_status = LEGACY_NO_STATUS;
        rc = raw ? legacy_request(CMD_PPG_RT, 0, &mode_arg, 1, true, LEGACY_ASK_MS)
                 : legacy_request(CMD_RT_PARAM, 0, NULL, 0, true, LEGACY_ASK_MS);
        while (rc == ESP_OK &&
               legacy_match_reply(&s_match, what, s_resp_payload, s_resp_payload_len) != LEGACY_REPLY_TAKE) {
            ESP_LOGW(TAG, "live PPG: answer of %d bytes does not fit cmd=0x%02x — put aside",
                     s_resp_payload_len, raw ? CMD_PPG_RT : CMD_RT_PARAM);
            rc = legacy_next_reply(r->start_us, LEGACY_ASK_MS);
        }
        if (rc == ESP_FAIL && s_resp_status != 0 && s_resp_status != LEGACY_NO_STATUS)
            rc = ESP_ERR_NOT_SUPPORTED;
        legacy_match_done(&s_match, what, rc == ESP_OK || rc == ESP_ERR_NOT_SUPPORTED);
    }
    r->end_us = esp_timer_get_time();
    r->ok = rc == ESP_OK;
    r->parts = (uint16_t)s_rx_notify_pkts;
    r->first_us = s_rx_first_us;
    if (raw && r->ok) r->samples = (uint16_t)legacy_raw_samples(s_resp_payload, s_resp_payload_len);
    return rc;
}

/* Vitals outside live mode: no raw PPG is asked for there, so every answer that
 * is long enough will do. */
static esp_err_t legacy_ask_stored_mode(void)
{
    esp_err_t rc = legacy_request(CMD_RT_PARAM, 0, NULL, 0, true, LEGACY_ASK_MS);
    return rc == ESP_OK && s_resp_payload_len < 12 ? ESP_FAIL : rc;
}

/* Poll CMD_RT_PARAM (0x17). Returns: 0=worn, 1=off-finger, -1=BLE error. */
static int legacy_poll_rt_param(uint8_t *spo2_out, uint16_t *hr_out,
                                uint8_t *bat_out, uint8_t *motion_out,
                                uint8_t *pi_out, uint8_t *state_out)
{
    if ((s_probe_mode == OX_PROBE_LIVE_PPG ? legacy_ask(LEGACY_DO_VITALS)
                                           : legacy_ask_stored_mode()) != ESP_OK)
        return -1;

    uint8_t spo2      = s_resp_payload[0];
    uint16_t hr       = (uint16_t)s_resp_payload[1] | ((uint16_t)s_resp_payload[2] << 8);
    uint8_t bat       = s_resp_payload[7];
    uint8_t bat_state = s_resp_payload[8];
    uint8_t motion    = s_resp_payload[9];
    uint8_t pi_raw    = s_resp_payload[10];
    uint8_t st_b      = s_resp_payload[11];
    bool worn         = ox_legacy_rt_param_worn(bat_state, st_b);

    if (spo2_out)   *spo2_out = spo2;
    if (hr_out)     *hr_out = hr;
    if (bat_out)    *bat_out = bat;
    if (motion_out) *motion_out = motion;
    if (pi_out)     *pi_out = pi_raw;
    if (state_out)  *state_out = st_b;
    return worn ? 0 : 1;
}

/* One raw request (0x1C), written if a recording is open.  Otherwise the samples
 * are only counted: they show that the sensor lives, but only a vitals row opens
 * a recording.  Returns 0, -1 without a usable answer, or -2 if the card failed. */
static int legacy_ask_raw(legacy_live_rec_t *rec)
{
    if (!legacy_ensure_ppg_buffers())
        return -2;
    esp_err_t rc = legacy_ask(LEGACY_DO_RAW);
    if (rec->active &&
        (rc != ESP_OK || legacy_time_lost(&rec->time, s_last_req.start_us, legacy_live_wall_us()))) {
        if (legacy_live_write_rest(rec) != 0)
            return -2;
        legacy_time_doubt(&rec->time);
    }
    if (rc != ESP_OK) {
        if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && rc == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "live PPG: 0x1C rejected (status=%u) — continuing metrics only",
                     (unsigned)s_resp_status);
            rec->raw_ppg_unsupported = true;
            return 0;
        }
        return -1;
    }

    uint16_t cnt = s_last_req.samples;
    rec->sec_ppg_cnt += cnt;
    if (!rec->active)
        return 0;

    uint32_t held = rec->time.held;

    for (uint16_t k = 0; k < cnt; k++) {
        const uint8_t *r = s_resp_payload + 2 + (size_t)k * 9u;
        s_ppg_ch1[held + k] = (uint32_t)r[0] | ((uint32_t)r[1] << 8) |
                       ((uint32_t)r[2] << 16) | ((uint32_t)r[3] << 24);
        s_ppg_ch2[held + k] = (uint32_t)r[4] | ((uint32_t)r[5] << 8) |
                       ((uint32_t)r[6] << 16) | ((uint32_t)r[7] << 24);
        s_ppg_flg[held + k] = r[8];
    }

    int64_t now_us = legacy_live_wall_us();
    if (cnt > 0)
        ox_link_ppg(&s_link, now_us, cnt, LEGACY_TIME_FIFO);
    legacy_span_t span;
    if (legacy_time_add(&rec->time, cnt, s_last_req.start_us,
                        s_last_req.end_us - s_last_req.start_us, now_us, &span) &&
        legacy_live_write_raw(held + cnt, &span) != 0)
        return -2;
    rec->raw_sample_idx += cnt;
    return 0;
}

/* Once a minute, for the log: how the requests went, the connection interval,
 * and the least stack (bytes) and internal memory that were ever left. */
static void legacy_log_use(void)
{
    int64_t now = esp_timer_get_time();
    if (now - s_use.from_us < 60000000LL) return;
    struct ble_gap_conn_desc desc;
    unsigned itvl = ble_gap_conn_find(s_conn_handle, &desc) == 0 ? desc.conn_itvl : 0u;
    char line[LEGACY_USE_LINE];
    s_use.elapsed_us = now - s_use.from_us;
    legacy_use_line(&s_use, line, sizeof(line));
    ESP_LOGI(TAG, "ring requests: %s itvl=%u.%02u ms stack=%u heap=%u", line,
             itvl * 5u / 4u, itvl * 125u % 100u,
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    if (s_live_rec.active) legacy_use_move(&s_use_rec, &s_use, now);
    else legacy_use_start(&s_use, now);
}

/* ── Background watch task ─────────────────────────────────────────── */
#define OX_END_WINDOW_MS          130000
#define LEGACY_PERSISTENT_POLL_MS 10000

static bool legacy_wait_connected(int total_ms)
{
    for (int w = 0; w < total_ms; w += 500) {
        if (!s_paired || s_conn_handle == BLE_HS_CONN_HANDLE_NONE)
            return false;
        int step = (total_ms - w < 500) ? (total_ms - w) : 500;
        vTaskDelay(pdMS_TO_TICKS(step));
    }
    return s_paired && s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

/* Wait past the ring's ~10s off-finger countdown + flash flush before
 * concluding no new files exist.  Sets *reworn if contact returns mid-wait. */
static bool legacy_try_off_finger_pull(const char *cand_addr, bool *pulled_any,
                                       bool was_worn, bool off_confirmed,
                                       bool *reworn)
{
    if (reworn) *reworn = false;
    if (pulled_any) *pulled_any = false;

    /* Give the ring time to flush the recording */
    if (!legacy_wait_connected(3000)) return false;

    bool any = false;
    bool pull_ok = do_pull_and_mark(&any, cand_addr);
    int max_retries = was_worn ? 3 : 2;
    for (int r = 0; r < max_retries && pull_ok && !any; r++) {
        ESP_LOGI(TAG, "watch: no new files — waiting 5s for ring to finalize (%d/%d)",
                 r + 1, max_retries);
        if (!legacy_wait_connected(5000)) {
            pull_ok = false;
            break;
        }
        if (off_confirmed) {
            uint8_t spo2 = 0, bat = 0, motion = 0, pi_raw = 0, st_b = 0;
            uint16_t hr = 0;
            if (legacy_poll_rt_param(&spo2, &hr, &bat, &motion, &pi_raw, &st_b) == 0) {
                ESP_LOGI(TAG, "watch: ring re-worn during finalize wait — resuming monitoring");
                if (reworn) *reworn = true;
                pull_ok = false;
                break;
            }
        }
        pull_ok = do_pull_and_mark(&any, cand_addr);
    }
    if (pulled_any) *pulled_any = any;
    return pull_ok;
}

static void pull_task(void *arg)
{
    (void)arg;

    int wait_ms = 0;
    while (!as11_ble_is_host_ready() && wait_ms < 15000) {
        vTaskDelay(pdMS_TO_TICKS(500));
        wait_ms += 500;
    }
    if (!as11_ble_is_host_ready()) {
        ESP_LOGW(TAG, "watch: host not ready, aborting");
        vTaskDelete(NULL);
        return;
    }

    ox_store_ensure_dirs();
    if (oximeter_get_driver() == OX_DRIVER_LEGACY)
        legacy_live_recover_orphan_on_boot();

    while (true) {
        uint32_t scan_wait_ms = (s_probe_mode == OX_PROBE_LIVE_PPG && s_live_rec.resumable)
            ? 5000 : (s_presence_served ? 15000 : 8000);
        vTaskDelay(pdMS_TO_TICKS(scan_wait_ms));

        if (!s_paired || s_serial[0] == '\0')
            continue;
        if (xSemaphoreTake(s_ops_mtx, 0) != pdTRUE)
            continue;

        if (!sd_storage_is_ready() || as11_ble_is_gap_busy() || ble_gap_conn_active()) {
            xSemaphoreGive(s_ops_mtx);
            continue;
        }

        if (do_scan(4) != ESP_OK) {
            xSemaphoreGive(s_ops_mtx);
            continue;
        }

        /* Select the paired device from scan results (#302).  Matches by
         * stored MAC, saved BLE name, or 4-digit serial suffix.  Never
         * falls back to an unrelated device. */
        int idx = (s_scan_count > 0) ? find_paired_in_scan() : -1;
        if (idx < 0) {
            if (s_scan_count > 0) {
                ESP_LOGD(TAG, "paired ring (%s / '%s') not in %d scan result(s) — ignoring other device(s)",
                         s_paired_addr, s_ble_name, s_scan_count);
            }
            if (s_probe_mode == OX_PROBE_LIVE_PPG && s_live_rec.resumable &&
                (xTaskGetTickCount() - s_live_rec.last_sample_tick) >= pdMS_TO_TICKS(LEGACY_LIVE_RESUME_WINDOW_MS)) {
                ESP_LOGI(TAG, "live PPG: ring absent past resume window (%ds) — finalizing %s",
                         LEGACY_LIVE_RESUME_WINDOW_MS / 1000, s_live_rec.recording_id);
                legacy_live_finalize_fallback(&s_live_rec);
                legacy_live_reset(&s_live_rec);
            }
            if (++s_absent_scans >= 3) {
                bool curfew_active = s_presence_served &&
                    (xTaskGetTickCount() - s_served_at) < pdMS_TO_TICKS(OX_END_WINDOW_MS);
                if (!curfew_active) {
                    if (s_ring_present)
                        ESP_LOGI(TAG, "ring gone — next appearance is a new sync window");
                    s_ring_present = false;
                    s_presence_served = false;
                    s_synced_this_idle = false;
                    s_pull_fail_count = 0;
                    s_connect_fail_count = 0;
                }
            }
            xSemaphoreGive(s_ops_mtx);
            continue;
        }
        s_absent_scans = 0;

        char cand_addr[18];
        addr_to_str(&s_scan[idx].addr, cand_addr, sizeof(cand_addr));
        if (s_paired_addr[0] != '\0' && strcmp(cand_addr, s_paired_addr) != 0) {
            ESP_LOGI(TAG, "paired addr %s not in scan; matched '%s' at %s (serial will be verified)",
                     s_paired_addr, s_scan[idx].name, cand_addr);
        }

        if (!s_ring_present) {
            ESP_LOGI(TAG, "ring present: '%s' rssi=%d",
                     s_scan[idx].name, s_scan[idx].rssi);
            s_ring_present = true;
        }

        if (s_presence_served) {
            if ((xTaskGetTickCount() - s_served_at) < pdMS_TO_TICKS(OX_END_WINDOW_MS)) {
                xSemaphoreGive(s_ops_mtx);
                continue;
            }
            ESP_LOGI(TAG, "watch: still advertising past END window — re-worn, resuming probes");
            s_presence_served = false;
            s_pull_fail_count = 0;
            s_connect_fail_count = 0;
        }

        /* Connect and probe */
        set_state(OX_STATUS_CONNECTING);

        if (do_connect_and_discover(&s_scan[idx].addr) != ESP_OK) {
            ESP_LOGW(TAG, "watch: connect failed: %s", s_error);
            do_disconnect();
            /* After repeated connect failures, apply a cooldown curfew
             * so the ring can power off and reset its BLE state.  Without
             * this, we hammer the ring every ~15s, keeping it awake and
             * stuck in a bad state indefinitely. */
            if (++s_connect_fail_count >= OX_CONNECT_MAX_RETRIES) {
                if (s_probe_mode == OX_PROBE_LIVE_PPG && s_live_rec.resumable) {
                    ESP_LOGW(TAG, "live PPG: connect failed %d times while resuming — continuing retries",
                             s_connect_fail_count);
                } else {
                    ESP_LOGW(TAG, "connect failed %d times — curfew %ds (let ring reset)",
                             s_connect_fail_count, OX_END_WINDOW_MS / 1000);
                    s_presence_served = true;
                    s_served_at = xTaskGetTickCount();
                }
                s_connect_fail_count = 0;
            }
            set_state(OX_STATUS_PAIRED);
            xSemaphoreGive(s_ops_mtx);
            continue;
        }
        s_connect_fail_count = 0;

        /* Wait for take-off (CMD_RT_PARAM 0x17) instead of assuming every
         * advertising Gen1 ring is in Standby: some Gen1 rings advertise
         * continuously while worn, which previously caused repeated file-list
         * polls and latched s_synced_this_idle=true before the night ended. */

        if (s_probe_mode == OX_PROBE_LIVE_PPG) {
            /* ── Live PPG mode (Gen1 Oxy 0x17 + 0x1C) ──────────────── */
            legacy_negotiate_fast_link();

            bool live_off_finger = false;
            int consec_err = 0;
            int off_finger_streak = 0;
            s_live_rec.last_life_ms = legacy_live_now_ms();
            s_live_rec.sec_ppg_cnt = 0;
            legacy_sched_t sched;
            legacy_match_reset(&s_match);
            legacy_sched_reset(&sched, esp_timer_get_time(), !s_live_rec.raw_ppg_unsupported);
            memset(&s_use, 0, sizeof(s_use));
            legacy_use_start(&s_use, esp_timer_get_time());

            while (s_paired && s_probe_mode == OX_PROBE_LIVE_PPG &&
                   s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
                legacy_log_use();
                legacy_action_t todo = legacy_sched_next(&sched, esp_timer_get_time());
                if (todo.what == LEGACY_DO_WAIT) {
                    /* whole ticks, at least one, and not too long to notice a stop */
                    int64_t ms = (todo.until_us - esp_timer_get_time() + 999) / 1000;
                    vTaskDelay(pdMS_TO_TICKS((uint32_t)(ms > 100 ? 100 : ms > 0 ? ms : 0)) + 1);
                    continue;
                }

                if (todo.what == LEGACY_DO_VITALS) {
                    uint8_t spo2 = 0, bat = 0, motion = 0, pi_raw = 0, st_b = 0;
                    uint16_t hr = 0;
                    int pstat = legacy_poll_rt_param(&spo2, &hr, &bat, &motion, &pi_raw, &st_b);
                    legacy_sched_complete(&sched, &s_last_req);
                    legacy_use_add(&s_use, &s_last_req);
                    if (pstat < 0) {
                        if (++consec_err >= 3 || s_conn_handle == BLE_HS_CONN_HANDLE_NONE)
                            break;
                        continue;
                    }
                    consec_err = 0;

                    if (pstat == 1) {
                        if ((s_live_rec.metrics_rows > 0 || s_live_rec.raw_sample_idx > 0) &&
                            ++off_finger_streak < LEGACY_LIVE_OFF_FINGER_DEBOUNCE) {
                            if (off_finger_streak == 1) {
                                ESP_LOGI(TAG, "live PPG: off-finger detected — debouncing %ds before finalizing",
                                         LEGACY_LIVE_OFF_FINGER_DEBOUNCE);
                            }
                            sched.raw_on = false;
                            continue;
                        }
                        live_off_finger = true;
                        break;
                    }

                    off_finger_streak = 0;
                    sched.raw_on = !s_live_rec.raw_ppg_unsupported;
                    s_synced_this_idle = false;
                    bool v_ok = ox_live_vitals_valid(spo2, hr);

                    ox_live_row_action_t act = ox_live_eval_row(
                        legacy_live_state(&s_live_rec), v_ok, s_live_rec.sec_ppg_cnt,
                        legacy_live_now_ms(), &s_live_rec.last_life_ms);
                    if (act == OX_LIVE_ROW_STANDBY) {
                        ESP_LOGW(TAG, "live PPG: no valid vitals or PPG — entering standby");
                        live_off_finger = true;
                        break;
                    }
                    if (act == OX_LIVE_ROW_WARMING) {
                        s_live_rec.sec_ppg_cnt = 0;
                        set_state(OX_STATUS_MONITORING);
                    } else if (!s_live_rec.active) {
                        esp_err_t oe = legacy_live_open_or_resume(&s_live_rec);
                        if (oe == ESP_ERR_INVALID_STATE) {
                            s_live_rec.sec_ppg_cnt = 0;
                            continue;
                        }
                        if (oe != ESP_OK) {
                            break;
                        }
                        legacy_use_start(&s_use, esp_timer_get_time());
                    }

                    if (s_live_rec.active) {
                        set_state(OX_STATUS_RECORDING_PPG);
                        struct timeval tv;
                        gettimeofday(&tv, NULL);
                        fprintf(s_live_rec.f_metrics,
                                "%lld.%06ld,%lu,%u,%u,%u,%u,%u,0,%u,%u,%u\n",
                                (long long)tv.tv_sec, (long)tv.tv_usec,
                                (unsigned long)s_live_rec.metrics_rows,
                                (unsigned)(st_b & 0x01u), 1u,
                                (unsigned)spo2, (unsigned)hr,
                                (unsigned)motion, (unsigned)pi_raw,
                                (unsigned)bat,
                                (unsigned)(s_live_rec.sec_ppg_cnt > 65535u ? 65535u : s_live_rec.sec_ppg_cnt));
                        s_live_rec.sec_ppg_cnt = 0;
                        s_live_rec.metrics_rows++;
                        if (v_ok) s_live_rec.valid_metrics_rows++;
                        s_live_rec.last_sample_tick = xTaskGetTickCount();
                        if ((s_live_rec.metrics_rows % 10) == 0) {
                            fflush(s_live_rec.f_metrics);
                            if (ferror(s_live_rec.f_metrics)) {
                                ESP_LOGE(TAG, "live PPG SD metrics error — closing files");
                                legacy_live_pause(&s_live_rec);
                                break;
                            }
                        }
                    }
                    continue;
                }

                int drc = legacy_ask_raw(&s_live_rec);
                legacy_sched_complete(&sched, &s_last_req);
                legacy_use_add(&s_use, &s_last_req);
                if (s_live_rec.raw_ppg_unsupported) sched.raw_on = false;
                if (drc == -2) {
                    legacy_live_pause(&s_live_rec);
                    break;
                }
                if (drc < 0) {
                    if (++consec_err >= 3 || s_conn_handle == BLE_HS_CONN_HANDLE_NONE)
                        break;
                    continue;
                }
                consec_err = 0;
            }

            legacy_live_pause(&s_live_rec);
            if (!live_off_finger) {
                /* BLE drop or error while worn: keep s_live_rec.resumable so we
                 * reconnect and resume into the same .ppg.gz file. */
                do_disconnect();
                set_state(OX_STATUS_PAIRED);
                xSemaphoreGive(s_ops_mtx);
                continue;
            }
            /* Live PPG mode is live-only: skip post-session VLD3 pulls,
             * disconnect immediately, and publish 6-ch SNTv4 (with PI%). */
            do_disconnect();
            if (s_live_rec.metrics_rows > 0 || s_live_rec.raw_sample_idx > 0) {
                if (legacy_live_finalize_fallback(&s_live_rec)) {
                    s_synced_this_idle = true;
                }
            } else {
                ESP_LOGI(TAG, "watch: ring off-finger (live PPG standby)");
            }
            legacy_live_reset(&s_live_rec);
            s_presence_served = true;
            s_served_at = xTaskGetTickCount();
            s_pull_fail_count = 0;
            set_state(OX_STATUS_PAIRED);
            xSemaphoreGive(s_ops_mtx);
            continue;
        }
        bool was_worn = false;
        bool off_confirmed = false;
        int consec_err = 0;
        bool link_lost = false;
        while (s_paired && s_probe_mode == OX_PROBE_PERSISTENT &&
               s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            uint8_t spo2 = 0, bat = 0, motion = 0, pi_raw = 0, st_b = 0;
            uint16_t hr = 0;
            int pstat = legacy_poll_rt_param(&spo2, &hr, &bat, &motion, &pi_raw, &st_b);
            if (pstat == 1) {
                off_confirmed = true;
                break;
            }
            if (pstat == 0) {
                consec_err = 0;
                was_worn = true;
                s_synced_this_idle = false;
                set_state(OX_STATUS_MONITORING);
                for (int w = 0;
                     w < LEGACY_PERSISTENT_POLL_MS && s_paired &&
                     s_probe_mode == OX_PROBE_PERSISTENT &&
                     s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
                     w += 500) {
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
                    ESP_LOGI(TAG, "watch: persistent connection dropped — will reconnect");
                    link_lost = true;
                    break;
                }
                continue;
            }
            if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
                link_lost = true;
                break;
            }
            if (!was_worn) {
                /* Ring may not support CMD_RT_PARAM (0x17); fail-open to file pull. */
                ESP_LOGI(TAG, "watch: CMD_RT_PARAM (0x17) unavailable — proceeding to file pull");
                break;
            }
            if (++consec_err >= 3) {
                ESP_LOGW(TAG, "watch: 0x17 error x3 while worn — dropping connection");
                link_lost = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        if (link_lost || !s_paired || s_probe_mode != OX_PROBE_PERSISTENT) {
            do_disconnect();
            set_state(OX_STATUS_PAIRED);
            xSemaphoreGive(s_ops_mtx);
            continue;
        }

        if (s_synced_this_idle && !was_worn && off_confirmed) {
            ESP_LOGI(TAG, "watch: ring off-finger / charging (already synced) — standby");
            do_disconnect();
            s_presence_served = true;
            s_served_at = xTaskGetTickCount();
            set_state(OX_STATUS_PAIRED);
            xSemaphoreGive(s_ops_mtx);
            continue;
        }

        bool pulled_any = false;
        bool reworn = false;
        bool pull_ok = legacy_try_off_finger_pull(cand_addr, &pulled_any,
                                                  was_worn, off_confirmed, &reworn);
        if (!pull_ok && !reworn && s_paired) {
            ESP_LOGI(TAG, "watch: off-finger pull interrupted — reconnecting once to pull ring file");
            do_disconnect();
            vTaskDelay(pdMS_TO_TICKS(1500));
            if (s_paired && do_connect_and_discover(&s_scan[idx].addr) == ESP_OK) {
                pull_ok = legacy_try_off_finger_pull(cand_addr, &pulled_any,
                                                     false, off_confirmed, &reworn);
            }
        }

        do_disconnect();

        if (reworn) {
            s_synced_this_idle = false;
            set_state(OX_STATUS_PAIRED);
            xSemaphoreGive(s_ops_mtx);
            continue;
        }

        if (pull_ok) {
            s_presence_served = true;
            if (pulled_any || off_confirmed)
                s_synced_this_idle = true;
            s_served_at = xTaskGetTickCount();
            s_pull_fail_count = 0;
            ESP_LOGI(TAG, "sync window served — no reconnect; ring powers off on its own");
        } else if (!s_presence_served) {
            /* Pull failed.  Retry quickly while the ring is still advertising
             * (it advertises for ~19s per cycle).  After OX_PULL_MAX_FAST_RETRIES
             * consecutive failures, apply the 130-second curfew so the ring can
             * power off and conserve battery between advertising cycles. */
            if (++s_pull_fail_count < OX_PULL_MAX_FAST_RETRIES) {
                ESP_LOGW(TAG, "sync incomplete — fast retry %d/%d (ring still advertising)",
                         s_pull_fail_count, OX_PULL_MAX_FAST_RETRIES);
            } else {
                s_presence_served = true;
                s_served_at = xTaskGetTickCount();
                ESP_LOGW(TAG, "sync incomplete after %d retries — curfew %ds (let ring rest)",
                         s_pull_fail_count, OX_END_WINDOW_MS / 1000);
            }
        }
        set_state(OX_STATUS_PAIRED);

        xSemaphoreGive(s_ops_mtx);
    }
}

/* ── Public API (driver vtable) ────────────────────────────────────── */
static void legacy_init(void)
{
    if (s_initialized) return;
    s_initialized = true;
    s_state_mtx = xSemaphoreCreateMutex();
    s_ops_mtx   = xSemaphoreCreateMutex();
    s_op_sem    = xSemaphoreCreateBinary();
    s_conn_sem  = xSemaphoreCreateBinary();
    s_resp_sem  = xSemaphoreCreateBinary();
    s_scan_done = xSemaphoreCreateBinary();
    if (!s_state_mtx || !s_ops_mtx || !s_op_sem || !s_conn_sem ||
        !s_resp_sem || !s_scan_done)
        return;

    s_scan = heap_caps_malloc(sizeof(struct ox_scan_result) * OX_SCAN_MAX,
                              MALLOC_CAP_SPIRAM);
    s_resp_buf = heap_caps_malloc(LEGACY_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_resp_payload = heap_caps_malloc(LEGACY_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_tx_frame_buf = heap_caps_malloc(LEGACY_MAX_FRAME, MALLOC_CAP_SPIRAM);
    if (!s_scan || !s_resp_buf || !s_resp_payload || !s_tx_frame_buf) {
        ESP_LOGE(TAG, "init: failed to allocate PSRAM buffers");
        return;
    }

    load_paired_from_nvs();
    ox_store_ensure_dirs();
    if (sd_storage_is_ready()) oximetry_canonical_ensure_dirs();

    if (s_paired)
        set_state(OX_STATUS_PAIRED);

    TaskHandle_t h = psram_task_create(pull_task, "ox_leg_pull", 16384, NULL, 3,
                                       tskNO_AFFINITY, NULL, NULL);
    if (!h) {
        ESP_LOGW(TAG, "failed to create pull task");
    }
}

static esp_err_t legacy_scan(int timeout_sec)
{
    if (!as11_ble_is_host_ready())
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_ops_mtx, 0) != pdTRUE)
        return ESP_ERR_INVALID_STATE;

    s_scan_count = 0;
    set_state(OX_STATUS_SCANNING);

    struct ble_gap_disc_params dp = {
        .itvl = 96,
        .window = 96,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,
    };

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(BLE_ADDR_RANDOM, &own_addr_type);
    if (rc != 0) own_addr_type = as11_ble_get_own_addr_type();

    rc = ble_gap_disc(own_addr_type,
                      timeout_sec * 1000, &dp, gap_event, NULL);
    if (rc != 0) {
        set_error("scan start failed: %d", rc);
        xSemaphoreGive(s_ops_mtx);
        return ESP_FAIL;
    }

    xSemaphoreTake(s_scan_done, pdMS_TO_TICKS((timeout_sec + 2) * 1000));

    if (s_paired)
        set_state(OX_STATUS_PAIRED);
    else
        set_state(OX_STATUS_IDLE);

    xSemaphoreGive(s_ops_mtx);
    return ESP_OK;
}

static cJSON *legacy_get_scan_results(void)
{
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < s_scan_count; i++) {
        cJSON *e = cJSON_CreateObject();
        char addr_str[18];
        addr_to_str(&s_scan[i].addr, addr_str, sizeof(addr_str));
        cJSON_AddStringToObject(e, "addr", addr_str);
        cJSON_AddStringToObject(e, "name", s_scan[i].name);
        cJSON_AddNumberToObject(e, "rssi", s_scan[i].rssi);
        cJSON_AddStringToObject(e, "type", "legacy");
        cJSON_AddItemToArray(arr, e);
    }
    return arr;
}

static esp_err_t legacy_pair(const char *addr_str)
{
    if (!as11_ble_is_host_ready())
        return ESP_ERR_INVALID_STATE;

    struct pair_arg *pa = calloc(1, sizeof(*pa));
    if (!pa) return ESP_ERR_NO_MEM;
    strlcpy(pa->addr_str, addr_str, sizeof(pa->addr_str));

    /* Look up the BLE advertised name from the last scan results. */
    for (int i = 0; i < s_scan_count; i++) {
        char scan_addr[24];
        addr_to_str(&s_scan[i].addr, scan_addr, sizeof(scan_addr));
        if (strcmp(scan_addr, addr_str) == 0) {
            strlcpy(pa->ble_name, s_scan[i].name, sizeof(pa->ble_name));
            break;
        }
    }

    TaskHandle_t h = psram_task_create(pair_task, "ox_leg_pair", 12288, pa, 5,
                                       tskNO_AFFINITY, NULL, NULL);
    if (!h) {
        free(pa);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void legacy_forget(void)
{
    s_paired = false;
    s_presence_served = false;
    s_synced_this_idle = false;
    s_pull_fail_count = 0;
    s_connect_fail_count = 0;
    s_force_write_no_rsp = false;
    ESP_LOGI(TAG, "unpaired ring '%s' (serial=%s)", s_ble_name, s_serial);
    s_serial[0] = '\0';
    s_firmware[0] = '\0';
    s_name_prefix[0] = '\0';
    s_ble_name[0] = '\0';
    s_paired_addr[0] = '\0';

    nvs_writer_run(do_erase_nvs, NULL);
    ox_store_delete_paired();

    set_state(OX_STATUS_IDLE);
}

static const char *legacy_get_status(void)
{
    return s_status;
}

static const char *legacy_get_error(void)
{
    return s_error;
}

static bool legacy_is_paired(void)
{
    return s_paired;
}

static cJSON *legacy_get_paired_info(void)
{
    if (!s_paired) return NULL;
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "serial", s_serial);
    if (s_firmware[0]) cJSON_AddStringToObject(info, "firmware", s_firmware);
    if (s_name_prefix[0]) cJSON_AddStringToObject(info, "name_prefix", s_name_prefix);
    if (s_ble_name[0]) cJSON_AddStringToObject(info, "ble_name", s_ble_name);
    if (s_paired_addr[0]) cJSON_AddStringToObject(info, "addr", s_paired_addr);
    cJSON_AddStringToObject(info, "driver", "wellue_legacy");
    return info;
}

static ox_probe_mode_t legacy_get_probe_mode(void)
{
    return s_probe_mode;
}

static esp_err_t legacy_set_probe_mode(ox_probe_mode_t mode)
{
    if (mode != OX_PROBE_PERSISTENT && mode != OX_PROBE_LIVE_PPG)
        return ESP_ERR_INVALID_ARG;
    if (mode == s_probe_mode)
        return ESP_OK;
    s_probe_mode = mode;
    ESP_LOGI(TAG, "probe mode set to %s",
             mode == OX_PROBE_LIVE_PPG ? "live_ppg" : "persistent");
    return ESP_OK;
}

const ox_driver_ops_t legacy_driver_ops = {
    .init             = legacy_init,
    .scan             = legacy_scan,
    .get_scan_results = legacy_get_scan_results,
    .pair             = legacy_pair,
    .forget           = legacy_forget,
    .get_status       = legacy_get_status,
    .get_error        = legacy_get_error,
    .is_paired        = legacy_is_paired,
    .get_paired_info  = legacy_get_paired_info,
    .get_probe_mode   = legacy_get_probe_mode,
    .set_probe_mode   = legacy_set_probe_mode,
};
