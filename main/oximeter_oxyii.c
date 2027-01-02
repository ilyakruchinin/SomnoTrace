/*
 * SomnoTrace - O2 Ring (OxyII) BLE protocol codec and session
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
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
 * Clean-room OxyII BLE protocol for Wellue O2 Ring S / SleepHQ O2 Ring Pro.
 * See spec/0003-o2ring-ble-sync.md.
 */

#include "oximeter.h"
#include "oximeter_internal.h"
#include "oximetry_live_guard.h"
#include "ox_link_stats.h"
#include "sd_storage.h"
#include "as11_ble.h"
#include "psram_task.h"
#include "nvs_writer.h"
#include "oximetry_canonical.h"
#include "time_sync.h"
#include "upload_sched.h"
#include "log_stream.h"
#include "oxyii_codec.h"
#include "oxyii_trailer.h"
#include "oximetry_time.h"
#include "ppg_writer.h"
#include "snt4_gzip.h"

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
#include <mbedtls/aes.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "nimble/nimble_port.h"
#include "host/ble_hs.h"
#include "host/util/util.h"

static const char *TAG = "ox_oxyii";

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
bool ox_store_promote(const char *serial, const char *name);
void ox_store_part_remove(const char *name);

/* ── OxyII protocol constants ──────────────────────────────────────── */
#define OXYII_MAX_FRAME    OXYII_MAX_FRAME_LEN

#define OP_GET_CONFIG      0x00
#define OP_LIVE_B          0x04
#define OP_RT_PPG          0x05
#define OP_SETUP           0x10
#define OP_AUTO_PARAM      0x11
#define OP_AUTO_PPG        0x13
#define OP_AUTO_ACC        0x14
#define OP_SET_UTC_TIME    0xC0
#define OP_GET_INFO        0xE1
#define OP_RESET           0xE2  /* soft reset (vendor SDK "reset"); NOT 0xE3/0xEE */
#define OP_GET_BATTERY     0xE4
#define OP_GET_FILE_LIST   0xF1
#define OP_READ_FILE_START 0xF2
#define OP_READ_FILE_DATA  0xF3
#define OP_READ_FILE_END   0xF4
#define OP_AUTH            0xFF

#define MFG_OXYII          0xF34E
#define MFG_RECORDING      0x036F

/* LEPUCLOUD_MD5 is defined in oxyii_codec.c (declared in oxyii_codec.h). */

/* OxyII GATT UUIDs (128-bit, stored little-endian for NimBLE) */
static const ble_uuid128_t OXYII_SVC_UUID =
    BLE_UUID128_INIT(0x48, 0x12, 0xd0, 0x41, 0x29, 0x4e, 0x1b, 0x83,
                     0xf9, 0x98, 0x4b, 0xa1, 0x01, 0x00, 0xfb, 0xe8);
static const ble_uuid128_t OXYII_WRITE_UUID =
    BLE_UUID128_INIT(0x48, 0x12, 0xd0, 0x41, 0x29, 0x4e, 0x1b, 0x83,
                     0xf9, 0x98, 0x4b, 0xa1, 0x02, 0x00, 0xfb, 0xe8);
static const ble_uuid128_t OXYII_NOTIFY_UUID =
    BLE_UUID128_INIT(0x48, 0x12, 0xd0, 0x41, 0x29, 0x4e, 0x1b, 0x83,
                     0xf9, 0x98, 0x4b, 0xa1, 0x03, 0x00, 0xfb, 0xe8);

/* The frame codec (oxyii_crc8, oxyii_encode, oxyii_try_decode) lives in
 * oxyii_codec.c, where scripts/oxyii_codec_test.c can reach it. */

/* Forward declaration for auth payload derivation */
static char s_serial[32];

/* O2Ring fw 2D010004 rejects an AUTH key built from the serial prefix (16-byte
 * reply) but accepts the "0000" form used before the serial is known. */
static bool s_auth_no_serial = false;
/* AES-128 session encryption state (OxyII Gen2 newer fw) */
static bool s_encrypted = false;
static uint8_t s_session_key[16];
static mbedtls_aes_context s_aes_enc;
static mbedtls_aes_context s_aes_dec;

static void oxyii_crypto_reset(void)
{
    if (s_encrypted) {
        mbedtls_aes_free(&s_aes_enc);
        mbedtls_aes_free(&s_aes_dec);
        s_encrypted = false;
    }
    memset(s_session_key, 0, sizeof(s_session_key));
}

/* Encrypt payload using AES-128-ECB with PKCS7 padding into out.
 * out_cap must be at least ((in_len / 16) + 1) * 16.
 * Returns padded ciphertext length on success, or -1 on error. */
static int oxyii_aes_encrypt(const uint8_t *in, int in_len,
                             uint8_t *out, int out_cap)
{
    if (!s_encrypted) return -1;
    int pad = 16 - (in_len % 16);
    int padded_len = in_len + pad;
    if (padded_len > out_cap) return -1;

    uint8_t block[16];
    for (int off = 0; off < padded_len; off += 16) {
        for (int i = 0; i < 16; i++) {
            int src_idx = off + i;
            if (src_idx < in_len)
                block[i] = in[src_idx];
            else
                block[i] = (uint8_t)pad;
        }
        mbedtls_aes_crypt_ecb(&s_aes_enc, MBEDTLS_AES_ENCRYPT, block, out + off);
    }
    return padded_len;
}

/* Decrypt payload in-place using AES-128-ECB with PKCS7 unpadding.
 * in_out buffer contains ciphertext of length in_len (multiple of 16).
 * Decrypts in-place block-by-block and validates PKCS7 padding.
 * Returns unpadded plaintext length on success, or -1 on error. */
static int oxyii_aes_decrypt_inplace(uint8_t *in_out, int in_len)
{
    if (!s_encrypted || in_len <= 0 || (in_len % 16) != 0)
        return -1;

    for (int off = 0; off < in_len; off += 16) {
        mbedtls_aes_crypt_ecb(&s_aes_dec, MBEDTLS_AES_DECRYPT,
                              in_out + off, in_out + off);
    }

    uint8_t pad = in_out[in_len - 1];
    if (pad < 1 || pad > 16 || pad > in_len)
        return -1;
    for (int i = 0; i < pad; i++) {
        if (in_out[in_len - 1 - i] != pad)
            return -1;
    }
    return in_len - pad;
}

/* ── Auth payload ──────────────────────────────────────────────────── */
/* Derive session key and XOR with LEPUCLOUD_MD5 to produce auth payload. */
static void oxyii_auth_payload(uint8_t *out16)
{
    /* The derivation is oxyii_auth_payload_for() in oxyii_codec.c, which
     * takes the serial and time as arguments so the #177 known-answer
     * vectors can test it.  time_t was only ever used for its low 32
     * bits here, so the cast changes no byte. */
    oxyii_auth_payload_for(s_auth_no_serial ? NULL : s_serial,
                           (uint32_t)time(NULL), out16);
}

/* ── SET_UTC_TIME payload (8 bytes) ────────────────────────────────── */
static void oxyii_time_payload(uint8_t *out8)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    out8[0] = (tm.tm_year + 1900) & 0xFF;
    out8[1] = ((tm.tm_year + 1900) >> 8) & 0xFF;
    out8[2] = tm.tm_mon + 1;
    out8[3] = tm.tm_mday;
    out8[4] = tm.tm_hour;
    out8[5] = tm.tm_min;
    out8[6] = tm.tm_sec;
    out8[7] = 0x00;
}

/* ── READ_FILE_START payload (20 bytes) ────────────────────────────── */
static void oxyii_file_start_payload(uint8_t *out20, const char *name)
{
    memset(out20, 0, 20);
    size_t n = strlen(name);
    if (n > 16) n = 16;
    memcpy(out20, name, n);
    /* bytes 16..19: file type = 0 */
}

/* ── READ_FILE_DATA payload (4 bytes) ──────────────────────────────── */
static void oxyii_file_data_payload(uint8_t *out4, uint32_t offset)
{
    out4[0] = offset & 0xFF;
    out4[1] = (offset >> 8) & 0xFF;
    out4[2] = (offset >> 16) & 0xFF;
    out4[3] = (offset >> 24) & 0xFF;
}

/* ── Module state ──────────────────────────────────────────────────── */
#define OX_SCAN_MAX 16

struct ox_scan_result {
    ble_addr_t addr;
    char name[32];
    int rssi;
    uint16_t mfg;
};

/* Argument passed to pair_task (must be freed by the task). */
struct pair_arg {
    char addr_str[24];
    char ble_name[40];
};

static SemaphoreHandle_t s_state_mtx;
static SemaphoreHandle_t s_ops_mtx;     /* serialise BLE ops (scan/pair/pull) */
static SemaphoreHandle_t s_op_sem;      /* GATT op completion */
static SemaphoreHandle_t s_conn_sem;    /* connect completion */
static SemaphoreHandle_t s_resp_sem;    /* notification response */
static SemaphoreHandle_t s_scan_done;
static volatile int s_op_status;
static volatile int s_conn_status;
static bool s_initialized;

static char s_status[24] = OX_STATUS_IDLE;
static char s_error[128];

/* Paired ring info (loaded from NVS at init) */
static char s_firmware[16];
static char s_name_prefix[16];
static char s_ble_name[40];      /* BLE advertised name (e.g. "SHQO2Pro 0897") */
static char s_paired_addr[18];
static volatile bool s_paired = false;
/* Set once the paired ring stops answering unauthenticated LIVE_B but answers
 * after OP_AUTH (seen on O2Ring fw 2D010004). Persistent-mode reconnects then
 * log in up front instead of polling unauthenticated. */
static bool s_live_b_needs_auth = false;
static bool s_presence_served = false;
static bool s_synced_this_idle = false;
static bool s_ring_present = false;
static int64_t s_ring_drift_ms = 0;
static bool s_ring_drift_valid = false;
static bool s_ring_rtc_reset = false;
static TickType_t s_served_at;
static int s_f1_fail_count = 0;  /* consecutive F1 timeouts in this sync window */
static int s_pull_fail_count = 0;   /* consecutive failed pulls in this presence */
static int s_connect_fail_count = 0; /* consecutive connect failures in this presence */
#define OX_PULL_MAX_FAST_RETRIES 3  /* quick retries before applying curfew */
#define OX_CONNECT_MAX_RETRIES 3   /* connect failures before cooldown curfew */
static volatile ox_probe_mode_t s_probe_mode = OX_PROBE_PERSISTENT;

/* Measured: END powers off ~120s after take-off IF no one connects.
 * Any GATT connection resets that timer. Pull happens inside the
 * window, so after a pull: never reconnect while the advert lasts.
 * Continued advertising after pull+130s triggers a wear-state check; it is
 * not by itself evidence that the ring is being worn. */
#define OX_END_WINDOW_MS  130000
#define OX_F1_MAX_RETRIES 3      /* give up on F1 after N consecutive timeouts */

/* Some rings (seen on SHQO2Pro fw 2D010003) ignore F1 for the whole END
 * window after an overnight recording, but serve it on the first try
 * after a power cycle.  When F1 is still refused after OX_F1_MAX_RETRIES
 * attempts, send a soft reset (0xE2, the vendor SDK's "reset"; distinct
 * from 0xE3 factory reset and 0xEE power-off) and pull again after the
 * ring restarts.  At most one reset per OX_F1_RESET_GUARD_MS so a ring
 * that still refuses F1 after the reset can never be put into a reset loop. */
#define OX_F1_RESET_ENABLED   1
#define OX_F1_RESET_GUARD_MS  (10 * 60 * 1000)
static TickType_t s_f1_reset_at = 0;    /* 0 = never sent */
static bool s_f1_reset_pending = false; /* reset sent, no file list served since */

/* Persistent-mode polling: one held connection, unauthenticated LIVE_B.
 * See .ai/OXIMETRY2.md for the experiment that established this value. */
#define OX_PERSISTENT_POLL_MS       10000
#define OX_LIVE_PPG_POLL_MS         1000
#define OX_OXYII_PPG_PKT_CAP        102
#define OX_OXYII_PPG_MAX_DRAIN      8
#define OX_OXYII_PPG_FIFO           600   /* samples that the ring keeps for 0x05 */
#define OX_LIVE_OFF_FINGER_DEBOUNCE 12
#define OX_LIVE_RESUME_WINDOW_MS    (30 * 60 * 1000)
#define OX_LIVE_MIN_FREE_BYTES      (10ULL * 1024ULL * 1024ULL)
#define OX_LIVE_ACTIVE_MARKER       SD_PPG_DIR "/.active.json"
#define OX_AUTO_MASK_PPG_ACC        0x0Du  /* PARAM(0x11) | PPG(0x13) | ACC(0x14) */
#define OX_AUTO_Q_SLOTS             16
#define OX_AUTO_SLOT_MAX            1024

typedef struct {
    uint8_t  op;
    uint16_t len;
    int64_t  rx_us;
    uint8_t  data[OX_AUTO_SLOT_MAX];
} oxyii_auto_slot_t;

/* BLE connection state */
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_connect_event_handle = BLE_HS_CONN_HANDLE_NONE; /* saved in CONNECT event before DISCONNECT can overwrite */
static volatile bool s_connecting = false;
static uint16_t s_negotiated_mtu = 23;  /* updated by on_mtu / BLE_GAP_EVENT_MTU */
static uint16_t s_write_handle;
static uint16_t s_notify_handle;
static uint16_t s_cccd_handle;
static uint16_t s_svc_start, s_svc_end;
static uint8_t s_seq = 0;

/* Scan state */
static struct ox_scan_result *s_scan;
static int s_scan_count;

