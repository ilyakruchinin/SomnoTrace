/*
 * SomnoTrace - Project S pure logic: domain, pairing, unit IDs, dispositions, ledger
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

#include "projects_core.h"
#include "projects_crypto.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ── Domain field ─────────────────────────────────────────────────── */

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

ps_dom_err_t ps_domain_canon(const char *in, char *out, size_t out_cap)
{
    if (out && out_cap) out[0] = '\0';
    if (!in || !out || out_cap < PS_DOMAIN_MAX + 1) return PS_DOM_EMPTY;

    while (is_space(*in)) in++;
    size_t n = strlen(in);
    while (n > 0 && is_space(in[n - 1])) n--;
    if (n == 0) return PS_DOM_EMPTY;

    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)in[i] >= 0x80) return PS_DOM_NOT_ASCII;
    }
    for (size_t i = 0; i + 2 < n; i++) {
        if (in[i] == ':' && in[i + 1] == '/' && in[i + 2] == '/') return PS_DOM_SCHEME;
    }
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '/' || in[i] == '?' || in[i] == '#') return PS_DOM_PATH;
    }
    for (size_t i = 0; i < n; i++) {
        if (in[i] == ':') return PS_DOM_PORT;
    }
    if (n > PS_DOMAIN_MAX) return PS_DOM_TOO_LONG;

    char buf[PS_DOMAIN_MAX + 1];
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    buf[n] = '\0';
    if (buf[n - 1] == '.') return PS_DOM_TRAILING_DOT;

    int labels = 0;
    bool last_numeric = false;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && buf[i] != '.') continue;
        size_t len = i - start;
        if (len < 1 || len > 63) return PS_DOM_BAD_LABEL;
        if (buf[start] == '-' || buf[i - 1] == '-') return PS_DOM_BAD_LABEL;
        bool numeric = true;
        for (size_t k = start; k < i; k++) {
            char c = buf[k];
            bool digit = (c >= '0' && c <= '9');
            if (!digit) numeric = false;
            if (!(digit || (c >= 'a' && c <= 'z') || c == '-')) return PS_DOM_BAD_LABEL;
        }
        labels++;
        last_numeric = numeric;
        start = i + 1;
    }
    if (labels < 2) return PS_DOM_ONE_LABEL;
    if (last_numeric) return PS_DOM_IP;

    memcpy(out, buf, n + 1);
    return PS_DOM_OK;
}

const char *ps_domain_err_text(ps_dom_err_t e)
{
    switch (e) {
    case PS_DOM_OK:           return "OK";
    case PS_DOM_EMPTY:        return "Enter a domain, for example example.com";
    case PS_DOM_TOO_LONG:     return "The domain is too long (200 characters at most)";
    case PS_DOM_NOT_ASCII:    return "Use the plain ASCII form of the domain";
    case PS_DOM_SCHEME:       return "Enter the domain only, without https://";
    case PS_DOM_PORT:         return "Enter the domain only, without a port";
    case PS_DOM_PATH:         return "Enter the domain only, without a path";
    case PS_DOM_TRAILING_DOT: return "Remove the trailing dot";
    case PS_DOM_IP:           return "An IP address is not accepted; enter a domain";
    case PS_DOM_ONE_LABEL:    return "Enter a full domain such as example.com";
    case PS_DOM_BAD_LABEL:    return "The domain contains an invalid part";
    }
    return "Invalid domain";
}

bool ps_upload_host(const char *base, char *out, size_t out_cap)
{
    if (!base || !base[0] || !out) return false;
    int n = snprintf(out, out_cap, "upload.%s", base);
    return n > 0 && (size_t)n < out_cap;
}

/* ── Encodings ────────────────────────────────────────────────────── */