/* Notification/TX buffers — PSRAM-allocated at init (shared under s_ops_mtx) */
static uint8_t *s_resp_buf;
static int s_resp_len;
static uint8_t s_resp_opcode;
static uint8_t *s_resp_payload;
static int s_resp_payload_len;
static uint8_t *s_rx_scratch;
static uint8_t *s_tx_enc_buf;
static uint8_t *s_tx_frame_buf;
static oxyii_auto_slot_t *s_auto_q;
static volatile uint8_t s_auto_head;
static volatile uint8_t s_auto_tail;
static portMUX_TYPE s_auto_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_auto_stream_active = false;
static volatile bool s_rx_reset_req = false;
/* Lost and late data of the live stream, for the log only. */
static EXT_RAM_BSS_ATTR ox_link_stats_t s_link;

static void auto_q_reset(void)
{
    portENTER_CRITICAL(&s_auto_mux);
    s_auto_head = 0;
    s_auto_tail = 0;
    portEXIT_CRITICAL(&s_auto_mux);
}

static void auto_q_push(uint8_t op, const uint8_t *data, int len)
{
    if (!s_auto_q || len < 0) return;
    if (len > OX_AUTO_SLOT_MAX) {
        s_link.now.q_full++;
        return;
    }
    uint8_t h = s_auto_head;
    uint8_t next = (uint8_t)((h + 1u) % OX_AUTO_Q_SLOTS);
    portENTER_CRITICAL(&s_auto_mux);
    bool full = (next == s_auto_tail);
    portEXIT_CRITICAL(&s_auto_mux);
    if (full) {
        s_link.now.q_full++;
        if (op == OP_AUTO_PPG && len >= 2)
            s_link.now.q_full_ppg += (uint32_t)data[0] | ((uint32_t)data[1] << 8);
        return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    oxyii_auto_slot_t *sl = &s_auto_q[h];
    sl->op = op;
    sl->len = (uint16_t)len;
    sl->rx_us = (int64_t)tv.tv_sec * 1000000LL + (int64_t)tv.tv_usec;
    if (len > 0) memcpy(sl->data, data, (size_t)len);
    portENTER_CRITICAL(&s_auto_mux);
    s_auto_head = next;
    portEXIT_CRITICAL(&s_auto_mux);
}

static bool auto_q_pop(oxyii_auto_slot_t *out)
{
    if (!s_auto_q || !out) return false;
    portENTER_CRITICAL(&s_auto_mux);
    uint8_t t = s_auto_tail;
    bool empty = (t == s_auto_head);
    portEXIT_CRITICAL(&s_auto_mux);
    if (empty) return false;
    *out = s_auto_q[t];
    portENTER_CRITICAL(&s_auto_mux);
    s_auto_tail = (uint8_t)((t + 1u) % OX_AUTO_Q_SLOTS);
    portEXIT_CRITICAL(&s_auto_mux);
    return true;
}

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
    ESP_LOGE(TAG, "error: %s", s_error);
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

static bool name_is_oxyii(const char *name)
{
    if (!name || !name[0]) return false;
    char up[32];
    int i;
    for (i = 0; i < 31 && name[i]; i++)
        up[i] = toupper((unsigned char)name[i]);
    up[i] = '\0';
    return strncmp(up, "S8-AW", 5) == 0 ||
           strncmp(up, "SHQO2PRO", 8) == 0;
}

static void addr_to_str(const ble_addr_t *a, char *out, size_t outsz)
{
    static const char hex[] = "0123456789abcdef";
    if (!a || !out || outsz < 18) return;
    for (int i = 5, p = 0; i >= 0; i--) {
        out[p++] = hex[(a->val[i] >> 4) & 0x0F];
        out[p++] = hex[a->val[i] & 0x0F];
        if (i > 0) out[p++] = ':';
        else       out[p]   = '\0';
    }
}

static bool parse_addr(const char *str, ble_addr_t *out)
{
    unsigned int v[6];
    int n = sscanf(str, "%x:%x:%x:%x:%x:%x",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    if (n != 6) return false;
    out->val[5] = v[0]; out->val[4] = v[1]; out->val[3] = v[2];
    out->val[2] = v[3]; out->val[1] = v[4]; out->val[0] = v[5];
    /* Static random addresses have the top two bits of the most-significant
     * byte set (0xC0 mask).  O2 Ring uses a static random address. */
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

/* Handle notification: accumulate and try to decode one or more frames. */
static void handle_notify_rx(const uint8_t *data, int len)
{
    if (!s_resp_buf || !s_rx_scratch || !s_resp_payload || len <= 0) return;
    if (s_rx_reset_req) {
        s_rx_reset_req = false;
        s_resp_len = 0;
    }
    if (s_resp_len + len > OXYII_MAX_FRAME) {
        ESP_LOGW(TAG, "notify overflow: resp_len=%d + %d > %d",
                 s_resp_len, len, OXYII_MAX_FRAME);
        s_link.now.overflow++;
        s_resp_len = 0;
        if (len > OXYII_MAX_FRAME) return;
    }
    memcpy(s_resp_buf + s_resp_len, data, len);
    s_resp_len += len;

    while (s_resp_len > 0) {
        uint8_t op = 0, flag = 0, seq = 0;
        int plen = 0;
        int rc = oxyii_try_decode(s_resp_buf, s_resp_len, &op, &flag, &seq,
                                  s_rx_scratch, &plen, OXYII_MAX_FRAME);
        if (rc > 0) {
            if (rc < s_resp_len)
                memmove(s_resp_buf, s_resp_buf + rc, (size_t)(s_resp_len - rc));
            s_resp_len -= rc;

            /* Decrypt payload in-place if session encryption is active and opcode is encrypted */
            if (s_encrypted && op != OP_AUTH && plen > 0 && (plen % 16) == 0) {
                int plain_len = oxyii_aes_decrypt_inplace(s_rx_scratch, plen);
                if (plain_len >= 0) {
                    plen = plain_len;
                } else {
                    s_link.now.bad_decrypt++;
                    ESP_LOGW(TAG, "response decrypt failed op=0x%02x (len=%d)", op, plen);
                }
            }

            if (s_auto_stream_active &&
                (op == OP_AUTO_PARAM || op == OP_AUTO_PPG || op == OP_AUTO_ACC)) {
                ox_link_seq(&s_link, OX_LINK_SEQ_ALL, seq);
                if (op == OP_AUTO_PPG) ox_link_seq(&s_link, OX_LINK_SEQ_PPG, seq);
                auto_q_push(op, s_rx_scratch, plen);
            } else {
                if (plen > 0) memcpy(s_resp_payload, s_rx_scratch, (size_t)plen);
                s_resp_opcode = op;
                s_resp_payload_len = plen;
                xSemaphoreGive(s_resp_sem);
            }
        } else if (rc == -2) {
            s_link.now.bad_frames++;
            int skip = 1;
            while (skip < s_resp_len && s_resp_buf[skip] != OXYII_LEAD)
                skip++;
            ESP_LOGD(TAG, "notify decode error (len=%d head=%02x %02x %02x %02x), skipping %d B",
                     s_resp_len,
                     s_resp_len > 0 ? s_resp_buf[0] : 0,
                     s_resp_len > 1 ? s_resp_buf[1] : 0,
                     s_resp_len > 2 ? s_resp_buf[2] : 0,
                     s_resp_len > 3 ? s_resp_buf[3] : 0,
                     skip);
            if (skip < s_resp_len)
                memmove(s_resp_buf, s_resp_buf + skip, (size_t)(s_resp_len - skip));
            s_resp_len -= skip;
        } else {
            break; /* rc == -1: incomplete, wait for more data */
        }
    }
}

/* Decode HCI disconnect reason to a human-readable string for logging.
 * NimBLE wraps HCI error codes with BLE_HS_EHCI (0x200), so we mask. */
static const char *hci_err_str(int reason)
{
    switch (reason & 0xFF) {
    case 0x08: return "Connection Timeout";
    case 0x0B: return "Conn Already Exists";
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

        /* Parse name from adv data (with manual fallback) */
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

        /* Recording-mode advert (on-finger): never a pull candidate. */
        if (cid == MFG_RECORDING)
            return 0;

        /* Match Gen2 rings by:
         * 1. Manufacturer ID 0xF34E (OxyII sync/idle advertisement)
         * 2. Known paired MAC address match (non-recording)
         * 3. Gen2 device name pattern (non-recording) */
        bool match = (cid == MFG_OXYII) ||
                     (name_is_oxyii(name) && cid != MFG_RECORDING) ||
                     (s_paired && s_paired_addr[0] != '\0' && strcmp(addr_str, s_paired_addr) == 0 && cid != MFG_RECORDING);
        if (!match) return 0;
        if (name[0] == '\0')
            strlcpy(name, "O2Ring", sizeof(name));

        /* Dedupe by address */
        for (int i = 0; i < s_scan_count; i++) {
            if (memcmp(&s_scan[i].addr, &event->disc.addr,
                       sizeof(ble_addr_t)) == 0) {
                s_scan[i].rssi = event->disc.rssi;
                s_scan[i].mfg = cid;
                if (name[0] && strncmp(name, "O2Ring", 6) != 0)
                    strlcpy(s_scan[i].name, name, sizeof(s_scan[i].name));
                return 0;
            }
        }
        if (s_scan_count < OX_SCAN_MAX) {
            s_scan[s_scan_count].addr = event->disc.addr;
            strlcpy(s_scan[s_scan_count].name, name,
                    sizeof(s_scan[s_scan_count].name));
            s_scan[s_scan_count].rssi = event->disc.rssi;
            s_scan[s_scan_count].mfg = cid;
            s_scan_count++;
            ESP_LOGD(TAG, "scan: '%s' rssi=%d addr=%s mfg=0x%04x",
                     name, event->disc.rssi, addr_str, cid);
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
        oxyii_crypto_reset();
        /* Unblock any waiting request */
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
        s_negotiated_mtu = event->mtu.value;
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
    (void)conn; (void)arg;
    s_op_status = err ? err->status : 0;
    if (!err || err->status == 0)
        s_negotiated_mtu = mtu;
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
        if (ble_uuid_cmp(&chr->uuid.u, &OXYII_WRITE_UUID.u) == 0)
            s_write_handle = chr->val_handle;
        else if (ble_uuid_cmp(&chr->uuid.u, &OXYII_NOTIFY_UUID.u) == 0)
            s_notify_handle = chr->val_handle;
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
    s_ring_drift_ms = 0;
    s_ring_drift_valid = false;
    s_ring_rtc_reset = false;
    s_auto_stream_active = false;
    s_rx_reset_req = false;
    auto_q_reset();
    oxyii_crypto_reset();
}

/* do_mtu=false skips MTU exchange (persistent-mode contact polling uses
 * only tiny LIVE_B frames that fit in the default 23-byte ATT MTU). */
static esp_err_t do_connect_and_discover(ble_addr_t *target, bool do_mtu)
{
    /* Ensure any leftover connection or in-flight connect procedure from a
     * previous attempt is torn down before clearing s_conn_handle (#302). */
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE ||
        s_connect_event_handle != BLE_HS_CONN_HANDLE_NONE ||
        ble_gap_conn_active()) {
        do_disconnect();
    }

    s_write_handle = s_notify_handle = s_cccd_handle = 0;
    s_svc_start = s_svc_end = 0;
    s_resp_len = 0;
    s_rx_reset_req = false;
    s_auto_stream_active = false;
    auto_q_reset();
    s_negotiated_mtu = 23;

    /* Drain any stale s_conn_sem token left by a previous remote
     * disconnect.  Without this, xSemaphoreTake below returns
     * immediately on the stale token and we proceed with a dead
     * handle (BLE_HS_CONN_HANDLE_NONE), causing every subsequent
     * GATT operation to fail. */
    while (xSemaphoreTake(s_conn_sem, 0) == pdTRUE) { }
    s_conn_status = -1;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_connect_event_handle = BLE_HS_CONN_HANDLE_NONE;

    /* Connect — infer own address type based on peer address type
     * (random peer requires random own address). */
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
            .itvl_max = 24,  /* 30.0 ms */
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

    /* MTU exchange (skipped in persistent contact-polling mode) */
    if (do_mtu) {
        s_negotiated_mtu = 23;  /* reset before exchange */
        clear_op_sem();
        ble_gattc_exchange_mtu(s_conn_handle, on_mtu, NULL);
        int mtu_rc = wait_op(2000);
        if (mtu_rc != 0) {
            /* MTU exchange timed out or failed — the ring didn't respond
             * to the ATT Exchange MTU Request.  This is distinct from
             * recording mode (where the exchange succeeds but returns 23). */
            ESP_LOGW(TAG, "MTU exchange failed (rc=%d)", mtu_rc);
            set_error("MTU exchange failed: %d", mtu_rc);
            return ESP_FAIL;
        }
        /* MTU=23 (default) after a successful exchange suggests the ring
         * is in recording mode and its GATT layout is stripped — the OxyII
         * service won't be discoverable.  It can also mean this is a Gen1
         * O2 Ring (which does not support the OxyII protocol and never
         * negotiates a larger MTU); Gen1 rings must be paired with the
         * legacy driver.  Abort early with a clear message instead of
         * failing later with "service range empty". */
        if (s_negotiated_mtu <= 23) {
            ESP_LOGW(TAG, "MTU=%d after exchange — ring may be in recording mode",
                     s_negotiated_mtu);
            set_error("MTU=%d — ring may be in recording mode; remove from finger and retry. "
                      "If this is a Gen1 O2 Ring, pair as Gen1 (legacy)",
                      s_negotiated_mtu);
            return ESP_FAIL;
        }
    }

    /* Discover OxyII service by UUID */
    clear_op_sem();
    rc = ble_gattc_disc_svc_by_uuid(s_conn_handle, &OXYII_SVC_UUID.u,
                                     on_disc_svc, NULL);
    if (rc != 0 || wait_op(10000) != 0) {
        set_error("OxyII service not found"); return ESP_FAIL;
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
    ESP_LOGI(TAG, "write=%d notify=%d", s_write_handle, s_notify_handle);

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
    return ESP_OK;
}

/* ── Protocol request/response ─────────────────────────────────────── */
static esp_err_t oxyii_request_once(uint8_t op, const uint8_t *payload, int plen,
                                bool expect_reply, int timeout_ms)
{
    if (!s_tx_enc_buf || !s_tx_frame_buf) return ESP_ERR_NO_MEM;
    const uint8_t *tx_payload = payload;
    int tx_plen = plen;

    if (s_encrypted && op != OP_AUTH) {
        int enc_len = oxyii_aes_encrypt(payload ? payload : (const uint8_t *)"",
                                        plen, s_tx_enc_buf, OXYII_MAX_FRAME);
        if (enc_len < 0) {
            ESP_LOGE(TAG, "payload encrypt failed op=0x%02x", op);
            return ESP_FAIL;
        }
        tx_payload = s_tx_enc_buf;
        tx_plen = enc_len;
    }

    int flen = oxyii_encode(s_tx_frame_buf, OXYII_MAX_FRAME, op, 0, s_seq++,
                             tx_payload, tx_plen);
    if (flen < 0) return ESP_FAIL;

    if (expect_reply) {
        while (xSemaphoreTake(s_resp_sem, 0) == pdTRUE) { s_link.now.req_stray++; }
        if (!s_auto_stream_active) {
            if (s_resp_len > 0) s_link.now.bad_frames++;   /* an answer that never got complete */
            s_resp_len = 0;
        }
    }

    /* Use write-without-response (OxyII protocol uses WRITE_CMD, not WRITE_REQ).
     * This eliminates one BLE round-trip per request, roughly doubling throughput. */
    int rc = ble_gattc_write_no_rsp_flat(s_conn_handle, s_write_handle,
                                          s_tx_frame_buf, flen);
    if (rc != 0) {
        ESP_LOGE(TAG, "write failed op=0x%02x rc=%d", op, rc);
        return ESP_FAIL;
    }

    if (!expect_reply) return ESP_OK;

    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (true) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            if (op == OP_AUTH)
                ESP_LOGD(TAG, "response timeout op=0x%02x (auth probe)", op);
            else
                ESP_LOGE(TAG, "response timeout op=0x%02x", op);
            return ESP_ERR_TIMEOUT;
        }
        if (xSemaphoreTake(s_resp_sem, deadline - now) != pdTRUE) {
            if (op == OP_AUTH)
                ESP_LOGD(TAG, "response timeout op=0x%02x (auth probe)", op);
            else
                ESP_LOGE(TAG, "response timeout op=0x%02x", op);
            return ESP_ERR_TIMEOUT;
        }
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE)
            return ESP_FAIL;
        if (s_resp_opcode == op)
            return ESP_OK;
        s_link.now.req_stray++;
        ESP_LOGW(TAG, "ignoring leftover notify op=0x%02x (want 0x%02x, %d B)",
                 s_resp_opcode, op, s_resp_payload_len);
    }
}

static esp_err_t oxyii_request(uint8_t op, const uint8_t *payload, int plen,
                                bool expect_reply, int timeout_ms)
{
    esp_err_t rc = oxyii_request_once(op, payload, plen, expect_reply, timeout_ms);
    if (op != OP_AUTH) {   /* older rings never answer a login */
        s_link.now.req++;
        if (rc == ESP_ERR_TIMEOUT) s_link.now.req_timeout++;
        else if (rc != ESP_OK) s_link.now.req_fail++;
    }
    return rc;
}

/* AUTH + SETUP only. Enough for GET_INFO / LIVE_B. Do not send F4
 * here — that closes a recording handle. Measured (SHQO2Pro 2D010003):
 * LIVE_B replies even with no AUTH; GET_INFO needs this prefix. */
static esp_err_t oxyii_session_open(void)
{
    /* Already logged in on this connection (s_encrypted is cleared on
     * disconnect) — re-sending OP_AUTH would reset the AES session. */
    if (s_encrypted) return ESP_OK;
    s_seq = 0;
    oxyii_crypto_reset();

    uint8_t auth[16];
    oxyii_auth_payload(auth);

    /* Step 1: send OP_AUTH.
     * On newer firmware (1.13.1.0 / 2D010001), the ring replies with a 20-byte
     * payload containing the AES-128 session key XOR-encrypted with LEPUCLOUD_MD5.
     * On older firmware (2D010002 / 2D010003), the ring never replies to OP_AUTH.
     * The vendor SDK waits with a 1000 ms timer; if no reply, we fall back to plaintext. */
    esp_err_t rc = oxyii_request(OP_AUTH, auth, 16, true, 1000);
    if (rc == ESP_OK && s_resp_payload_len >= 20) {
        uint8_t dec[20];
        for (int i = 0; i < 20; i++)
            dec[i] = s_resp_payload[i] ^ LEPUCLOUD_MD5[i % 16];
        /* dec[0] = type (0x01 AES), dec[1] = key_len (16), dec[4..19] = AES key */
        if (dec[0] == 0x01 && dec[1] == 16) {
            memcpy(s_session_key, dec + 4, 16);
            mbedtls_aes_init(&s_aes_enc);
            mbedtls_aes_init(&s_aes_dec);
            mbedtls_aes_setkey_enc(&s_aes_enc, s_session_key, 128);
            mbedtls_aes_setkey_dec(&s_aes_dec, s_session_key, 128);
            s_encrypted = true;
            ESP_LOGI(TAG, "auth: session key negotiated (AES-128-ECB enabled)");
        } else {
            ESP_LOGW(TAG, "auth: unexpected key format (type=0x%02x, len=%d, payload_len=%d)",
                     dec[0], dec[1], s_resp_payload_len);
        }
    } else if (rc == ESP_OK) {
        ESP_LOGW(TAG, "auth: OP_AUTH response too short (%d bytes, want >= 20)",
                 s_resp_payload_len);
        /* A short reply means the ring rejected the key. Retry once with the
         * serial-less key form if we used the serial-based one. */
        if (!s_auth_no_serial && s_serial[0]) {
            s_auth_no_serial = true;
            ESP_LOGW(TAG, "auth: retrying with serial-less key");
            return oxyii_session_open();
        }
    }

    if (!s_encrypted) {
        ESP_LOGI(TAG, "auth: no OP_AUTH reply — proceeding in plaintext mode (Gen2 legacy)");
        vTaskDelay(pdMS_TO_TICKS(100));
        uint8_t setup = 0x00;
        if (oxyii_request(OP_SETUP, &setup, 1, true, 5000) != ESP_OK)
            return ESP_FAIL;
    }
    return ESP_OK;
}

/* Persistent mode connects without MTU exchange or AUTH. For rings that
 * require AUTH before LIVE_B, do both on the held connection. */
static bool oxyii_persistent_auth(void)
{
    clear_op_sem();
    ble_gattc_exchange_mtu(s_conn_handle, on_mtu, NULL);
    wait_op(1500);
    if (oxyii_session_open() != ESP_OK) return false;
    return s_encrypted;
}

/* File-session prep. Only after LIVE_B says off-finger.
 * Documented order: SET_UTC → GET_CONFIG → F4. F4 clears a leftover
 * recording handle; without it, F1 is silently dropped (the F1 wedge). */
static esp_err_t oxyii_prepare_files(void)
{
    if (!time_is_usable()) {
        ESP_LOGW(TAG, "host time unusable — skipping ring clock sync, continuing pull");
    } else {
        uint8_t tp[8];
        oxyii_time_payload(tp);
        if (oxyii_request(OP_SET_UTC_TIME, tp, 8, true, 5000) != ESP_OK)
            return ESP_FAIL;
    }

    if (oxyii_request(OP_GET_CONFIG, NULL, 0, true, 5000) != ESP_OK)
        return ESP_FAIL;

    /* F4 acks. Must consume it or the next F1 sees this frame. */
    if (oxyii_request(OP_READ_FILE_END, NULL, 0, true, 2000) != ESP_OK)
        ESP_LOGW(TAG, "F4 ack missing — continuing");
    return ESP_OK;
}

/* ── GET_INFO: extract firmware + serial ───────────────────────────── */
static esp_err_t oxyii_get_info(char *serial, size_t serial_sz,
                                 char *firmware, size_t fw_sz)
{
    s_ring_drift_ms = 0;
    s_ring_drift_valid = false;
    s_ring_rtc_reset = false;
    if (oxyii_request(OP_GET_INFO, NULL, 0, true, 5000) != ESP_OK)
        return ESP_FAIL;

    /* Payload layout (from protocol study):
     *   bytes 9..16: firmware (8 chars, null-padded)
     *   bytes 24..30: ring RTC (u16 LE year, mon, day, hour, min, sec)
     *   byte 37: serial length
     *   bytes 38..: serial string */
    if (s_resp_payload_len < 38) {
        ESP_LOGW(TAG, "get_info: response payload too short (%d bytes, want >= 38, enc=%d)",
                 s_resp_payload_len, s_encrypted);
        return ESP_FAIL;
    }

    if (time_is_usable()) {
        int year = (int)((uint16_t)s_resp_payload[24] | ((uint16_t)s_resp_payload[25] << 8));
        int mon  = s_resp_payload[26];
        int day  = s_resp_payload[27];
        int hour = s_resp_payload[28];
        int min  = s_resp_payload[29];
        int sec  = s_resp_payload[30];
        if (year < 2015) {
            s_ring_rtc_reset = true;
            ESP_LOGW(TAG, "ring_rtc=%04d-%02d-%02d %02d:%02d:%02d — RTC reset detected",
                     year, mon, day, hour, min, sec);
        }
        int64_t ring_ms = oximetry_civil_epoch_ms(year, mon, day, hour, min, sec);
        if (ring_ms > 0) {
            int64_t host_ms = (int64_t)time(NULL) * 1000LL;
            s_ring_drift_ms = host_ms - ring_ms;
            s_ring_drift_valid = true;
            ESP_LOGI(TAG, "ring_rtc=%04d-%02d-%02d %02d:%02d:%02d drift=%lldms",
                     year, mon, day, hour, min, sec, (long long)s_ring_drift_ms);
        }
    }

    if (firmware && fw_sz > 0) {
        int fl = s_resp_payload_len - 9 < 8 ? s_resp_payload_len - 9 : 8;
        if (fl < 0) fl = 0;
        memcpy(firmware, s_resp_payload + 9, fl);
        firmware[fl] = '\0';
        /* Trim trailing nulls */
        for (int i = fl - 1; i >= 0 && firmware[i] == 0; i--)
            firmware[i] = '\0';
    }

    if (serial && serial_sz > 0) {
        int slen = s_resp_payload[37];
        if (slen > 18) slen = 18;
        if (slen > 0 && 38 + slen <= s_resp_payload_len) {
            int n = slen < (int)serial_sz - 1 ? slen : (int)serial_sz - 1;
            memcpy(serial, s_resp_payload + 38, n);
            serial[n] = '\0';
            while (n > 0 && ((unsigned char)serial[n - 1] <= ' ' || serial[n - 1] == 0))
                serial[--n] = '\0';
        } else {
            serial[0] = '\0';
        }
    }
    ESP_LOGI(TAG, "device info: serial='%s' fw='%s' (encrypted=%d)",
             serial ? serial : "", firmware ? firmware : "", s_encrypted);
    return ESP_OK;
}

/* LIVE_B contact. Returns:
 *   1  off-finger / charger / END window — pull is allowed
 *   0  on-finger (sensorState == 1 and not on USB charger) — do not pull
 *  -1  no usable reply — do not pull (fail closed)
 *
 * OxyII RtParam: [5] 0x00 = no finger, 0x01 = finger present, 0x02 = probe out,
 * 0x03 = file handle open / sensor fault; [12] batteryState (1 = charging,
 * 2 = charging complete). */
static int oxyii_off_finger(void)
{
    if (oxyii_request(OP_LIVE_B, NULL, 0, true, 2000) != ESP_OK)
        return -1;
    if (s_resp_payload_len < 9) return -1;
    uint8_t state = s_resp_payload[5];
    uint8_t spo2  = s_resp_payload[6];
    uint16_t hr   = (s_resp_payload_len >= 10)
                        ? ((uint16_t)s_resp_payload[8] | ((uint16_t)s_resp_payload[9] << 8))
                        : (uint16_t)s_resp_payload[8];
    uint8_t bat_state = (s_resp_payload_len >= 13) ? s_resp_payload[12] : 0u;
    ESP_LOGI(TAG, "live_b: state=0x%02x bat_state=%u spo2=%u hr=%u",
             state, (unsigned)bat_state, spo2, (unsigned)hr);

    /* 0x03 = leftover file handle from the ring's own recording
     * (README "F1 wedge": F1 silently hangs until F4). Closing it is
     * safe and lets END report its true contact state. */
    if (state == 0x03) {
        ESP_LOGI(TAG, "live_b: file handle open — clearing wedge with F4");
        oxyii_request(OP_READ_FILE_END, NULL, 0, true, 2000);
        if (oxyii_request(OP_LIVE_B, NULL, 0, true, 2000) != ESP_OK)
            return -1;
        if (s_resp_payload_len < 9) return -1;
        state = s_resp_payload[5];
        spo2  = s_resp_payload[6];
        hr    = (s_resp_payload_len >= 10)
                    ? ((uint16_t)s_resp_payload[8] | ((uint16_t)s_resp_payload[9] << 8))
                    : (uint16_t)s_resp_payload[8];
        bat_state = (s_resp_payload_len >= 13) ? s_resp_payload[12] : 0u;
        ESP_LOGI(TAG, "live_b after F4: state=0x%02x bat_state=%u spo2=%u hr=%u",
                 state, (unsigned)bat_state, spo2, (unsigned)hr);
    }

    if (!ox_oxyii_rt_param_worn(bat_state, state)) return 1;
    return 0;
}

/* ── GET_FILE_LIST: return count + names ───────────────────────────── */
static int oxyii_get_file_list(char names[][17], int max_count)
{
    int rc = oxyii_request(OP_GET_FILE_LIST, NULL, 0, true, 5000);
    if (rc != ESP_OK) {
        /* Spec 4.7: F1 timeout → F4, retry once on this link, then fail. */
        ESP_LOGW(TAG, "F1 timed out (rc=%d) — F4 then retry once", rc);
        oxyii_request(OP_READ_FILE_END, NULL, 0, true, 2000);
        if (oxyii_request(OP_GET_FILE_LIST, NULL, 0, true, 5000) != ESP_OK)
            return -1;
    }

    if (s_resp_payload_len < 1) {
        ESP_LOGW(TAG, "file list: empty response payload (len=%d, enc=%d)",
                 s_resp_payload_len, s_encrypted);
        return -1;
    }
    int count = s_resp_payload[0];
    if (count > max_count) count = max_count;
    ESP_LOGI(TAG, "file list: %d files on ring (enc=%d)", count, s_encrypted);

    int pos = 1;
    for (int i = 0; i < count; i++) {
        if (pos + 16 > s_resp_payload_len) break;
        memcpy(names[i], s_resp_payload + pos, 16);
        names[i][16] = '\0';
        /* Trim trailing nulls */
        for (int j = 15; j >= 0 && names[i][j] == 0; j--)
            names[i][j] = '\0';
        pos += 16;
    }
    return count;
}

static int64_t format_a_duration_ms(const char *source_path)
{
    struct stat st;
    if (!source_path || stat(source_path, &st) != 0 ||
        st.st_size <= 10 + OXYII_TRAILER_BYTES)
        return 0;
    uint32_t body_count = (uint32_t)(((uint64_t)st.st_size - 10 - OXYII_TRAILER_BYTES) / 3);
    uint32_t sample_count = body_count;
    uint32_t period_us = 1000000;
    FILE *f = fopen(source_path, "rb");
    if (f) {
        uint8_t raw[OXYII_TRAILER_BYTES];
        if (fseek(f, st.st_size - OXYII_TRAILER_BYTES, SEEK_SET) == 0 &&
            fread(raw, 1, sizeof(raw), f) == sizeof(raw)) {
            oxyii_trailer_t tr;
            if (oxyii_trailer_parse(raw, sizeof(raw), &tr)) {
                if (tr.interval_valid) period_us = tr.period_us;
                if (tr.sample_count > 0 && tr.sample_count <= body_count)
                    sample_count = tr.sample_count;
            }
        }
        fclose(f);
    }
    return (int64_t)sample_count * (int64_t)(period_us / 1000);
}

/* ── Pull a single file ────────────────────────────────────────────── */
static esp_err_t oxyii_convert_stored(const char *name, bool is_newest)
{
    char source_path[640];
    snprintf(source_path, sizeof(source_path), SD_OXIMETRY_DIR "/files/%s/%s.bin",
             s_serial, name);
    int64_t start_ms = oximetry_filename_epoch_ms(name);
    if (start_ms > 0 && s_ring_drift_valid &&
        llabs(s_ring_drift_ms) >= 2000 &&
        llabs(s_ring_drift_ms) <= 86400LL * 365 * 1000) {
        ESP_LOGI(TAG, "applying pre-sync ring drift %lldms to '%s'",
                 (long long)s_ring_drift_ms, name);
        start_ms += s_ring_drift_ms;
    } else if (is_newest && time_is_usable()) {
        int64_t host_ms = (int64_t)time(NULL) * 1000LL;
        if (start_ms > 0 && s_ring_drift_valid &&
            llabs(s_ring_drift_ms) > 86400LL * 365 * 1000) {
            int64_t cand = start_ms + s_ring_drift_ms;
            if (cand >= host_ms - 7LL * 86400 * 1000 && cand <= host_ms + 300000LL) {
                ESP_LOGW(TAG, "ring RTC reset recovery: shifted '%s' by %lld ms",
                         name, (long long)s_ring_drift_ms);
                start_ms = cand;
            }
        } else if (start_ms == 0 && s_ring_rtc_reset) {
            int64_t dur_ms = format_a_duration_ms(source_path);
            if (dur_ms > 0 && dur_ms <= 24LL * 3600 * 1000) {
                start_ms = host_ms - dur_ms;
                ESP_LOGW(TAG, "ring RTC reset recovery: reconstructed start for '%s' (host - %lus)",
                         name, (unsigned long)(dur_ms / 1000));
            }
        }
    }
    esp_err_t conversion = oximetry_canonical_convert_format_a(
        s_serial, name, source_path, start_ms);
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

static esp_err_t oxyii_pull_file(const char *name, bool is_newest)
{
    /* READ_FILE_START */
    uint8_t start_pl[20];
    oxyii_file_start_payload(start_pl, name);
    if (oxyii_request(OP_READ_FILE_START, start_pl, 20, true, 5000) != ESP_OK)
        return ESP_FAIL;

    uint32_t file_size = 0;
    if (s_resp_payload_len >= 4)
        file_size = s_resp_payload[0] | (s_resp_payload[1] << 8) |
                    (s_resp_payload[2] << 16) | (s_resp_payload[3] << 24);
    ESP_LOGI(TAG, "pulling '%s' (%lu bytes)", name, (unsigned long)file_size);

    /* Resume from the durable partial length.  The device's reported size is
     * not completion evidence; the decoder validates the trailer later. */
    long prior = ox_store_part_size(name);
    if (prior < 0 || (file_size > 0 && (uint32_t)prior > file_size)) {
        ox_store_part_remove(name);
        prior = 0;
    }
    uint32_t offset = (uint32_t)prior;
    int empty_count = 0;
    bool transfer_complete = (file_size > 0 && offset == file_size);
    while (!transfer_complete) {
        uint8_t off_pl[4];
        oxyii_file_data_payload(off_pl, offset);
        if (oxyii_request(OP_READ_FILE_DATA, off_pl, 4, true, 10000) != ESP_OK) {
            ESP_LOGW(TAG, "file data timeout at offset=%lu", (unsigned long)offset);
            break;
        }

        /* Payload is the file data chunk */
        int chunk_len = s_resp_payload_len;
        if (chunk_len <= 0) {
            if (++empty_count > 2) break;
            continue;
        }
        empty_count = 0;

        if (file_size > 0 && (uint64_t)offset + chunk_len > file_size) {
            ESP_LOGW(TAG, "device returned data past file size at offset=%lu",
                     (unsigned long)offset);
            break;
        }
        if (ox_store_part_append(name, s_resp_payload, chunk_len) != ESP_OK) {
            ESP_LOGE(TAG, "SD write failed at offset=%lu", (unsigned long)offset);
            break;
        }
        offset += chunk_len;

        if (file_size > 0 && offset == file_size) {
            transfer_complete = true;
        }
    }

    /* READ_FILE_END */
    if (oxyii_request(OP_READ_FILE_END, NULL, 0, true, 2000) != ESP_OK)
        ESP_LOGW(TAG, "F4 ack missing after '%s'", name);

    /* Completion requires both an exact transfer and the O2 Ring S trailer. */
    if (!transfer_complete || file_size == 0) {
        ESP_LOGW(TAG, "incomplete '%s': %lu/%lu bytes; retaining .part",
                 name, (unsigned long)offset, (unsigned long)file_size);
        return ESP_FAIL;
    }
    bool finalised = ox_store_promote(s_serial, name);
    ESP_LOGI(TAG, "pulled '%s': %lu bytes, finalised=%d",
             name, (unsigned long)offset, finalised);
    if (!finalised) return ESP_FAIL;

    return oxyii_convert_stored(name, is_newest);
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
    nvs_set_u8(h, "driver", (uint8_t)OX_DRIVER_OXYII);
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
    bool driver_matches = nvs_get_u8(h, "driver", &drv) == ESP_OK && drv == OX_DRIVER_OXYII;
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

        /* Validate loaded serial format: if corrupted from pre-AES firmware, clear */
        size_t slen = strlen(s_serial);
        bool valid = (slen >= 4);
        for (size_t i = 0; i < slen; i++) {
            if ((unsigned char)s_serial[i] < 0x20 || (unsigned char)s_serial[i] > 0x7E) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            ESP_LOGW(TAG, "invalid or corrupted serial in NVS ('%s') — clearing paired state", s_serial);
            s_paired = false;
            s_serial[0] = '\0';
        } else {
            ESP_LOGI(TAG, "paired ring loaded: serial='%s' name='%s' addr='%s'",
                     s_serial, s_ble_name, s_paired_addr);
        }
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
            if (strcmp(drv, "wellue_oxyii") == 0) {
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

    if (!parse_addr(addr_str, &target)) {
        set_error("invalid address: %s", addr_str);
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    if (do_connect_and_discover(&target, true) != ESP_OK) {
        do_disconnect();
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    if (oxyii_session_open() != ESP_OK) {
        set_error("session open failed");
        do_disconnect();
        free(pa);
        xSemaphoreGive(s_ops_mtx);
        vTaskDelete(NULL);
        return;
    }

    s_live_b_needs_auth = s_encrypted;

    char serial[32] = {0}, firmware[16] = {0};
    if (oxyii_get_info(serial, sizeof(serial), firmware, sizeof(firmware)) != ESP_OK) {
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

    /* Derive name_prefix from serial (first 4 chars) */
    char prefix[5];
    memcpy(prefix, serial, 4);
    prefix[4] = '\0';

    /* Build a human-readable display name from the BLE advertised name
     * (e.g. "SHQO2Pro 0897").  If the advertised name is unavailable,
     * fall back to "O2Ring" + last 4 digits of serial. */
    char display_name[40];
    if (ble_name && ble_name[0] && strncmp(ble_name, "O2Ring", 6) != 0) {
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
        snprintf(display_name, sizeof(display_name), "O2Ring %s", last4);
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
    ox_store_save_paired(serial, firmware, prefix, addr_str, "wellue_oxyii", display_name);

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

    /* Sync the ring's clock at pairing time (when off-finger and host time
     * is usable) so the very first night recorded uses NTP local time. */
    if (time_is_usable() && oxyii_off_finger() == 1) {
        uint8_t tp[8];
        oxyii_time_payload(tp);
        esp_err_t trc = oxyii_request(OP_SET_UTC_TIME, tp, 8, true, 3000);
        ESP_LOGI(TAG, "pair: ring clock sync %s", trc == ESP_OK ? "ok" : "no ack");
    }

    do_disconnect();
    set_state(OX_STATUS_PAIRED);
    ESP_LOGI(TAG, "paired: serial=%s fw=%s name=%s", serial, firmware, display_name);

    free(pa);
    xSemaphoreGive(s_ops_mtx);
    vTaskDelete(NULL);
}

/* ── Low-duty OxyII scan (caller holds s_ops_mtx) ──────────────────── */
static esp_err_t do_scan(int timeout_sec)
{
    s_scan_count = 0;

    struct ble_gap_disc_params dp = {
        .itvl = 160,   /* 100 ms */
        .window = 48,  /* 30 ms  — low duty; pairing scan uses 96/96 */
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,  /* Active scan: requests SCAN_RSP for complete name */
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

static void live_rec_recover_orphan_on_boot(void);

static void canonical_migration_task(void *arg)
{
    (void)arg;
    /* Do not block app_main while AS11 and its notification worker start. */
    vTaskDelay(pdMS_TO_TICKS(30000));
    while (sd_storage_recording_active())
        vTaskDelay(pdMS_TO_TICKS(5000));
    if (sd_storage_is_ready()) {
        oximetry_canonical_reconcile();
        oximetry_canonical_migrate_all_legacy();
        live_rec_recover_orphan_on_boot();
    }
    vTaskDelete(NULL);
}

/* ── File pull helper (shared by legacy and persistent paths) ─────── */
/* Caller must be connected with session opened and files prepared.
 * Sets OX_STATUS_PULLING, runs F1 → file list → per-file pull.
 * On F1 exhaustion, marks served so the watch stops reconnecting.
 * Returns true if all files pulled (or none to pull), false on failure.
 * *pulled_any is set to true if at least one file was actually downloaded
 * and finalised (as opposed to all files being already in the index).
 * s_presence_served may be set inside on F1 exhaustion. */
static bool do_pull_and_mark(bool *pulled_any)
{
    if (pulled_any) *pulled_any = false;
    set_state(OX_STATUS_PULLING);

    char names[32][17];
    int count = oxyii_get_file_list(names, 32);
    if (count < 0) {
        s_f1_fail_count++;
        ESP_LOGW(TAG, "file list failed (op=0x%02x len=%d), attempt %d/%d",
                 s_resp_opcode, s_resp_payload_len,
                 s_f1_fail_count, OX_F1_MAX_RETRIES);
        if (s_f1_fail_count >= OX_F1_MAX_RETRIES) {
#if OX_F1_RESET_ENABLED
            bool reset_recent = s_f1_reset_at != 0 &&
                (xTaskGetTickCount() - s_f1_reset_at) < pdMS_TO_TICKS(OX_F1_RESET_GUARD_MS);
            if (!reset_recent && s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
                oxyii_off_finger() != 0) {
                ESP_LOGW(TAG, "F1 unreachable after %d attempts — sending soft reset 0xE2, "
                         "will pull after the ring restarts",
                         OX_F1_MAX_RETRIES);
                esp_err_t rr = oxyii_request(OP_RESET, NULL, 0, true, 2000);
                ESP_LOGI(TAG, "reset: %s", rr == ESP_OK ? "acked" : "no ack (ring may already be restarting)");
                s_f1_reset_at = xTaskGetTickCount();
                if (s_f1_reset_at == 0) s_f1_reset_at = 1;
                s_f1_reset_pending = true;
                s_f1_fail_count = 0;       /* post-reset attempts get the full budget */
                s_pull_fail_count = -1;    /* caller's ++s_pull_fail_count lands at 0 */
                s_connect_fail_count = 0;
                return false;
            }
#endif
            /* F1 never responds on this ring (firmware quirk).
             * Mark served so we stop reconnecting — each connection
             * resets the ring's power-off timer.  Next sync window
             * (next take-off) will try again fresh. */
            s_presence_served = true;
            s_served_at = xTaskGetTickCount();
            ESP_LOGW(TAG, "F1 unreachable after %d attempts — treating as served, ring can sleep",
                     OX_F1_MAX_RETRIES);
        }
        return false;
    }
    if (s_f1_reset_pending) {
        s_f1_reset_pending = false;
        TickType_t dt = xTaskGetTickCount() - s_f1_reset_at;
        if (dt < pdMS_TO_TICKS(OX_F1_RESET_GUARD_MS)) {
            ESP_LOGI(TAG, "file list served %lus after soft reset",
                     (unsigned long)(dt / configTICK_RATE_HZ));
        }
    }
    s_f1_fail_count = 0;
    ESP_LOGI(TAG, "file list: %d files", count);

    bool pull_ok = true;
    for (int i = 0; i < count; i++) {
        if (names[i][0] == '\0') continue;

        int idx = ox_store_index_check(s_serial, names[i]);
        bool is_newest = (i == count - 1);
        if (idx == 1) {
            if (ox_store_index_conversion_check(s_serial, names[i]) != 1 &&
                oxyii_convert_stored(names[i], is_newest) != ESP_OK) {
                ESP_LOGW(TAG, "conversion still pending for '%s'", names[i]);
                pull_ok = false;
            } else {
                ESP_LOGD(TAG, "skip '%s' (already finalised and converted)", names[i]);
            }
            continue;
        }

        ESP_LOGI(TAG, "pulling file %d/%d: '%s'", i + 1, count, names[i]);
        esp_err_t result = oxyii_pull_file(names[i], is_newest);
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
#define OX_OXYII_PPG_BATCH_CAP (OX_OXYII_PPG_MAX_DRAIN * OX_OXYII_PPG_PKT_CAP)
#define OX_OXYII_ACC_BATCH_CAP 128u

typedef struct {
    FILE *f_metrics;
    char recording_id[16];
    char raw_path[256];
    char metrics_path[256];
    int64_t start_utc_ms;
    uint32_t raw_sample_idx;
    uint32_t raw_acc_idx;
    uint32_t metrics_rows;
    uint32_t valid_metrics_rows;
    uint32_t last_life_ms;
    int64_t prev_raw_us;
    int64_t prev_acc_us;
    int64_t last_metrics_sec;
    uint32_t sec_ppg_cnt;
    TickType_t last_sample_tick;
    int16_t acc_x[OX_OXYII_ACC_BATCH_CAP];
    int16_t acc_y[OX_OXYII_ACC_BATCH_CAP];
    int16_t acc_z[OX_OXYII_ACC_BATCH_CAP];
    bool active;
    bool resumable;
} oxyii_live_rec_t;

static EXT_RAM_BSS_ATTR oxyii_live_rec_t s_live_rec;
/* Kept outside s_live_rec so live_rec_reset() never leaks PSRAM allocations. */
static ppg_writer_t *s_ppg_writer = NULL;
static uint32_t *s_ppg_ch1 = NULL;
static uint32_t *s_ppg_ch2 = NULL;
static uint8_t *s_ppg_flg = NULL;
static oxyii_auto_slot_t *s_auto_pop = NULL;

static bool oxyii_ensure_ppg_buffers(void)
{
    if (!s_ppg_writer)
        s_ppg_writer = ppg_writer_create();
    if (!s_ppg_ch1)
        s_ppg_ch1 = heap_caps_malloc(OX_OXYII_PPG_BATCH_CAP * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!s_ppg_ch2)
        s_ppg_ch2 = heap_caps_malloc(OX_OXYII_PPG_BATCH_CAP * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!s_ppg_flg)
        s_ppg_flg = heap_caps_malloc(OX_OXYII_PPG_BATCH_CAP * sizeof(uint8_t), MALLOC_CAP_SPIRAM);
    return s_ppg_writer && s_ppg_ch1 && s_ppg_ch2 && s_ppg_flg;
}

static void live_rec_unlink_files(const oxyii_live_rec_t *rec)
{
    if (!rec) return;
    if (rec->raw_path[0]) unlink(rec->raw_path);
    if (rec->metrics_path[0]) unlink(rec->metrics_path);
}

static uint32_t live_rec_now_ms(void)
{
    return pdTICKS_TO_MS(xTaskGetTickCount());
}

static int64_t live_rec_wall_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000LL + (int64_t)tv.tv_usec;
}

static ox_live_state_t live_rec_state(const oxyii_live_rec_t *rec)
{
    if (rec->active) return OX_LIVE_OPEN;
    return rec->resumable &&
           (xTaskGetTickCount() - rec->last_sample_tick) < pdMS_TO_TICKS(OX_LIVE_RESUME_WINDOW_MS)
               ? OX_LIVE_PAUSED : OX_LIVE_CLOSED;
}

static bool live_rec_is_silent(const oxyii_live_rec_t *rec)
{
    return live_rec_state(rec) != OX_LIVE_CLOSED &&
           ox_live_is_silent(live_rec_now_ms(), rec->last_life_ms);
}

static void live_rec_pause(oxyii_live_rec_t *rec)
{
    if (!rec) return;
    if (s_ppg_writer && ppg_writer_is_open(s_ppg_writer))
        ppg_writer_close(s_ppg_writer);
    if (rec->f_metrics) {
        fflush(rec->f_metrics);
        fsync(fileno(rec->f_metrics));
        fclose(rec->f_metrics);
        rec->f_metrics = NULL;
    }
    if (rec->active) {
        char link[OX_LINK_LINE_MAX];
        ox_link_pause(&s_link, live_rec_wall_us());
        for (int i = 0; i < OX_LINK_LINES; i++) {
            ox_link_line(&s_link, i, link, sizeof(link));
            ESP_LOGI(TAG, "%s", link);
        }
        ESP_LOGI(TAG, "live PPG paused/saved id=%s metrics=%lu valid=%lu raw_ppg=%lu acc=%lu drops=%lu",
                 rec->recording_id,
                 (unsigned long)rec->metrics_rows,
                 (unsigned long)rec->valid_metrics_rows,
                 (unsigned long)rec->raw_sample_idx,
                 (unsigned long)rec->raw_acc_idx,
                 (unsigned long)s_link.rec.q_full);
        rec->active = false;
    }
    if (rec->resumable &&
        !ox_live_can_keep_paused(rec->valid_metrics_rows)) {
        ESP_LOGI(TAG, "live PPG: discarding empty paused session %s (valid=0)",
                 rec->recording_id);
        live_rec_unlink_files(rec);
        unlink(OX_LIVE_ACTIVE_MARKER);
        memset(rec, 0, sizeof(*rec));
    }
}

static void live_rec_reset(oxyii_live_rec_t *rec)
{
    if (!rec) return;
    bool recorded = rec->resumable;
    live_rec_pause(rec);
    if (recorded) {
        char link[OX_LINK_LINE_MAX];
        ox_link_total(&s_link, link, sizeof(link));
        ESP_LOGI(TAG, "%s", link);
    }
    unlink(OX_LIVE_ACTIVE_MARKER);
    memset(rec, 0, sizeof(*rec));
}

static bool live_rec_finalize_fallback(const oxyii_live_rec_t *rec)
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
            live_rec_unlink_files(rec);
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

static void live_rec_write_active_marker(const oxyii_live_rec_t *rec)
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
    snprintf(tmp, sizeof(tmp), "%s.tmp", OX_LIVE_ACTIVE_MARKER);
    FILE *f = fopen(tmp, "w");
    if (f) {
        size_t len = strlen(txt);
        bool ok = fwrite(txt, 1, len, f) == len && fflush(f) == 0 &&
                  fsync(fileno(f)) == 0;
        if (fclose(f) != 0) ok = false;
        if (ok) {
            unlink(OX_LIVE_ACTIVE_MARKER);
            if (rename(tmp, OX_LIVE_ACTIVE_MARKER) != 0) unlink(tmp);
        } else {
            unlink(tmp);
        }
    }
    cJSON_free(txt);
}

static void live_rec_recover_orphan_on_boot(void)
{
    if (!sd_storage_is_ready() || !s_ops_mtx) return;
    if (xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(5000)) != pdTRUE) return;
    if (s_live_rec.active || s_live_rec.resumable) {
        xSemaphoreGive(s_ops_mtx);
        return;
    }
    struct stat st;
    if (stat(OX_LIVE_ACTIVE_MARKER, &st) != 0 || st.st_size <= 0 || st.st_size > 1024) {
        xSemaphoreGive(s_ops_mtx);
        return;
    }
    FILE *f = fopen(OX_LIVE_ACTIVE_MARKER, "r");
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
    unlink(OX_LIVE_ACTIVE_MARKER);
    xSemaphoreGive(s_ops_mtx);
}

/* Decode Gen2 0x05 or 0x13 payload: [0..1] u16 LE count, then N * (ir:u32, red:u32, mot:u8). */
static uint16_t decode_oxyii_ppg_payload(const uint8_t *buf, int len,
                                         uint16_t dst_off, uint16_t cap,
                                         uint32_t *ch1, uint32_t *ch2, uint8_t *flg,
                                         uint16_t *out_declared)
{
    if (!buf || len < 11) {
        if (out_declared) *out_declared = 0;
        return 0;
    }
    uint16_t cnt = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    if (out_declared) *out_declared = cnt;
    uint16_t valid = 0;
    for (uint16_t k = 0; k < cnt && (uint32_t)dst_off + valid < cap; k++) {
        int off = 2 + (int)k * 9;
        if (off + 9 > len) break;
        const uint8_t *r = buf + off;
        uint16_t idx = (uint16_t)(dst_off + valid);
        ch1[idx] = (uint32_t)r[0] | ((uint32_t)r[1] << 8) |
                   ((uint32_t)r[2] << 16) | ((uint32_t)r[3] << 24);
        ch2[idx] = (uint32_t)r[4] | ((uint32_t)r[5] << 8) |
                   ((uint32_t)r[6] << 16) | ((uint32_t)r[7] << 24);
        flg[idx] = r[8];
        valid++;
    }
    return valid;
}

static bool live_rec_push_ppg_samples(oxyii_live_rec_t *rec, int64_t end_us,
                                      uint16_t count, uint16_t extra_flags)
{
    if (count == 0) return true;
    int64_t start_us;
    int64_t dt_us;
    if (rec->prev_raw_us > 0 && end_us > rec->prev_raw_us &&
        (end_us - rec->prev_raw_us) <= 2500000LL) {
        start_us = rec->prev_raw_us;
        dt_us = end_us - start_us;
    } else {
        dt_us = ((int64_t)count * 1000000LL) / 150LL;
        if (dt_us <= 0) dt_us = 1000000LL;
        start_us = end_us - dt_us;
        extra_flags |= PPG_FLAG_DISCONTINUITY;
    }
    if (ppg_writer_push_batch(s_ppg_writer, start_us, (uint32_t)dt_us,
                              s_ppg_ch1, s_ppg_ch2, s_ppg_flg,
                              count, extra_flags) != 0) {
        return false;
    }
    rec->raw_sample_idx += count;
    rec->prev_raw_us = end_us;
    return true;
}

static bool live_rec_push_acc_packet(oxyii_live_rec_t *rec, int64_t end_us,
                                     const uint8_t *buf, int len)
{
    if (!buf || len < 8) return true;
    uint16_t cnt = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    uint16_t valid = 0;
    for (uint16_t k = 0; k < cnt && valid < OX_OXYII_ACC_BATCH_CAP; k++) {
        int off = 2 + (int)k * 6;
        if (off + 6 > len) break;
        const uint8_t *r = buf + off;
        rec->acc_x[valid] = (int16_t)((uint16_t)r[0] | ((uint16_t)r[1] << 8));
        rec->acc_y[valid] = (int16_t)((uint16_t)r[2] | ((uint16_t)r[3] << 8));
        rec->acc_z[valid] = (int16_t)((uint16_t)r[4] | ((uint16_t)r[5] << 8));
        valid++;
    }
    if (valid == 0) return true;

    uint16_t extra_flags = 0;
    int64_t start_us;
    int64_t dt_us;
    if (rec->prev_acc_us > 0 && end_us > rec->prev_acc_us &&
        (end_us - rec->prev_acc_us) <= 2500000LL) {
        start_us = rec->prev_acc_us;
        dt_us = end_us - start_us;
    } else {
        dt_us = ((int64_t)valid * 1000000LL) / 10LL;
        if (dt_us <= 0) dt_us = 500000LL;
        start_us = end_us - dt_us;
        extra_flags |= PPG_FLAG_DISCONTINUITY;
    }
    if (ppg_writer_push_acc(s_ppg_writer, start_us, (uint32_t)dt_us,
                            rec->acc_x, rec->acc_y, rec->acc_z,
                            valid, extra_flags) != 0) {
        return false;
    }
    rec->raw_acc_idx += valid;
    rec->prev_acc_us = end_us;
    return true;
}

static bool live_rec_emit_metrics_row(oxyii_live_rec_t *rec, int64_t sec, long usec,
                                      uint16_t pkt_cnt, uint8_t state, uint8_t rec_flag,
                                      uint8_t spo2, uint8_t hr, uint8_t motion,
                                      uint8_t motion_2, uint8_t pi_raw, uint8_t bat,
                                      uint16_t ppg_cnt)
{
    fprintf(rec->f_metrics,
            "%lld.%06ld,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            (long long)sec, usec,
            (unsigned)pkt_cnt, (unsigned)state, (unsigned)rec_flag,
            (unsigned)spo2, (unsigned)hr, (unsigned)motion, (unsigned)motion_2,
            (unsigned)pi_raw, (unsigned)bat, (unsigned)ppg_cnt);
    rec->sec_ppg_cnt = 0;
    rec->metrics_rows++;
    if (ox_live_vitals_valid(spo2, hr))
        rec->valid_metrics_rows++;
    rec->last_metrics_sec = sec;
    rec->last_sample_tick = xTaskGetTickCount();
    if ((rec->metrics_rows % 10u) == 0u) {
        fflush(rec->f_metrics);
        if (ferror(rec->f_metrics)) return false;
    }
    return true;
}

/* Open or resume a live PPG recording session.
 * Returns ESP_OK, ESP_ERR_INVALID_STATE (clock unsynced), or ESP_FAIL (SD error). */
static esp_err_t live_rec_open_or_resume(oxyii_live_rec_t *rec)
{
    if (!sd_storage_is_ready() || !oxyii_ensure_ppg_buffers())
        return ESP_FAIL;

    /* Resume within OX_LIVE_RESUME_WINDOW_MS (e.g. after toilet break / BLE drop). */
    if (live_rec_state(rec) == OX_LIVE_PAUSED && rec->raw_path[0] && rec->metrics_path[0]) {
        if (ppg_writer_open(s_ppg_writer, rec->raw_path, true, 0, 1500) == 0) {
            rec->f_metrics = fopen(rec->metrics_path, "a");
            if (rec->f_metrics) {
                rec->prev_raw_us = 0;
                rec->prev_acc_us = 0;
                rec->sec_ppg_cnt = 0;
                rec->active = true;
                ox_link_open(&s_link, false, live_rec_wall_us());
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
            live_rec_finalize_fallback(rec);
        }
        live_rec_reset(rec);
    }

    if (rec->resumable && rec->metrics_path[0]) {
        ESP_LOGI(TAG, "live PPG: expired paused session %s — running fallback conversion",
                 rec->recording_id);
        live_rec_finalize_fallback(rec);
    }
    unlink(OX_LIVE_ACTIVE_MARKER);
    memset(rec, 0, sizeof(*rec));
    rec->last_life_ms = live_rec_now_ms();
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
    if (sd_storage_get_free(&free_bytes, NULL) == ESP_OK && free_bytes < OX_LIVE_MIN_FREE_BYTES) {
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

    if (ppg_writer_open(s_ppg_writer, rec->raw_path, false, 0, 1500) != 0) {
        ESP_LOGW(TAG, "live PPG open failed (%s): %s", rec->raw_path, strerror(errno));
        live_rec_reset(rec);
        return ESP_FAIL;
    }
    rec->f_metrics = fopen(rec->metrics_path, "w");
    if (!rec->f_metrics) {
        ESP_LOGW(TAG, "live metrics open failed (%s): %s", rec->metrics_path, strerror(errno));
        live_rec_reset(rec);
        return ESP_FAIL;
    }

    fprintf(rec->f_metrics, "unix_ts,pkt_cnt,state,rec_flag,spo2_pct,hr_bpm,motion,motion_2,pi_raw,battery_pct,ppg_cnt\n");
    fflush(rec->f_metrics);

    rec->active = true;
    rec->resumable = true;
    ox_link_open(&s_link, true, live_rec_wall_us());
    rec->last_sample_tick = xTaskGetTickCount();
    live_rec_write_active_marker(rec);
    ESP_LOGI(TAG, "live PPG recording started: %s", rec->raw_path);
    return ESP_OK;
}

/* Poll LIVE_B (0x04) + RT_PPG (0x05).
 * Returns: 0 = on-finger recorded, 1 = off-finger / standby,
 *          2 = worn & warming (awaiting first valid vitals),
 *         -2 = waiting for clock sync, -1 = BLE/protocol/SD error. */
static int live_rec_step(oxyii_live_rec_t *rec)
{
    if (oxyii_request(OP_LIVE_B, NULL, 0, true, 2000) != ESP_OK)
        return -1;
    if (s_resp_payload_len < 26)
        return -1;

    uint8_t state = s_resp_payload[5];
    if (state == 0x03) {
        oxyii_request(OP_READ_FILE_END, NULL, 0, true, 2000);
        if (oxyii_request(OP_LIVE_B, NULL, 0, true, 2000) != ESP_OK ||
            s_resp_payload_len < 26)
            return -1;
        state = s_resp_payload[5];
    }
    uint8_t bat_state = s_resp_payload[12];
    if (!ox_oxyii_rt_param_worn(bat_state, state))
        return 1;

    if (!sd_storage_is_ready() || !oxyii_ensure_ppg_buffers()) {
        live_rec_pause(rec);
        return -1;
    }

    struct timeval tv4;
    gettimeofday(&tv4, NULL);
    uint16_t pkt_cnt  = (uint16_t)s_resp_payload[0] | ((uint16_t)s_resp_payload[1] << 8);
    uint8_t  rec_flag = s_resp_payload[4];
    uint8_t  spo2     = s_resp_payload[6];
    uint8_t  pi_raw   = s_resp_payload[7];   /* RtParam [7]: PI * 10 (0.1% units) */
    uint16_t hr_u16   = (uint16_t)s_resp_payload[8] | ((uint16_t)s_resp_payload[9] << 8);
    uint8_t  hr       = (hr_u16 <= 250u) ? (uint8_t)hr_u16 : 255u;
    uint8_t  flag_b   = s_resp_payload[10];  /* RtParam [10]: pulse/status flag */
    uint8_t  motion   = s_resp_payload[11];  /* RtParam [11]: body motion */
    uint8_t  bat      = s_resp_payload[13];
    uint16_t ppg_cnt  = (uint16_t)s_resp_payload[24] | ((uint16_t)s_resp_payload[25] << 8);

    /* Burst-drain OP_RT_PPG (0x05): Gen2 generates 150 Hz raw IR+Red into a
     * ~600-sample FIFO while each 0x05 response caps at 102 samples (920..922 B).
     * Drained even without a recording: the samples show that the sensor lives,
     * and old ones must not be left in the FIFO for a recording that starts later. */
    uint16_t total = 0;
    bool hit_drain_cap = false;
    TickType_t drain_t0 = xTaskGetTickCount();
    for (int d = 0; d < OX_OXYII_PPG_MAX_DRAIN; d++) {
        if (d > 0 && (xTaskGetTickCount() - drain_t0) >= pdMS_TO_TICKS(750)) {
            break;
        }
        if (oxyii_request(OP_RT_PPG, NULL, 0, true, 2000) != ESP_OK ||
            s_resp_payload_len < 11) {
            break;
        }
        uint16_t declared = 0;
        uint16_t valid = decode_oxyii_ppg_payload(s_resp_payload, s_resp_payload_len,
                                                  total, OX_OXYII_PPG_BATCH_CAP,
                                                  s_ppg_ch1, s_ppg_ch2, s_ppg_flg,
                                                  &declared);
        total += valid;
        if (declared > valid) s_link.now.cut_ppg += (uint32_t)declared - valid;
        if (declared < OX_OXYII_PPG_PKT_CAP || valid == 0)
            break;
        if (d == OX_OXYII_PPG_MAX_DRAIN - 1)
            hit_drain_cap = true;
    }

    bool v_ok = ox_live_vitals_valid(spo2, hr_u16);
    ox_live_row_action_t act = ox_live_eval_row(live_rec_state(rec), v_ok, total,
                                                live_rec_now_ms(), &rec->last_life_ms);
    if (act == OX_LIVE_ROW_WARMING) {
        return 2;
    }
    if (act == OX_LIVE_ROW_STANDBY) {
        ESP_LOGW(TAG, "live PPG: no valid vitals or PPG — entering standby");
        return 1;
    }

    if (!rec->active) {
        esp_err_t oe = live_rec_open_or_resume(rec);
        if (oe == ESP_ERR_INVALID_STATE)
            return -2;
        if (oe != ESP_OK)
            return -1;
    }

    if (total > 0) {
        rec->sec_ppg_cnt += total;
        struct timeval tv5;
        gettimeofday(&tv5, NULL);
        int64_t now_us = (int64_t)tv5.tv_sec * 1000000LL + (int64_t)tv5.tv_usec;
        uint16_t extra_flags = hit_drain_cap ? PPG_FLAG_FIFO_OVERFLOW : 0u;
        ox_link_ppg(&s_link, now_us, total, OX_OXYII_PPG_FIFO);
        if (!live_rec_push_ppg_samples(rec, now_us, total, extra_flags)) {
            ESP_LOGE(TAG, "live PPG SD write error — closing files");
            live_rec_pause(rec);
            return -1;
        }
    }

    if (!live_rec_emit_metrics_row(rec, (int64_t)tv4.tv_sec, (long)tv4.tv_usec,
                                   pkt_cnt, state, rec_flag, spo2, hr,
                                   motion, flag_b, pi_raw, bat, ppg_cnt)) {
        ESP_LOGE(TAG, "live PPG SD metrics error — closing files");
        live_rec_pause(rec);
        return -1;
    }
    return 0;
}

/* Consume all buffered 0x11/0x13/0x14 auto-stream frames.
 * Returns: 0 = ok, -2 = waiting clock, -1 = SD error.
 * out_worn_seen is set if any worn 0x11 frame arrived, out_off_seen if off-finger/charger,
 * out_standby if no sign of life came for too long (also when nothing arrived at all). */
static int live_rec_drain_auto(oxyii_live_rec_t *rec, bool *out_any_auto,
                               bool *out_worn_seen, bool *out_off_seen,
                               bool *out_standby)
{
    *out_any_auto = false;
    *out_worn_seen = false;
    *out_off_seen = false;
    *out_standby = false;
    if (!s_auto_pop) return -1;

    while (auto_q_pop(s_auto_pop)) {
        *out_any_auto = true;
        uint8_t op = s_auto_pop->op;
        int len = s_auto_pop->len;
        const uint8_t *buf = s_auto_pop->data;
        int64_t rx_us = s_auto_pop->rx_us;

        if (op == OP_AUTO_PARAM && len >= 14) {
            uint16_t pkt_cnt   = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
            uint8_t  rec_flag  = buf[4];
            uint8_t  state     = buf[5];
            uint8_t  spo2      = buf[6];
            uint8_t  pi_raw    = buf[7];   /* RtParam [7]: PI * 10 (0.1% units) */
            uint16_t hr_u16    = (uint16_t)buf[8] | ((uint16_t)buf[9] << 8);
            uint8_t  hr        = (hr_u16 <= 250u) ? (uint8_t)hr_u16 : 255u;
            uint8_t  flag_b    = buf[10];  /* RtParam [10]: pulse/status flag */
            uint8_t  motion    = buf[11];  /* RtParam [11]: body motion */
            uint8_t  bat_state = buf[12];  /* RtParam [12]: 1=charging, 2=charged */
            uint8_t  bat       = buf[13];
            uint16_t ppg_cnt = (len >= 26)
                                   ? ((uint16_t)buf[24] | ((uint16_t)buf[25] << 8))
                                   : (uint16_t)(rec->sec_ppg_cnt > 65535u ? 65535u : rec->sec_ppg_cnt);
            if (!ox_oxyii_rt_param_worn(bat_state, state)) {
                *out_off_seen = true;
                continue;
            }
            *out_worn_seen = true;
            bool v_ok = ox_live_vitals_valid(spo2, hr_u16);
            int64_t sec = rx_us / 1000000LL;

            ox_live_row_action_t act = ox_live_eval_row(live_rec_state(rec), v_ok, rec->sec_ppg_cnt,
                                                        live_rec_now_ms(), &rec->last_life_ms);
            if (act == OX_LIVE_ROW_STANDBY) {
                *out_standby = true;
                break;
            }
            if (act == OX_LIVE_ROW_WARMING) {
                rec->sec_ppg_cnt = 0;
                continue;
            }
            if (!rec->active) {
                esp_err_t oe = live_rec_open_or_resume(rec);
                if (oe == ESP_ERR_INVALID_STATE) return -2;
                if (oe != ESP_OK) return -1;
            }
            /* One row per second.  A row whose second is already written (clock set back)
             * is still a sign of life, so a time sync never ends a recording. */
            if (sec > rec->last_metrics_sec &&
                !live_rec_emit_metrics_row(rec, sec, (long)(rx_us % 1000000LL),
                                           pkt_cnt, state, rec_flag, spo2, hr,
                                           motion, flag_b, pi_raw, bat, ppg_cnt)) {
                ESP_LOGE(TAG, "live PPG SD metrics error — closing files");
                live_rec_pause(rec);
                return -1;
            }
        } else if (op == OP_AUTO_PPG && len >= 11) {
            if (!oxyii_ensure_ppg_buffers()) return -1;
            uint16_t declared = 0;
            uint16_t valid = decode_oxyii_ppg_payload(buf, len, 0, OX_OXYII_PPG_BATCH_CAP,
                                                      s_ppg_ch1, s_ppg_ch2, s_ppg_flg,
                                                      &declared);
            if (declared > valid) s_link.now.cut_ppg += (uint32_t)declared - valid;
            rec->sec_ppg_cnt += valid;
            if (valid == 0 || !rec->active || live_rec_is_silent(rec)) continue;
            ox_link_ppg(&s_link, rx_us, valid, 0u);
            if (!live_rec_push_ppg_samples(rec, rx_us, valid, 0u)) {
                ESP_LOGE(TAG, "live PPG SD write error — closing files");
                live_rec_pause(rec);
                return -1;
            }
        } else if (op == OP_AUTO_ACC && len >= 8) {
            if (!rec->active || live_rec_is_silent(rec)) continue;
            if (!live_rec_push_acc_packet(rec, rx_us, buf, len)) {
                ESP_LOGE(TAG, "live ACC SD write error — closing files");
                live_rec_pause(rec);
                return -1;
            }
        }
    }
    if (live_rec_is_silent(rec)) *out_standby = true;
    if (*out_standby)
        ESP_LOGW(TAG, "live PPG: no sign of life in the auto-stream — entering standby");
    return 0;
}

static bool oxyii_wait_connected(int total_ms)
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
static bool oxyii_finalize_pull_loop(bool *pulled_any, bool was_worn, bool *reworn)
{
    if (reworn) *reworn = false;
    if (pulled_any) *pulled_any = false;
    ESP_LOGI(TAG, "watch: off-finger — waiting 3s for ring to finalize recording");
    if (!oxyii_wait_connected(3000)) return false;

    bool any = false;
    bool pull_ok = do_pull_and_mark(&any);
    int max_retries = was_worn ? 3 : 2;
    for (int r = 0; r < max_retries && pull_ok && !any; r++) {
        ESP_LOGI(TAG, "watch: no new files yet — waiting 5s for ring to finalize (%d/%d)",
                 r + 1, max_retries);
        if (!oxyii_wait_connected(5000)) {
            pull_ok = false;
            break;
        }
        if (oxyii_off_finger() == 0) {
            ESP_LOGI(TAG, "watch: ring re-worn during finalize wait — resuming monitoring");
            if (reworn) *reworn = true;
            pull_ok = false;
            break;
        }
        pull_ok = do_pull_and_mark(&any);
    }
    if (pulled_any) *pulled_any = any;
    return pull_ok;
}

static bool oxyii_try_off_finger_pull(const char *cand_addr, bool *pulled_any,
                                      bool was_worn, bool *reworn)
{
    if (reworn) *reworn = false;
    char serial[32] = {0}, firmware[16] = {0};
    esp_err_t info_rc = oxyii_get_info(serial, sizeof(serial), firmware, sizeof(firmware));
    if (info_rc != ESP_OK) {
        ESP_LOGW(TAG, "watch: get_info failed after off-finger (%s, conn=%d)",
                 esp_err_to_name(info_rc),
                 s_conn_handle == BLE_HS_CONN_HANDLE_NONE ? -1 : (int)s_conn_handle);
        return false;
    }
    if (serial[0] == '\0' || strcmp(serial, s_serial) != 0) {
        ESP_LOGW(TAG, "watch: serial mismatch (got '%s', want '%s')", serial, s_serial);
        return false;
    }
    strlcpy(s_paired_addr, cand_addr, sizeof(s_paired_addr));
    if (oxyii_prepare_files() != ESP_OK) {
        ESP_LOGW(TAG, "watch: file prep failed");
        return false;
    }
    return oxyii_finalize_pull_loop(pulled_any, was_worn, reworn);
}

/* Off-finger pull tail for OX_PROBE_PERSISTENT (OX_PROBE_LIVE_PPG finalizes live-only). */
static void oxyii_handle_off_finger_sync(const char *cand_addr,
                                         const ble_addr_t *target,
                                         bool was_worn)
{
    if (s_synced_this_idle && !was_worn) {
        ESP_LOGI(TAG, "watch: ring off-finger / charging (already synced) — standby");
        do_disconnect();
        s_presence_served = true;
        s_served_at = xTaskGetTickCount();
        return;
    }

    ESP_LOGI(TAG, "watch: off-finger detected — upgrading to full session");
    if (s_negotiated_mtu <= 23) {
        clear_op_sem();
        ble_gattc_exchange_mtu(s_conn_handle, on_mtu, NULL);
        wait_op(2000);
    }

    bool pulled_any = false;
    bool pull_ok = false;
    bool reworn = false;
    if (oxyii_session_open() == ESP_OK) {
        pull_ok = oxyii_try_off_finger_pull(cand_addr, &pulled_any, was_worn, &reworn);
    } else {
        ESP_LOGW(TAG, "watch: session open failed after off-finger");
    }

    if (!pull_ok && !reworn && target != NULL && s_paired) {
        ESP_LOGI(TAG, "watch: off-finger pull interrupted — reconnecting once to pull ring file");
        do_disconnect();
        vTaskDelay(pdMS_TO_TICKS(1500));
        if (s_paired &&
            do_connect_and_discover((ble_addr_t *)target, true) == ESP_OK &&
            oxyii_session_open() == ESP_OK) {
            pull_ok = oxyii_try_off_finger_pull(cand_addr, &pulled_any, false, &reworn);
        }
    }

    do_disconnect();

    if (reworn) {
        s_synced_this_idle = false;
        return;
    }

    if (pull_ok) {
        s_presence_served = true;
        s_synced_this_idle = true;
        s_served_at = xTaskGetTickCount();
        s_pull_fail_count = 0;
        ESP_LOGI(TAG, "sync window served — no reconnect; ring powers off on its own");
    } else if (!s_presence_served) {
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
}

/* Stop ring-side 0x10 auto-streaming cleanly before dropping out of auto-stream
 * mode or falling back to 0x04/0x05 polling. Keep s_auto_stream_active set while
 * OP_SETUP(0x00) is in flight so incoming 0x11/0x13/0x14 frames continue routing
 * to s_auto_q rather than racing with s_resp_sem. */
static void oxyii_stop_auto_stream(void)
{
    if (!s_auto_stream_active) return;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        s_rx_reset_req = true;
        uint8_t off_mask = 0x00;
        oxyii_request(OP_SETUP, &off_mask, 1, true, 1000);
    }
    s_auto_stream_active = false;
    s_rx_reset_req = true;
    s_link.now.q_left += (uint32_t)((s_auto_head + OX_AUTO_Q_SLOTS - s_auto_tail) % OX_AUTO_Q_SLOTS);
    auto_q_reset();
}

/* ── Background watch: scan-only, connect only in the END window ──── */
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
         * falls back to an unrelated device (e.g. ER1-LW ECG Holter). */
        int idx = (s_scan_count > 0) ? find_paired_in_scan() : -1;
        if (idx < 0) {
            if (s_scan_count > 0) {
                ESP_LOGD(TAG, "paired ring (%s / '%s') not in %d scan result(s) — ignoring other device(s)",
                         s_paired_addr, s_ble_name, s_scan_count);
            }
            if (s_ring_present)
                ESP_LOGI(TAG, "ring gone — next appearance is a new sync window");
            if (s_probe_mode == OX_PROBE_LIVE_PPG && s_live_rec.resumable &&
                (xTaskGetTickCount() - s_live_rec.last_sample_tick) >= pdMS_TO_TICKS(OX_LIVE_RESUME_WINDOW_MS)) {
                ESP_LOGI(TAG, "live PPG: ring absent past resume window (%ds) — finalizing %s",
                         OX_LIVE_RESUME_WINDOW_MS / 1000, s_live_rec.recording_id);
                live_rec_finalize_fallback(&s_live_rec);
                live_rec_reset(&s_live_rec);
            }
            s_ring_present = false;
            if (s_presence_served)
                s_presence_served = false;
            s_synced_this_idle = false;
            s_f1_fail_count = 0;
            s_pull_fail_count = 0;
            s_connect_fail_count = 0;
            xSemaphoreGive(s_ops_mtx);
            continue;
        }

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
            /* Never reconnect during END — a connection resets the
             * ring's power-off timer (measured). Passive scans only.
             * After the expected END window, resume checking wear state and
             * clear served so the next observed take-off pulls. */
            if ((xTaskGetTickCount() - s_served_at) < pdMS_TO_TICKS(OX_END_WINDOW_MS)) {
                xSemaphoreGive(s_ops_mtx);
                continue;
            }
            ESP_LOGI(TAG, "watch: still advertising past END window; checking wear state");
            s_presence_served = false;
            s_f1_fail_count = 0;
            s_pull_fail_count = 0;
            s_connect_fail_count = 0;
        }

        /* ── Persistent / Live PPG mode ────────────────────────────────
         * Hold one GATT connection while worn.  Persistent mode polls LIVE_B
         * (0x04) every 30 s and downloads stored ring files on off-finger;
         * Live PPG mode opens a session, captures 0x10(0x0D) auto-stream
         * (or 0x04/0x05 polled fallback) into /PPG/, and finalizes live-only
         * into SNTv4 on off-finger. */
        set_state(OX_STATUS_CONNECTING);

        if (do_connect_and_discover(&s_scan[idx].addr, false) != ESP_OK) {
            ESP_LOGW(TAG, "watch: connect failed: %s", s_error);
            do_disconnect();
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

        bool persist_authed = false;
        if (s_probe_mode == OX_PROBE_PERSISTENT && s_live_b_needs_auth) {
            persist_authed = oxyii_persistent_auth();
            ESP_LOGI(TAG, "watch: persistent AUTH %s", persist_authed ? "ok" : "failed");
            /* Ring didn't negotiate a key: it is a plaintext ring after all,
             * so go back to unauthenticated LIVE_B next time. */
            if (!persist_authed) s_live_b_needs_auth = false;
        }

        bool session_opened = false;
        bool auto_seen = false;
        bool auto_rearmed = false;
        TickType_t auto_start_tick = 0;
        TickType_t auto_last_tick = 0;
        TickType_t off_since_tick = 0;
        bool was_worn = false;
        bool pulled = false;
        int consec_err = 0;
        while (s_paired && !pulled) {
            bool mode_live = (s_probe_mode == OX_PROBE_LIVE_PPG);
            if (!mode_live && (s_live_rec.active || session_opened)) {
                oxyii_stop_auto_stream();
                live_rec_pause(&s_live_rec);
                break;
            }
                if (mode_live && !session_opened) {
                    clear_op_sem();
                    ble_gattc_exchange_mtu(s_conn_handle, on_mtu, NULL);
                    wait_op(1500);
                    if (oxyii_session_open() != ESP_OK) {
                        ESP_LOGW(TAG, "live PPG: session open failed");
                        break;
                    }
                    session_opened = true;
                    /* Confirm wear state via 0x04 before enabling auto-stream.
                     * When resuming a paused live night, debounce off-finger for 12 s
                     * so a brief hand-wash / ring adjustment doesn't split the night. */
                    int worn_chk = oxyii_off_finger();
                    if (worn_chk == 1 && s_live_rec.resumable &&
                        (s_live_rec.metrics_rows > 0 || s_live_rec.raw_sample_idx > 0)) {
                        ESP_LOGI(TAG, "live PPG: 0x04 reports off-finger on resume — debouncing %ds before finalizing",
                                 OX_LIVE_OFF_FINGER_DEBOUNCE);
                        TickType_t deb_start = xTaskGetTickCount();
                        while (s_paired && s_probe_mode == OX_PROBE_LIVE_PPG &&
                               s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
                               (xTaskGetTickCount() - deb_start) < pdMS_TO_TICKS(OX_LIVE_OFF_FINGER_DEBOUNCE * 1000)) {
                            vTaskDelay(pdMS_TO_TICKS(1000));
                            if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) break;
                            int rc2 = oxyii_off_finger();
                            if (rc2 == 0) {
                                worn_chk = 0;
                                break;
                            }
                            if (rc2 < 0) worn_chk = -1;
                        }
                    }
                    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
                        break;
                    }
                    if (worn_chk == 1) {
                        ESP_LOGI(TAG, "live PPG: 0x04 reports off-finger at connect");
                        do_disconnect();
                        if (live_rec_finalize_fallback(&s_live_rec)) {
                            s_synced_this_idle = true;
                        }
                        s_presence_served = true;
                        s_served_at = xTaskGetTickCount();
                        s_pull_fail_count = 0;
                        live_rec_reset(&s_live_rec);
                        pulled = true;
                        break;
                    }
                    s_live_rec.last_life_ms = live_rec_now_ms();
                    s_live_rec.sec_ppg_cnt = 0;
                    auto_q_reset();
                    ox_link_seq_restart(&s_link);
                    uint8_t auto_mask = OX_AUTO_MASK_PPG_ACC;
                    if (s_auto_q && s_auto_pop &&
                        oxyii_request(OP_SETUP, &auto_mask, 1, true, 2000) == ESP_OK) {
                        s_auto_stream_active = true;
                        auto_seen = false;
                        auto_rearmed = false;
                        auto_start_tick = xTaskGetTickCount();
                        auto_last_tick = auto_start_tick;
                        ESP_LOGI(TAG, "live PPG: enabled auto-stream 0x10(0x%02x) -> 0x11+0x13+0x14",
                                 OX_AUTO_MASK_PPG_ACC);
                    }
                }

                TickType_t tick_start = xTaskGetTickCount();
                int off = 0;
                bool auto_worn_seen = false;
                bool standby = false;
                if (mode_live && s_auto_stream_active) {
                    bool any_auto = false, off_seen = false;
                    int drc = live_rec_drain_auto(&s_live_rec, &any_auto,
                                                  &auto_worn_seen, &off_seen,
                                                  &standby);
                    if (drc < 0) {
                        off = drc;
                    } else if (standby) {
                        off = 1;
                    } else if (any_auto) {
                        auto_seen = true;
                        auto_rearmed = false;
                        auto_last_tick = xTaskGetTickCount();
                        if (auto_worn_seen) {
                            off_since_tick = 0;
                        } else if (off_seen || off_since_tick != 0) {
                            off = 1;
                        }
                    } else {
                        TickType_t now_t = xTaskGetTickCount();
                        if (!auto_seen && (now_t - auto_start_tick) > pdMS_TO_TICKS(3000)) {
                            s_link.now.fallback++;
                            ESP_LOGW(TAG, "live PPG: auto-stream 0x10(0x0D) silent — falling back to 0x04/0x05 polling");
                            oxyii_stop_auto_stream();
                            off = live_rec_step(&s_live_rec);
                        } else if (auto_seen && (now_t - auto_last_tick) > pdMS_TO_TICKS(5000)) {
                            uint8_t auto_mask = OX_AUTO_MASK_PPG_ACC;
                            if (!auto_rearmed) {
                                s_rx_reset_req = true;
                                s_link.now.rearm++;
                                ox_link_seq_restart(&s_link);
                                if (oxyii_request(OP_SETUP, &auto_mask, 1, true, 2000) == ESP_OK) {
                                    auto_rearmed = true;
                                    auto_last_tick = xTaskGetTickCount();
                                    ESP_LOGW(TAG, "live PPG: auto-stream stalled >5s — re-enabled 0x10(0x%02x)",
                                             OX_AUTO_MASK_PPG_ACC);
                                } else {
                                    s_link.now.fallback++;
                                    ESP_LOGW(TAG, "live PPG: auto-stream stalled — falling back to 0x04/0x05 polling");
                                    oxyii_stop_auto_stream();
                                    off = live_rec_step(&s_live_rec);
                                }
                            } else {
                                s_link.now.fallback++;
                                ESP_LOGW(TAG, "live PPG: auto-stream stalled — falling back to 0x04/0x05 polling");
                                oxyii_stop_auto_stream();
                                off = live_rec_step(&s_live_rec);
                            }
                        } else if (off_since_tick != 0) {
                            off = 1;
                        }
                    }
                } else {
                    off = mode_live ? live_rec_step(&s_live_rec) : oxyii_off_finger();
                }

                if (off == 1) {
                    if (mode_live) {
                        if (!standby && s_auto_stream_active &&
                            s_live_rec.metrics_rows == 0 && s_live_rec.raw_sample_idx == 0) {
                            /* 0x11 may report state=0 before locking or use a different flag;
                             * double-check with 0x04 and fall back to polling if still worn. */
                            oxyii_stop_auto_stream();
                            if (oxyii_off_finger() == 0) {
                                s_link.now.fallback++;
                                ESP_LOGW(TAG, "live PPG: 0x11 reported off-finger while 0x04 is worn — falling back to 0x04/0x05 polling");
                                off_since_tick = 0;
                                off = live_rec_step(&s_live_rec);
                                if (off != 1) {
                                    consec_err = 0;
                                    set_state(s_live_rec.active ? OX_STATUS_RECORDING_PPG : OX_STATUS_MONITORING);
                                    vTaskDelay(pdMS_TO_TICKS(OX_LIVE_PPG_POLL_MS));
                                    continue;
                                }
                            }
                        }
                        if (!standby &&
                            (s_live_rec.metrics_rows > 0 || s_live_rec.raw_sample_idx > 0)) {
                            if (off_since_tick == 0) {
                                off_since_tick = xTaskGetTickCount();
                                ESP_LOGI(TAG, "live PPG: off-finger detected — debouncing %ds before live-only finalization",
                                         OX_LIVE_OFF_FINGER_DEBOUNCE);
                            }
                            if ((xTaskGetTickCount() - off_since_tick) <
                                pdMS_TO_TICKS(OX_LIVE_OFF_FINGER_DEBOUNCE * 1000)) {
                                vTaskDelay(pdMS_TO_TICKS(250));
                                if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
                                    ESP_LOGI(TAG, "watch: connection dropped during off-finger debounce — pausing");
                                    break;
                                }
                                continue;
                            }
                        }
                        oxyii_stop_auto_stream();
                        live_rec_pause(&s_live_rec);
                        do_disconnect();
                        if (live_rec_finalize_fallback(&s_live_rec)) {
                            s_synced_this_idle = true;
                        }
                        s_presence_served = true;
                        s_served_at = xTaskGetTickCount();
                        s_pull_fail_count = 0;
                        live_rec_reset(&s_live_rec);
                        pulled = true;
                        break;
                    }
                    oxyii_handle_off_finger_sync(cand_addr, &s_scan[idx].addr, was_worn);
                    pulled = true;
                    break;
                } else if (off == 0 || off == 2 || off == -2) {
                    consec_err = 0;
                    if (off == 0) was_worn = true;
                    if (!s_auto_stream_active || auto_worn_seen)
                        off_since_tick = 0;
                    s_synced_this_idle = false;
                    set_state(mode_live
                                  ? (s_live_rec.active ? OX_STATUS_RECORDING_PPG : OX_STATUS_MONITORING)
                                  : OX_STATUS_MONITORING);
                    if (mode_live) {
                        if (s_auto_stream_active) {
                            vTaskDelay(pdMS_TO_TICKS(150));
                        } else {
                            TickType_t elapsed = xTaskGetTickCount() - tick_start;
                            TickType_t target = pdMS_TO_TICKS(OX_LIVE_PPG_POLL_MS);
                            if (elapsed < target) {
                                vTaskDelay(target - elapsed);
                            }
                        }
                    } else {
                        for (int w = 0;
                             w < OX_PERSISTENT_POLL_MS && s_paired &&
                             s_probe_mode == OX_PROBE_PERSISTENT &&
                             s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
                             w += 500) {
                            vTaskDelay(pdMS_TO_TICKS(500));
                        }
                    }
                    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
                        ESP_LOGI(TAG, "watch: persistent connection dropped — will reconnect");
                        break;
                    }
                } else {
                    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
                        ESP_LOGI(TAG, "watch: connection dropped during poll — will reconnect");
                        break;
                    }
                    if (++consec_err < 3) {
                        ESP_LOGW(TAG, "watch: LIVE_B transient error (%d/3) — retrying", consec_err);
                        vTaskDelay(pdMS_TO_TICKS(500));
                        continue;
                    }
                    /* Ring ignores unauthenticated LIVE_B (fw 2D010004): drop and
                     * reconnect with AUTH up front from now on. */
                    if (!mode_live && !persist_authed && !s_live_b_needs_auth) {
                        s_live_b_needs_auth = true;
                        ESP_LOGW(TAG, "watch: LIVE_B unanswered x3 — will AUTH first on reconnect");
                    }
                    ESP_LOGW(TAG, "watch: LIVE_B error x3 — dropping connection");
                    break;
                }
            }

        if (!pulled) {
            /* Pause (flush+fsync+close) without discarding s_live_rec.resumable,
             * so a toilet break or BLE drop seamlessly appends to the same night's CSVs.
             * If unpairing requested this exit, discard the live session too. */
            oxyii_stop_auto_stream();
            if (!s_paired)
                live_rec_reset(&s_live_rec);
            else
                live_rec_pause(&s_live_rec);
            do_disconnect();
        }
        set_state(OX_STATUS_PAIRED);
        xSemaphoreGive(s_ops_mtx);
    }
}

/* ── Public API (driver vtable) ───────────────────────────────────── */
static void oxyii_init(void)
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
    s_resp_buf = heap_caps_malloc(OXYII_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_resp_payload = heap_caps_malloc(OXYII_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_rx_scratch = heap_caps_malloc(OXYII_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_tx_enc_buf = heap_caps_malloc(OXYII_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_tx_frame_buf = heap_caps_malloc(OXYII_MAX_FRAME, MALLOC_CAP_SPIRAM);
    s_auto_q = heap_caps_calloc(OX_AUTO_Q_SLOTS, sizeof(oxyii_auto_slot_t),
                                MALLOC_CAP_SPIRAM);
    s_auto_pop = heap_caps_calloc(1, sizeof(oxyii_auto_slot_t),
                                  MALLOC_CAP_SPIRAM);
    if (!s_scan || !s_resp_buf || !s_resp_payload || !s_rx_scratch ||
        !s_tx_enc_buf || !s_tx_frame_buf) {
        ESP_LOGE(TAG, "init: failed to allocate PSRAM buffers");
        return;
    }

    load_paired_from_nvs();
    ox_store_ensure_dirs();
    if (sd_storage_is_ready()) oximetry_canonical_ensure_dirs();

    if (s_paired)
        set_state(OX_STATUS_PAIRED);

    TaskHandle_t h = psram_task_create(pull_task, "ox_pull", 16384, NULL, 3,
                                       tskNO_AFFINITY, NULL, NULL);
    if (!h) {
        ESP_LOGW(TAG, "failed to create pull task");
    }
    TaskHandle_t migration = psram_task_create(canonical_migration_task,
                                               "ox_migrate", 16384, NULL, 1,
                                               0, NULL, NULL);
    if (!migration) ESP_LOGW(TAG, "failed to create canonical migration task");
}

static esp_err_t oxyii_scan(int timeout_sec)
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

static cJSON *oxyii_get_scan_results(void)
{
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < s_scan_count; i++) {
        cJSON *e = cJSON_CreateObject();
        char addr_str[18];
        addr_to_str(&s_scan[i].addr, addr_str, sizeof(addr_str));
        cJSON_AddStringToObject(e, "addr", addr_str);
        cJSON_AddStringToObject(e, "name", s_scan[i].name);
        cJSON_AddNumberToObject(e, "rssi", s_scan[i].rssi);
        cJSON_AddStringToObject(e, "type", "oxyii");
        cJSON_AddItemToArray(arr, e);
    }
    return arr;
}

static esp_err_t oxyii_pair(const char *addr_str)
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

    TaskHandle_t h = psram_task_create(pair_task, "ox_pair", 12288, pa, 5,
                                       tskNO_AFFINITY, NULL, NULL);
    if (!h) {
        free(pa);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void oxyii_forget(void)
{
    s_paired = false;
    bool locked = s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(5000)) == pdTRUE;
    if (locked) {
        do_disconnect();
        live_rec_reset(&s_live_rec);
    } else {
        ESP_LOGW(TAG, "forget: ops mutex busy — clearing paired state without live reset");
    }
    s_ring_drift_ms = 0;
    s_ring_drift_valid = false;
    s_ring_rtc_reset = false;
    s_presence_served = false;
    s_synced_this_idle = false;
    s_pull_fail_count = 0;
    s_connect_fail_count = 0;
    ESP_LOGI(TAG, "unpaired ring '%s' (serial=%s)", s_ble_name, s_serial);
    s_serial[0] = '\0';
    s_firmware[0] = '\0';
    s_live_b_needs_auth = false;
    s_auth_no_serial = false;
    s_name_prefix[0] = '\0';
    s_ble_name[0] = '\0';
    s_paired_addr[0] = '\0';

    nvs_writer_run(do_erase_nvs, NULL);
    ox_store_delete_paired();

    if (locked) xSemaphoreGive(s_ops_mtx);
    set_state(OX_STATUS_IDLE);
}

static const char *oxyii_get_status(void)
{
    return s_status;
}

static const char *oxyii_get_error(void)
{
    return s_error;
}

static bool oxyii_is_paired(void)
{
    return s_paired;
}

static cJSON *oxyii_get_paired_info(void)
{
    if (!s_paired) return NULL;
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "serial", s_serial);
    if (s_firmware[0]) cJSON_AddStringToObject(info, "firmware", s_firmware);
    if (s_name_prefix[0]) cJSON_AddStringToObject(info, "name_prefix", s_name_prefix);
    if (s_ble_name[0]) cJSON_AddStringToObject(info, "ble_name", s_ble_name);
    if (s_paired_addr[0]) cJSON_AddStringToObject(info, "addr", s_paired_addr);
    cJSON_AddStringToObject(info, "driver", "wellue_oxyii");
    return info;
}

static ox_probe_mode_t oxyii_get_probe_mode(void)
{
    return s_probe_mode;
}

static esp_err_t oxyii_set_probe_mode(ox_probe_mode_t mode)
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

const ox_driver_ops_t oxyii_driver_ops = {
    .init             = oxyii_init,
    .scan             = oxyii_scan,
    .get_scan_results = oxyii_get_scan_results,
    .pair             = oxyii_pair,
    .forget           = oxyii_forget,
    .get_status       = oxyii_get_status,
    .get_error        = oxyii_get_error,
    .is_paired        = oxyii_is_paired,
    .get_paired_info  = oxyii_get_paired_info,
    .get_probe_mode   = oxyii_get_probe_mode,
    .set_probe_mode   = oxyii_set_probe_mode,
};