size_t ps_b64(const uint8_t *in, size_t n, char *out, size_t cap, bool url)
{
    static const char std[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char safe[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char *a = url ? safe : std;
    size_t need = url ? (n * 4 + 2) / 3 : ((n + 2) / 3) * 4;
    if (!out || cap < need + 1) return 0;
    size_t o = 0;
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = a[(v >> 18) & 63];
        out[o++] = a[(v >> 12) & 63];
        out[o++] = a[(v >> 6) & 63];
        out[o++] = a[v & 63];
    }
    size_t rem = n - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = a[(v >> 18) & 63];
        out[o++] = a[(v >> 12) & 63];
        if (!url) { out[o++] = '='; out[o++] = '='; }
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = a[(v >> 18) & 63];
        out[o++] = a[(v >> 12) & 63];
        out[o++] = a[(v >> 6) & 63];
        if (!url) out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

size_t ps_b32(const uint8_t *in, size_t n, char *out, size_t cap)
{
    static const char a[] = "abcdefghijklmnopqrstuvwxyz234567";
    size_t need = (n * 8 + 4) / 5;
    if (!out || cap < need + 1) return 0;
    size_t o = 0;
    uint32_t buf = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        buf = (buf << 8) | in[i];
        bits += 8;
        while (bits >= 5) {
            out[o++] = a[(buf >> (bits - 5)) & 31];
            bits -= 5;
        }
    }
    if (bits > 0) out[o++] = a[(buf << (5 - bits)) & 31];
    out[o] = '\0';
    return o;
}

bool ps_is_id(const char *s)
{
    if (!s || strlen(s) != PS_ID_LEN) return false;
    for (const char *p = s; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '2' && *p <= '7'))) return false;
    }
    return true;
}

/* ── Pairing ──────────────────────────────────────────────────────── */

void ps_bearer_make(const uint8_t rnd[32], char *out, size_t cap)
{
    if (!out || cap < PS_BEARER_LEN + 1) {
        if (out && cap) out[0] = '\0';
        return;
    }
    memcpy(out, "sc_dev_", 7);
    ps_b64(rnd, 32, out + 7, cap - 7, true);
}

bool ps_bearer_valid(const char *b)
{
    if (!b || strlen(b) != PS_BEARER_LEN || strncmp(b, "sc_dev_", 7) != 0) return false;
    for (const char *p = b + 7; *p; p++) {
        char c = *p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    return true;
}

bool ps_pairing_request(const char *bearer, const char *base, char *out, size_t cap)
{
    if (!ps_bearer_valid(bearer) || !base || !base[0] || !out) return false;
    uint8_t d[32];
    ps_sha256(bearer, strlen(bearer), d);
    char dig[PS_DIGEST_LEN + 1];
    ps_b64(d, sizeof(d), dig, sizeof(dig), true);
    int n = snprintf(out, cap, "psr1.%s.%s", dig, base);
    return n > 0 && (size_t)n < cap;
}

bool ps_code_normalise(const char *in, char *out, size_t cap)
{
    static const char alpha[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    if (!in || !out || cap < PS_CODE_LEN + 1) return false;
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == ' ' || c == '-' || c == '\t') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (!strchr(alpha, c) || c == '\0') return false;
        if (o >= PS_CODE_LEN) return false;
        out[o++] = c;
    }
    out[o] = '\0';
    return o == PS_CODE_LEN;
}

const char *ps_state_name(ps_slot_state_t s)
{
    switch (s) {
    case PS_ST_PENDING: return "pending";
    case PS_ST_ACTIVE:  return "active";
    case PS_ST_STOPPED: return "stopped";
    default:            return "none";
    }
}

ps_dest_decision_t ps_dest_decide(const char *old_dest, const char *new_dest)
{
    if (old_dest && new_dest && old_dest[0] && strcmp(old_dest, new_dest) == 0)
        return PS_DEST_KEEP;
    return PS_DEST_RESET;
}

ps_activate_result_t ps_activate_classify(int st, const char *code, const char *body_state)
{
    const char *c = code ? code : "";
    if (st >= 200 && st < 300) {
        return (body_state && strcmp(body_state, "active") == 0) ? PS_ACT_RES_ACTIVE
                                                                 : PS_ACT_RES_RETRY;
    }
    if (st == 401) {
        return strcmp(c, "invalid_code") == 0 ? PS_ACT_RES_WRONG_CODE : PS_ACT_RES_RESTART;
    }
    if (st == 400) return PS_ACT_RES_BAD_REQUEST;
    return PS_ACT_RES_RETRY;
}

ps_slot_state_t ps_activate_next_state(ps_activate_result_t r)
{
    switch (r) {
    case PS_ACT_RES_ACTIVE:  return PS_ST_ACTIVE;
    case PS_ACT_RES_RESTART: return PS_ST_NONE;
    default:                 return PS_ST_PENDING;
    }
}

/* ── Unit IDs ─────────────────────────────────────────────────────── */

static void hmac_id(const uint8_t salt[16], const char *msg, char *out, size_t cap)
{
    uint8_t mac[32];
    char b32[64];
    ps_hmac_sha256(salt, 16, msg, strlen(msg), mac);
    ps_b32(mac, sizeof(mac), b32, sizeof(b32));
    if (cap < PS_ID_LEN + 1) {
        if (cap) out[0] = '\0';
        return;
    }
    memcpy(out, b32, PS_ID_LEN);
    out[PS_ID_LEN] = '\0';
}

void ps_unit_id(const uint8_t salt[16], const char *local_path, int64_t start_s,
                char *out, size_t cap)
{
    char key[384];
    snprintf(key, sizeof(key), "%s|%" PRId64, local_path ? local_path : "", start_s);
    hmac_id(salt, key, out, cap);
}

void ps_idem_key(const uint8_t salt[16], const char *unit_id, int revision,
                 const uint8_t content[8], int gen, char *out, size_t cap)
{
    char key[128];
    snprintf(key, sizeof(key), "idem|%s|%d|%d|%02x%02x%02x%02x%02x%02x%02x%02x",
             unit_id ? unit_id : "", revision, gen,
             content[0], content[1], content[2], content[3],
             content[4], content[5], content[6], content[7]);
    hmac_id(salt, key, out, cap);
}

/* ── Machine and ring identity ────────────────────────────────────── */

static int b64url_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

bool ps_b64url_decode(const char *in, uint8_t *out, size_t want)
{
    if (!in || !out) return false;
    size_t n = strlen(in);
    while (n > 0 && in[n - 1] == '=') n--;
    if ((n * 6) / 8 != want || n % 4 == 1) return false;
    uint32_t buf = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        int v = b64url_val(in[i]);
        if (v < 0) return false;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            out[o++] = (uint8_t)(buf >> (bits - 8));
            bits -= 8;
        }
    }
    return o == want;
}

bool ps_serial_normalise(const char *in, char *out, size_t cap)
{
    if (!in || !out || cap == 0) return false;
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == ' ' || c == '-' || c == '_' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) ||
            o >= PS_SERIAL_MAX || o + 1 >= cap) {
            out[0] = '\0';
            return false;
        }
        out[o++] = c;
    }
    out[o] = '\0';
    if (o < 6) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool ps_hw_id(const uint8_t key[PS_HW_KEY_LEN], int key_v, const char *kind,
              const char *serial, char *out, size_t cap)
{
    if (cap) out[0] = '\0';
    char norm[PS_SERIAL_MAX + 1];
    if (!key || key_v < 1 || cap < PS_ID_LEN + 1 || !kind ||
        (strcmp(kind, "cpap") != 0 && strcmp(kind, "ring") != 0) ||
        !ps_serial_normalise(serial, norm, sizeof(norm)))
        return false;
    char msg[16 + 8 + PS_SERIAL_MAX];
    int head = snprintf(msg, sizeof(msg), "hw-v%d", key_v);
    size_t n = (size_t)head;
    msg[n++] = '\0';
    memcpy(msg + n, kind, strlen(kind));
    n += strlen(kind);
    msg[n++] = '\0';
    memcpy(msg + n, norm, strlen(norm));
    n += strlen(norm);
    uint8_t mac[32];
    char b32[64];
    ps_hmac_sha256(key, PS_HW_KEY_LEN, msg, n, mac);
    ps_b32(mac, sizeof(mac), b32, sizeof(b32));
    memcpy(out, b32, PS_ID_LEN);
    out[PS_ID_LEN] = '\0';
    return true;
}

void ps_display_code(const char *hw, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!ps_is_id(hw) || cap < PS_CODE_SHOW + 1) return;
    for (int i = 0; i < PS_CODE_SHOW; i++) {
        char c = hw[i];
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    out[PS_CODE_SHOW] = '\0';
}

/* ── settings/2 ───────────────────────────────────────────────────── */

void ps_settings_clear(ps_settings_t *s)
{
    s->mode = PS_MODE_UNKNOWN;
    for (int i = 0; i < PS_SET_COUNT; i++) s->v[i] = PS_SET_UNKNOWN;
}

/* Appends to `out` at *o; false when it does not fit. */
static bool put(char *out, size_t cap, size_t *o, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static bool put(char *out, size_t cap, size_t *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *o) return false;
    *o += (size_t)n;
    return true;
}

#define M(mode)   (1u << PS_MODE_##mode)
#define M_ALL     (~0u)
#define M_FIXED   (M(CPAP) | M(APAP) | M(APAP_HER))
#define M_BILEVEL (M(S) | M(ST) | M(T))
#define M_TI      (M(S) | M(ST) | M(VAUTO))

/* One setting: the modes it belongs to, then its options, or its bounds in
 * units of 1/scale. */
typedef struct {
    const char *key;
    uint32_t    modes;
    const char *options[5];
    int         min, max, scale;
} setting_def_t;

#define PRESSURE(k, m) { .key = k, .modes = m, .max = 3000, .scale = 100 }
#define SECONDS(k, m)  { .key = k, .modes = m, .max = 400, .scale = 100 }
#define LEVELS         { "very_low", "low", "medium", "high", "very_high" }

static const setting_def_t SETTINGS[PS_SET_COUNT] = {
    [PS_SET_PRESSURE]       = PRESSURE("pressure", M(CPAP)),
    [PS_SET_PRESSURE_MIN]   = PRESSURE("pressure_min", M(APAP) | M(APAP_HER)),
    [PS_SET_PRESSURE_MAX]   = PRESSURE("pressure_max", M(APAP) | M(APAP_HER)),
    [PS_SET_IPAP]           = PRESSURE("ipap", M_BILEVEL),
    [PS_SET_EPAP]           = PRESSURE("epap", M_BILEVEL | M(ASV)),
    [PS_SET_IPAP_MAX]       = PRESSURE("ipap_max", M(VAUTO)),
    [PS_SET_EPAP_MIN]       = PRESSURE("epap_min", M(VAUTO) | M(ASVAUTO)),
    [PS_SET_EPAP_MAX]       = PRESSURE("epap_max", M(ASVAUTO)),
    [PS_SET_PS]             = PRESSURE("ps", M(VAUTO)),
    [PS_SET_PS_MIN]         = PRESSURE("ps_min", M(ASV) | M(ASVAUTO)),
    [PS_SET_PS_MAX]         = PRESSURE("ps_max", M(ASV) | M(ASVAUTO)),
    [PS_SET_RESP_RATE]      = { "resp_rate", M(ST) | M(T), .max = 500, .scale = 10 },
    [PS_SET_TI_MIN]         = SECONDS("ti_min", M_TI),
    [PS_SET_TI_MAX]         = SECONDS("ti_max", M_TI),
    [PS_SET_TI]             = SECONDS("ti", M(T)),
    [PS_SET_RISE_MS]        = { "rise_ms", M_BILEVEL, .max = 2000, .scale = 1 },
    [PS_SET_TRIGGER]        = { "trigger", M_TI, LEVELS },
    [PS_SET_CYCLE]          = { "cycle", M_TI, LEVELS },
    [PS_SET_EASY_BREATHE]   = { "easy_breathe", M(S), { "off", "on" } },
    [PS_SET_EPR]            = { "epr", M_FIXED, .max = 3, .scale = 1 },
    [PS_SET_EPR_TYPE]       = { "epr_type", M_FIXED, { "full_time", "ramp_only" } },
    [PS_SET_RESPONSE]       = { "response", M(APAP), { "standard", "soft" } },
    [PS_SET_RAMP_MIN]       = { "ramp_min", M_ALL, .max = 60, .scale = 1 },
    [PS_SET_RAMP_PRESSURE]  = PRESSURE("ramp_pressure", M_ALL & ~(M(IVAPS) | M(PAC))),
    [PS_SET_HUMIDITY]       = { "humidity", M_ALL, .max = 8, .scale = 1 },
    [PS_SET_CLIMATE]        = { "climate", M_ALL, { "auto", "manual" } },
    [PS_SET_TUBE_TEMP_MODE] = { "tube_temp_mode", M_ALL, { "off", "on", "auto" } },
    [PS_SET_TUBE_TEMP]      = { "tube_temp", M_ALL, .min = 150, .max = 310, .scale = 10 },
    [PS_SET_MASK]           = { "mask", M_ALL, { "full_face", "nasal", "pillows" } },
    [PS_SET_SMART_START]    = { "smart_start", M_ALL, { "off", "on" } },
    [PS_SET_AB_FILTER]      = { "ab_filter", M_ALL, { "no", "yes" } },
    [PS_SET_PATIENT_VIEW]   = { "patient_view", M_ALL, { "advanced", "simple" } },
};

static bool put_setting(char *out, size_t cap, size_t *o, const setting_def_t *d, int v)
{
    if (d->options[0]) {
        if (v < 0 || v >= (int)(sizeof(d->options) / sizeof(d->options[0])) || !d->options[v])
            return true;
        return put(out, cap, o, ",\"%s\":\"%s\"", d->key, d->options[v]);
    }
    if (d == &SETTINGS[PS_SET_RAMP_MIN] && v == PS_RAMP_AUTO)
        return put(out, cap, o, ",\"%s\":\"auto\"", d->key);
    if (v < d->min || v > d->max) return true;
    if (d->scale == 1) return put(out, cap, o, ",\"%s\":%d", d->key, v);
    if (d->scale == 100 && v % 10)
        return put(out, cap, o, ",\"%s\":%d.%02d", d->key, v / 100, v % 100);
    return put(out, cap, o, ",\"%s\":%d.%d", d->key, v / d->scale, v % d->scale * 10 / d->scale);
}

size_t ps_settings_json(const ps_settings_t *s, char *out, size_t cap)
{
    static const char *const modes[PS_MODE_COUNT] = {
        NULL, "cpap", "apap", "apap_her", "s", "st", "t", "vauto", "asv", "asvauto", "ivaps", "pac",
    };
    if (!s || !out || cap == 0 || s->mode <= PS_MODE_UNKNOWN || s->mode >= PS_MODE_COUNT) return 0;
    size_t o = 0;
    bool ok = put(out, cap, &o, "{\"schema\":\"settings/2\",\"mode\":\"%s\"", modes[s->mode]);
    for (int i = 0; ok && i < PS_SET_COUNT; i++)
        if (SETTINGS[i].modes & (1u << s->mode)) ok = put_setting(out, cap, &o, &SETTINGS[i], s->v[i]);
    if (!ok || !put(out, cap, &o, "}")) {
        out[0] = '\0';
        return 0;
    }
    return o;
}

/* ── Time ─────────────────────────────────────────────────────────── */

/* Days since 1970-01-01 for a proleptic Gregorian date (H. Hinnant). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (*m <= 2));
}

void ps_iso_utc(int64_t t, char *out, size_t cap)
{
    int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
    int64_t sod = t - days * 86400;
    int y;
    unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    snprintf(out, cap, "%04d-%02u-%02uT%02u:%02u:%02uZ", y, m, d,
             (unsigned)(sod / 3600), (unsigned)(sod / 60 % 60), (unsigned)(sod % 60));
}

static bool digits(const char *s, int n, int *v)
{
    int x = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        x = x * 10 + (s[i] - '0');
    }
    *v = x;
    return true;
}

bool ps_iso_parse(const char *s, int64_t *out)
{
    int y, mo, d, h, mi, se;
    if (!s || strlen(s) != 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' ||
        s[13] != ':' || s[16] != ':' || s[19] != 'Z') return false;
    if (!digits(s, 4, &y) || !digits(s + 5, 2, &mo) || !digits(s + 8, 2, &d) ||
        !digits(s + 11, 2, &h) || !digits(s + 14, 2, &mi) || !digits(s + 17, 2, &se))
        return false;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return false;
    *out = days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + se;
    return true;
}

bool ps_night_label(const char *s, char *out, size_t cap)
{
    if (!s || strlen(s) != 8 || cap < 11) return false;
    for (int i = 0; i < 8; i++) if (s[i] < '0' || s[i] > '9') return false;
    snprintf(out, cap, "%.4s-%.2s-%.2s", s, s + 4, s + 6);
    return true;
}

uint32_t ps_night_num(const char *s)
{
    if (!s) return 0;
    char buf[9];
    size_t o = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '-') continue;
        if (*p < '0' || *p > '9' || o >= 8) return 0;
        buf[o++] = *p;
    }
    if (o != 8) return 0;
    buf[8] = '\0';
    uint32_t v = (uint32_t)strtoul(buf, NULL, 10);
    uint32_t mo = v / 100 % 100, d = v % 100;
    if (v < 20000101 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    return v;
}

/* ── History selection ────────────────────────────────────────────── */

bool ps_history_includes(int64_t rec_start_s, uint32_t rec_night,
                         int64_t since_s, uint32_t from_night)
{
    if (from_night && rec_night >= from_night) return true;
    return since_s > 0 && rec_start_s >= since_s;
}

bool ps_ppg_allowed(bool accept_ppg, int64_t rec_end_s, int64_t ppg_min_end_s)
{
    return accept_ppg && ppg_min_end_s > 0 && rec_end_s > ppg_min_end_s;
}

/* ── Dispositions ─────────────────────────────────────────────────── */

ps_disp_t ps_api_disposition(int st, const char *code)
{
    const char *c = code ? code : "";
    if (st < 0) return PS_D_BACKOFF;
    if (st >= 200 && st < 300) return PS_D_CONTINUE;
    switch (st) {
    case 400: return PS_D_UNIT_INVALID;
    case 401: return PS_D_STOP;
    case 403: return strcmp(c, "ppg_not_permitted") == 0 ? PS_D_PPG_NOT_PERMITTED : PS_D_PAUSE;
    case 404: return PS_D_NOT_FOUND;
    case 409:
        if (strcmp(c, "revision_conflict") == 0 || strcmp(c, "stale_revision") == 0)
            return PS_D_CONFLICT;
        if (strcmp(c, "batch_expired") == 0) return PS_D_BATCH_EXPIRED;
        return PS_D_BACKOFF;
    case 413: return PS_D_TOO_LARGE;
    default:  return PS_D_BACKOFF;   /* 429, 5xx, and 3xx: redirects are not followed */
    }
}

ps_put_disp_t ps_put_disposition(int st, const char *body)
{
    if (st < 0) return PS_PUT_BACKOFF;
    if (st >= 200 && st < 300) return PS_PUT_OK;
    if (st == 412) return PS_PUT_EXISTS;
    if (st == 403) return PS_PUT_REMINT;
    if (st == 400 && body && strstr(body, "BadDigest")) return PS_PUT_BAD_DIGEST;
    if (st == 429 || st >= 500) return PS_PUT_BACKOFF;
    if (st >= 400) return PS_PUT_TERMINAL;
    return PS_PUT_BACKOFF;
}

uint32_t ps_backoff_s(int attempt, int retry_after_s, uint32_t rnd)
{
    if (retry_after_s > 0) return retry_after_s > 3600 ? 3600u : (uint32_t)retry_after_s;
    uint32_t cap = 30;
    for (int i = 0; i < attempt && cap < 3600; i++) cap *= 2;
    if (cap > 3600) cap = 3600;
    return 1 + rnd % cap;
}

void ps_error_code(const char *body, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    const char *e = body ? strstr(body, "\"error\"") : NULL;
    const char *c = e ? strstr(e, "\"code\"") : NULL;
    if (!c) return;
    c += 6;
    while (*c == ' ' || *c == ':') c++;
    if (*c != '"') return;
    c++;
    size_t o = 0;
    while (*c && *c != '"' && o + 1 < cap) {
        char ch = *c++;
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_') out[o++] = ch;
    }
    out[o] = '\0';
}

/* ── Ledger ───────────────────────────────────────────────────────── */

void psl_init(psl_t *l)
{
    memset(l, 0, sizeof(*l));
}

void psl_free(psl_t *l)
{
    free(l->e);
    psl_init(l);
}

void psl_clear(psl_t *l)
{
    l->n = 0;
    l->dirty = true;
}

psl_entry_t *psl_find(psl_t *l, const char *unit_id)
{
    for (int i = 0; i < l->n; i++) {
        if (strcmp(l->e[i].unit_id, unit_id) == 0) return &l->e[i];
    }
    return NULL;
}

psl_entry_t *psl_find_local(psl_t *l, const char *local)
{
    for (int i = 0; i < l->n; i++) {
        if (strcmp(l->e[i].local, local) == 0) return &l->e[i];
    }
    return NULL;
}

psl_entry_t *psl_get(psl_t *l, const char *unit_id)
{
    if (!ps_is_id(unit_id)) return NULL;
    psl_entry_t *e = psl_find(l, unit_id);
    if (e) return e;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        psl_entry_t *ne = realloc(l->e, (size_t)cap * sizeof(*ne));
        if (!ne) return NULL;
        l->e = ne;
        l->cap = cap;
    }
    e = &l->e[l->n++];
    memset(e, 0, sizeof(*e));
    memcpy(e->unit_id, unit_id, PS_ID_LEN + 1);
    l->dirty = true;
    return e;
}

int psl_prune(psl_t *l, uint32_t min_night)
{
    int w = 0, removed = 0;
    for (int i = 0; i < l->n; i++) {
        const psl_entry_t *e = &l->e[i];
        bool polling = e->state == PSL_SEALED && !(e->flags & PSL_F_STALE);
        if (e->night && e->night < min_night && !polling) {
            removed++;
            continue;
        }
        if (w != i) l->e[w] = l->e[i];
        w++;
    }
    l->n = w;
    if (removed) l->dirty = true;
    return removed;
}

static void safe_token(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in ? in : ""; *p && o + 1 < cap; p++) {
        char c = *p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        out[o++] = ok ? c : '_';
    }
    if (o == 0 && cap > 1) out[o++] = '-';
    out[o] = '\0';
}

#define PSL_MAGIC "psl1"

bool psl_write(const psl_t *l, FILE *f)
{
    if (fprintf(f, PSL_MAGIC "\n") < 0) return false;
    for (int i = 0; i < l->n; i++) {
        const psl_entry_t *e = &l->e[i];
        char reason[PSL_REASON_LEN], local[PSL_LOCAL_LEN];
        safe_token(e->reason, reason, sizeof(reason));
        safe_token(e->local, local, sizeof(local));
        uint64_t content = 0;
        for (int k = 0; k < 8; k++) content = (content << 8) | e->content[k];
        if (fprintf(f, "%s %u %u %u %u %016" PRIx64 " %016" PRIx64 " %s %" PRIu32 " %" PRId64
                       " %" PRIu32 " %s %s\n",
                    e->unit_id, e->revision, e->state, e->flags, e->idem_gen, e->fp, content,
                    e->receipt[0] ? e->receipt : "-", e->night, e->end_s, e->ts,
                    reason, local) < 0)
            return false;
    }
    return fflush(f) == 0;
}

bool psl_read(psl_t *l, FILE *f)
{
    char line[256];
    psl_clear(l);
    if (!fgets(line, sizeof(line), f) || strncmp(line, PSL_MAGIC, 4) != 0) {
        l->dirty = false;
        return false;
    }
    while (fgets(line, sizeof(line), f)) {
        char uid[32], receipt[32], reason[PSL_REASON_LEN], local[PSL_LOCAL_LEN];
        unsigned rev, state, flags, gen;
        uint64_t fp, content;
        uint32_t night, ts;
        int64_t end_s;
        int n = sscanf(line, "%31s %u %u %u %u %16" SCNx64 " %16" SCNx64 " %31s %" SCNu32
                             " %" SCNd64 " %" SCNu32 " %23s %47s",
                       uid, &rev, &state, &flags, &gen, &fp, &content, receipt, &night,
                       &end_s, &ts, reason, local);
        if (n != 13 || !ps_is_id(uid) || state > PSL_INVALID || rev > 0xFFFF) continue;
        psl_entry_t *e = psl_get(l, uid);
        if (!e) return false;
        e->revision = (uint16_t)rev;
        e->state = (uint8_t)state;
        e->flags = (uint8_t)flags;
        e->idem_gen = (uint8_t)gen;
        e->fp = fp;
        for (int k = 7; k >= 0; k--) { e->content[k] = (uint8_t)content; content >>= 8; }
        if (ps_is_id(receipt)) memcpy(e->receipt, receipt, PS_ID_LEN + 1);
        e->night = night;
        e->end_s = end_s;
        e->ts = ts;
        if (strcmp(reason, "-") != 0) snprintf(e->reason, sizeof(e->reason), "%s", reason);
        if (strcmp(local, "-") != 0) snprintf(e->local, sizeof(e->local), "%s", local);
    }
    l->dirty = false;
    return true;
}

void psl_count(const psl_t *l, psl_counts_t *c)
{
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < l->n; i++) {
        const psl_entry_t *e = &l->e[i];
        switch (e->state) {
        case PSL_SEALED:   if (e->flags & PSL_F_STALE) c->stale++; else c->sealed++; break;
        case PSL_ACCEPTED: c->accepted++; break;
        case PSL_REJECTED: c->rejected++; break;
        case PSL_CONFLICT: c->conflict++; break;
        case PSL_INVALID:  c->invalid++; break;
        default: break;
        }
        if (e->flags & PSL_F_PPG_NOT_REQ) c->ppg_not_requested++;
    }
}

static ps_plan_t plan_settled(const psl_entry_t *e)
{
    if (e->state == PSL_SEALED) return (e->flags & PSL_F_STALE) ? PSP_SKIP : PSP_POLL;
    return PSP_SKIP;
}

ps_plan_t ps_plan_cheap(const psl_entry_t *e, uint64_t fp)
{
    if (!e || e->state == PSL_NONE || e->fp != fp) return PSP_HASH;
    return plan_settled(e);
}

ps_plan_t ps_plan_content(psl_entry_t *e, uint64_t fp, const uint8_t content[8], int *revision)
{
    if (e->state != PSL_NONE && memcmp(e->content, content, 8) == 0) {
        e->fp = fp;
        return plan_settled(e);
    }
    if (e->state == PSL_NONE) {
        *revision = e->revision ? e->revision : 1;
    } else {
        *revision = e->revision + 1;
    }
    return PSP_UPLOAD;
}
