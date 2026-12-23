/*
 * SomnoTrace - Project S upload backend: two paired slots on upload v2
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

/* Two independent instances of one uploader (slot A = "projects_a", slot B =
 * "projects_b").  Each slot has its own domain, device credential, server
 * installation, destination, unit salt, history window, ledger, cooldown and
 * TLS state.  The wire protocol lives in projects_proto.c and the pure rules
 * in projects_core.c; this file binds them to NVS, the SD card, esp-tls and
 * the upload scheduler.
 *
 * Secrets: the device bearer lives only in the slot's NVS namespace.  It is
 * never logged, never returned to the portal and never written to the card. */

#include "uploader.h"
#include "uploader_projects.h"
#include "projects_core.h"
#include "projects_crypto.h"
#include "projects_proto.h"
#include "upload_http.h"
#include "upload_index.h"
#include "upload_ox.h"
#include "upload_paths.h"
#include "upload_sched.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "upload_ps";

#define PS_API_TIMEOUT_MS   20000
#define PS_PUT_TIMEOUT_MS   60000
#define PS_API_BUF          16384
#define PS_API_BODY         12288
#define PS_PUT_BODY         1024
#define PS_PAUSE_S          (6 * 3600)
#define PS_RECEIPTS_PER_PASS 24
#define PS_MAX_SESSIONS_DAY 16
#define PS_CLOCK_MIN        1735689600LL   /* 2025-01-01: TLS needs a real clock */
#define PS_PATH_MAX         320
#define PS_SETTINGS_DIR     UPLOAD_STATE_DIR "/ps_settings"

/* ── Slot state ──────────────────────────────────────────────────────── */

/* What NVS holds for a slot.  `tok` is the bearer: active or pending. */
typedef struct {
    uint8_t  st;                         /* ps_slot_state_t                 */
    uint8_t  en;                         /* uploads enabled by the owner    */
    char     dom[PS_DOMAIN_MAX + 1];     /* canonical base domain           */
    char     tok[PS_BEARER_LEN + 1];
    char     inst[PS_ID_LEN + 1];        /* installation_id (active)        */
    char     dest[PS_ID_LEN + 1];        /* destination_id (active)         */
    char     prev[PS_ID_LEN + 1];        /* installation a pairing replaces */
    uint8_t  salt[16];
    uint8_t  has_salt;
    int64_t  since;                      /* history: recordings from here   */
    uint32_t from;                       /* history: or nights >= YYYYMMDD  */
    char     exp[24];                    /* credential expiry (display)     */
    uint8_t  hwk[PS_HW_KEY_LEN];         /* §11.7 key for coded machine IDs */
    uint8_t  hwv;                        /* its version; 0 = none           */
} ps_saved_t;

typedef struct {
    char        letter;                  /* 'a' | 'b'                        */
    const char *be_id;
    const char *ns;
    const char *ledger_path;

    SemaphoreHandle_t mu;                /* guards everything below          */
    bool        loaded;
    ps_saved_t  cfg;
    uint32_t    gen;                     /* bumped by every owner change     */
    int64_t     hold_until;              /* pause or long Retry-After        */
    char        err[96];                 /* last problem, for the portal     */
    bool        have_status;
    ps_status_t status;
    bool        ledger_reset;            /* clear before the next use        */
    psl_counts_t counts;                 /* cached for the portal            */

    /* Scheduler task only. */
    psl_t       ledger;
    bool        ledger_loaded;
    ps_saved_t  run;                     /* snapshot for the running pass    */
    uint32_t    run_gen;
    char        host[PS_HOST_MAX + 1];
    esp_tls_t  *api_tls;
    bool        api_dead;
    esp_tls_t  *s3_tls;
    char        s3_host[256];
    bool        s3_dead;
    int         receipts_polled;
} ps_inst_t;

static ps_inst_t s_slots[2] = {
    { .letter = 'a', .be_id = "projects_a", .ns = "ps_a",
      .ledger_path = UPLOAD_STATE_DIR "/ps_a.ledger" },
    { .letter = 'b', .be_id = "projects_b", .ns = "ps_b",
      .ledger_path = UPLOAD_STATE_DIR "/ps_b.ledger" },
};
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static projects_cpap_facts_fn_t  s_cpap_facts;
static projects_ring_family_fn_t s_ring_family;
static projects_machines_fn_t    s_machines;

void projects_set_facts_fns(projects_cpap_facts_fn_t cpap, projects_ring_family_fn_t ring,
                            projects_machines_fn_t machines)
{
    s_cpap_facts = cpap;
    s_ring_family = ring;
    s_machines = machines;
}

static int64_t now_s(void) { return (int64_t)time(NULL); }
static bool clock_ok(void) { return now_s() >= PS_CLOCK_MIN; }

static ps_inst_t *slot_by_letter(char c)
{
    return c == 'a' ? &s_slots[0] : c == 'b' ? &s_slots[1] : NULL;
}

/* ── NVS ─────────────────────────────────────────────────────────────── */

typedef struct {
    const char *ns;
    ps_saved_t *cfg;
    bool        erase;
} nvs_job_t;

static esp_err_t nvs_load_job(void *arg)
{
    nvs_job_t *j = arg;
    ps_saved_t c;
    memset(&c, 0, sizeof(c));
    nvs_handle_t h;
    if (nvs_open(j->ns, NVS_READONLY, &h) != ESP_OK) {
        *j->cfg = c;
        return ESP_OK;                   /* never paired */
    }
    size_t n;
    nvs_get_u8(h, "st", &c.st);
    nvs_get_u8(h, "en", &c.en);
    n = sizeof(c.dom);  nvs_get_str(h, "dom", c.dom, &n);
    n = sizeof(c.tok);  nvs_get_str(h, "tok", c.tok, &n);
    n = sizeof(c.inst); nvs_get_str(h, "inst", c.inst, &n);
    n = sizeof(c.dest); nvs_get_str(h, "dest", c.dest, &n);
    n = sizeof(c.prev); nvs_get_str(h, "prev", c.prev, &n);
    n = sizeof(c.exp);  nvs_get_str(h, "exp", c.exp, &n);
    n = sizeof(c.salt);
    c.has_salt = nvs_get_blob(h, "salt", c.salt, &n) == ESP_OK && n == sizeof(c.salt);
    nvs_get_i64(h, "since", &c.since);
    nvs_get_u32(h, "from", &c.from);
    n = sizeof(c.hwk);
    if (nvs_get_blob(h, "hwk", c.hwk, &n) != ESP_OK || n != sizeof(c.hwk) ||
        nvs_get_u8(h, "hwv", &c.hwv) != ESP_OK) {
        memset(c.hwk, 0, sizeof(c.hwk));
        c.hwv = 0;
    }
    nvs_close(h);
    if (c.st > PS_ST_STOPPED) c.st = PS_ST_NONE;
    *j->cfg = c;
    return ESP_OK;
}

static esp_err_t nvs_save_job(void *arg)
{
    nvs_job_t *j = arg;
    const ps_saved_t *c = j->cfg;
    nvs_handle_t h;
    esp_err_t e = nvs_open(j->ns, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    if (j->erase) {
        e = nvs_erase_all(h);
    } else {
        e = nvs_set_u8(h, "st", c->st);
        if (e == ESP_OK) e = nvs_set_u8(h, "en", c->en);
        if (e == ESP_OK) e = nvs_set_str(h, "dom", c->dom);
        if (e == ESP_OK) e = nvs_set_str(h, "tok", c->tok);
        if (e == ESP_OK) e = nvs_set_str(h, "inst", c->inst);
        if (e == ESP_OK) e = nvs_set_str(h, "dest", c->dest);
        if (e == ESP_OK) e = nvs_set_str(h, "prev", c->prev);
        if (e == ESP_OK) e = nvs_set_str(h, "exp", c->exp);
        if (e == ESP_OK && c->has_salt) e = nvs_set_blob(h, "salt", c->salt, sizeof(c->salt));
        if (e == ESP_OK) e = nvs_set_i64(h, "since", c->since);
        if (e == ESP_OK) e = nvs_set_u32(h, "from", c->from);
        if (e == ESP_OK && c->hwv) {
            e = nvs_set_blob(h, "hwk", c->hwk, sizeof(c->hwk));
            if (e == ESP_OK) e = nvs_set_u8(h, "hwv", c->hwv);
        } else if (e == ESP_OK) {
            nvs_erase_key(h, "hwk");
            nvs_erase_key(h, "hwv");
        }
    }
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

/* Caller holds s->mu. */
static esp_err_t slot_save(ps_inst_t *s)
{
    nvs_job_t j = { .ns = s->ns, .cfg = &s->cfg, .erase = false };
    esp_err_t e = uploader_nvs_run(nvs_save_job, &j);
    if (e != ESP_OK) ESP_LOGE(TAG, "slot %c: saving settings failed (%d)", s->letter, e);
    return e;
}

/* Caller holds s->mu.  Keeps the machine-ID key a status or activation
 * answer carries; a different version replaces the stored one (§11.7).
 * True when the stored key changed. */
static bool adopt_hw_key(ps_inst_t *s, const ps_status_t *st)
{
    if (st->hw_key_v < 1) return false;
    if (s->cfg.hwv == st->hw_key_v && memcmp(s->cfg.hwk, st->hw_key, sizeof(s->cfg.hwk)) == 0)
        return false;
    memcpy(s->cfg.hwk, st->hw_key, sizeof(s->cfg.hwk));
    s->cfg.hwv = (uint8_t)st->hw_key_v;
    return true;
}

static void slot_lock(ps_inst_t *s)
{
    if (!s->mu) {
        portENTER_CRITICAL(&s_init_mux);
        if (!s->mu) {
            static StaticSemaphore_t bufs[2];
            s->mu = xSemaphoreCreateMutexStatic(&bufs[s == &s_slots[0] ? 0 : 1]);
        }
        portEXIT_CRITICAL(&s_init_mux);
    }
    xSemaphoreTake(s->mu, portMAX_DELAY);
    if (!s->loaded) {
        nvs_job_t j = { .ns = s->ns, .cfg = &s->cfg };
        uploader_nvs_run(nvs_load_job, &j);
        s->loaded = true;
    }
}

static void slot_unlock(ps_inst_t *s) { xSemaphoreGive(s->mu); }

static void set_err(ps_inst_t *s, const char *msg)
{
    strlcpy(s->err, msg ? msg : "", sizeof(s->err));
}

/* ── Transport (ps_io_t on esp-tls) ──────────────────────────────────── */

typedef struct {
    ps_inst_t  *s;
    const char *host;
    const char *bearer;
    const char *inst;          /* "" for activation / pending status       */
    esp_tls_t **api;           /* connection cache (scheduler or one-shot) */
    bool       *api_dead;
} io_ctx_t;

static void fw_version(char out[33])
{
    const esp_app_desc_t *d = esp_app_get_description();
    size_t j = 0;
    for (const char *p = d ? d->version : ""; *p && j < 32; p++) {
        char c = *p;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            c == '.' || c == '-' || c == '_' || c == '+')
            out[j++] = c;
    }
    if (!j) out[j++] = '0';
    out[j] = '\0';
}

static int io_api(void *ctx, const char *method, const char *path, const char *json,
                  char **resp, int *retry_after)
{
    io_ctx_t *c = ctx;
    *resp = NULL;
    *retry_after = -1;
    char fw[33];
    fw_version(fw);
    char hdrs[96];
    if (c->inst && c->inst[0])
        snprintf(hdrs, sizeof(hdrs), "User-Agent: SomnoTrace/%s\r\nX-Installation: %s\r\n", fw, c->inst);
    else
        snprintf(hdrs, sizeof(hdrs), "User-Agent: SomnoTrace/%s\r\n", fw);

    for (int attempt = 0; attempt < 2; attempt++) {
        bool reused = *c->api && !*c->api_dead;
        if (!reused) {
            if (*c->api) uph_disconnect(*c->api);
            *c->api = uph_connect(c->host, PS_API_TIMEOUT_MS);
            *c->api_dead = false;
            if (!*c->api) return -1;
        }
        bool pc = false;
        int st = uph_request_ra(*c->api, c->host, method, path, NULL, c->bearer,
                                "application/json", hdrs, json,
                                json ? "application/json" : NULL,
                                PS_API_BUF, PS_API_BODY, resp, NULL, &pc, retry_after);
        if (pc) *c->api_dead = true;
        /* A kept-alive socket the server already closed fails before any
         * byte is processed; one fresh connection is safe for every route
         * except activation, which never reuses a socket. */
        if (st >= 0 || !reused) return st;
        free(*resp);
        *resp = NULL;
        *c->api_dead = true;
    }
    return -1;
}

static int io_put(void *ctx, const char *url, const char *headers, const char *path, char **resp)
{
    io_ctx_t *c = ctx;
    ps_inst_t *s = c->s;
    *resp = NULL;
    char host[256];
    const char *pq = NULL;
    if (!uph_parse_https_url(url, host, sizeof(host), &pq)) return 400;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool reused = s->s3_tls && !s->s3_dead && strcmp(s->s3_host, host) == 0;
        if (!reused) {
            if (s->s3_tls) uph_disconnect(s->s3_tls);
            s->s3_tls = uph_connect(host, PS_PUT_TIMEOUT_MS);
            if (!s->s3_tls && *c->api) {
                /* Internal RAM for two TLS contexts can be tight. */
                uph_disconnect(*c->api);
                *c->api = NULL;
                s->s3_tls = uph_connect(host, PS_PUT_TIMEOUT_MS);
            }
            s->s3_dead = false;
            if (!s->s3_tls) {
                s->s3_host[0] = '\0';
                return -1;
            }
            strlcpy(s->s3_host, host, sizeof(s->s3_host));
        }
        bool pc = false;
        int st = uph_put_signed(s->s3_tls, host, pq, headers, path, resp, PS_PUT_BODY, &pc);
        if (pc) s->s3_dead = true;
        if (st == UPH_PUT_CHANGED) return PS_IO_CHANGED;
        if (st >= 0 || !reused) return st;
        free(*resp);
        *resp = NULL;
        s->s3_dead = true;
    }
    return -1;
}

static void io_sleep(void *ctx, uint32_t sec)
{
    (void)ctx;
    vTaskDelay(pdMS_TO_TICKS(sec * 1000));
}

static uint32_t io_rand(void *ctx)
{
    (void)ctx;
    return esp_random();
}

static ps_io_t make_io(io_ctx_t *c)
{
    ps_io_t io = { .ctx = c, .api = io_api, .put = io_put, .sleep_s = io_sleep, .rand32 = io_rand };
    return io;
}

static void close_conns(ps_inst_t *s)
{
    if (s->api_tls) uph_disconnect(s->api_tls);
    if (s->s3_tls) uph_disconnect(s->s3_tls);
    s->api_tls = s->s3_tls = NULL;
    s->api_dead = s->s3_dead = false;
    s->s3_host[0] = '\0';
}

/* ── Ledger on the card ──────────────────────────────────────────────── */

static void ledger_save(ps_inst_t *s)
{
    if (!s->ledger.dirty) return;
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "%s.tmp", s->ledger_path);
    FILE *f = fopen(tmp, "w");
    bool ok = f && psl_write(&s->ledger, f);
    if (f && fclose(f) != 0) ok = false;
    if (ok) {
        unlink(s->ledger_path);
        ok = rename(tmp, s->ledger_path) == 0;
    }
    if (!ok) {
        ESP_LOGW(TAG, "slot %c: ledger write failed", s->letter);
        unlink(tmp);
        return;
    }
    s->ledger.dirty = false;
    psl_counts_t c;
    psl_count(&s->ledger, &c);
    slot_lock(s);
    s->counts = c;
    slot_unlock(s);
}

/* Scheduler task. */
static void ledger_ready(ps_inst_t *s)
{
    slot_lock(s);
    bool reset = s->ledger_reset;
    s->ledger_reset = false;
    slot_unlock(s);
    if (reset) {
        psl_clear(&s->ledger);
        unlink(s->ledger_path);
        s->ledger_loaded = true;
        s->ledger.dirty = true;
        ledger_save(s);
        return;
    }
    if (s->ledger_loaded) return;
    psl_init(&s->ledger);
    FILE *f = fopen(s->ledger_path, "r");
    if (f) {
        if (!psl_read(&s->ledger, f)) {
            ESP_LOGW(TAG, "slot %c: unreadable ledger, starting empty", s->letter);
            psl_clear(&s->ledger);
        }
        fclose(f);
    }
    s->ledger_loaded = true;
    psl_counts_t c;
    psl_count(&s->ledger, &c);
    slot_lock(s);
    s->counts = c;
    slot_unlock(s);
}

/* ── Helpers ─────────────────────────────────────────────────────────── */

static char *read_small(const char *path, size_t max)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || (size_t)n > max) {
        fclose(f);
        return NULL;
    }
    char *b = heap_caps_malloc((size_t)n + 1, MALLOC_CAP_SPIRAM);
    if (!b) b = malloc((size_t)n + 1);
    if (!b) {
        fclose(f);
        return NULL;
    }
    size_t r = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[r] = '\0';
    return b;
}

static bool is_snt4(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[4] = {0};
    size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    if (n >= 2 && h[0] == 0x1f && h[1] == 0x8b) return true;
    return n == 4 && memcmp(h, "SNT4", 4) == 0;
}

static bool file_ok(const char *path, struct stat *st)
{
    return stat(path, st) == 0 && S_ISREG(st->st_mode) && st->st_size > 0;
}

/* Cheap change detector: paths, sizes and mtimes of the unit's files. */
static uint64_t fingerprint(const ps_unit_t *u)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = u->session; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    for (int i = 0; i < u->n_files; i++) {
        struct stat st;
        int64_t v[2] = { -1, -1 };
        if (stat(u->files[i].path, &st) == 0) {
            v[0] = (int64_t)st.st_size;
            v[1] = (int64_t)st.st_mtime;
        }
        for (const char *p = u->files[i].path; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
        const uint8_t *b = (const uint8_t *)v;
        for (size_t k = 0; k < sizeof(v); k++) h = (h ^ b[k]) * 1099511628211ULL;
    }
    return h;
}

/* settings/2 for one session (§9.10), kept on the card so the ledger's
 * change detector and the digests see it like any other slot file.  Written
 * only when its content changes; removed when the session has none.  `json`
 * is scratch for PS_SETTINGS_JSON_CAP bytes. */
static bool settings_file(const char *day, const char *sid, const ps_settings_t *st,
                          char *json, char *path, size_t cap)
{
    size_t n = st ? ps_settings_json(st, json, PS_SETTINGS_JSON_CAP) : 0;
    snprintf(path, cap, "%s/%s_%s.json", PS_SETTINGS_DIR, day, sid);
    if (n == 0) {
        unlink(path);
        return false;
    }
    char *old = read_small(path, PS_SETTINGS_JSON_CAP);
    bool same = old && strlen(old) == n && memcmp(old, json, n) == 0;
    free(old);
    if (same) return true;
    mkdir(PS_SETTINGS_DIR, 0775);
    char tmp[PS_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    bool ok = f && fwrite(json, 1, n, f) == n;
    if (f && fclose(f) != 0) ok = false;
    if (ok) {
        unlink(path);
        ok = rename(tmp, path) == 0;
    }
    if (!ok) unlink(tmp);
    return ok;
}

/* Drop settings files of nights that left the upload window. */
static void prune_settings_files(uint32_t keep_from)
{
    DIR *d = opendir(PS_SETTINGS_DIR);
    if (!d) return;
    struct dirent *ent;
    char path[PS_PATH_MAX];
    while ((ent = readdir(d)) != NULL) {
        char day[9];
        if (strlen(ent->d_name) < 9 || ent->d_name[8] != '_') continue;
        memcpy(day, ent->d_name, 8);
        day[8] = '\0';
        uint32_t night = ps_night_num(day);
        if (!night || night >= keep_from) continue;
        snprintf(path, sizeof(path), "%s/%s", PS_SETTINGS_DIR, ent->d_name);
        unlink(path);
    }
    closedir(d);
}

/* Coded machine ID for this slot's account, or "" (§11.7).  The serial is
 * never logged or sent. */
static void unit_source(const ps_inst_t *s, ps_unit_t *u, const char *kind, const char *serial)
{
    u->hw[0] = '\0';
    u->hw_v = 0;
    if (s->run.hwv && serial && serial[0] &&
        ps_hw_id(s->run.hwk, s->run.hwv, kind, serial, u->hw, sizeof(u->hw)))
        u->hw_v = s->run.hwv;
}

static uint32_t utc_night_num(int64_t t)
{
    struct tm tm;
    time_t tt = (time_t)t;
    gmtime_r(&tt, &tm);
    return (uint32_t)((tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday);
}

/* ── One unit ────────────────────────────────────────────────────────── */

typedef enum { UNIT_DONE = 0, UNIT_TERMINAL, UNIT_TRANSIENT, UNIT_STOP, UNIT_PAUSE } unit_res_t;

static void stop_slot(ps_inst_t *s, const char *why)
{
    slot_lock(s);
    if (s->gen == s->run_gen) {
        s->cfg.st = PS_ST_STOPPED;
        slot_save(s);
    }
    set_err(s, why);
    slot_unlock(s);
    ESP_LOGW(TAG, "slot %c: credential refused — pair again", s->letter);
}

static void hold_slot(ps_inst_t *s, int64_t sec, const char *why)
{
    slot_lock(s);
    s->hold_until = now_s() + sec;
    set_err(s, why);
    slot_unlock(s);
}

static void apply_receipt(psl_entry_t *e, const ps_result_t *r)
{
    e->ts = (uint32_t)now_s();
    switch (r->o) {
    case PSO_ACCEPTED: e->state = PSL_ACCEPTED; e->reason[0] = '\0'; break;
    case PSO_REJECTED:
        e->state = PSL_REJECTED;
        strlcpy(e->reason, r->reason, sizeof(e->reason));
        break;
    default: break;
    }
}

static void poll_receipt(ps_inst_t *s, const ps_io_t *io, const char *unit_id)
{
    psl_entry_t *e = psl_find(&s->ledger, unit_id);
    if (!e || e->state != PSL_SEALED || (e->flags & PSL_F_STALE)) return;
    if (s->receipts_polled >= PS_RECEIPTS_PER_PASS) return;
    s->receipts_polled++;
    ps_result_t r;
    ps_receipt(io, e->receipt, &r);
    e = psl_find(&s->ledger, unit_id);
    if (!e) return;
    if (r.o == PSO_ACCEPTED || r.o == PSO_REJECTED) {
        apply_receipt(e, &r);
        s->ledger.dirty = true;
    } else if (r.o == PSO_SEALED && now_s() - (int64_t)e->ts > PSL_STALE_S) {
        e->flags |= PSL_F_STALE;
        s->ledger.dirty = true;
    } else if (r.o == PSO_RESTART) {
        /* Receipt unknown to the server: send this revision again. */
        e->state = PSL_NONE;
        e->idem_gen++;
        s->ledger.dirty = true;
    }
}

/* `ppg_withheld`: the recording has raw PPG that this destination did not
 * accept (so a later opt-in can resend it). */
static unit_res_t run_unit(ps_inst_t *s, const ps_io_t *io, ps_unit_t *u,
                           const char *local, uint32_t night, bool ppg_withheld)
{
    char uid[PS_ID_LEN + 1];
    ps_unit_id(s->run.salt, local, u->start_s, uid, sizeof(uid));
    u->unit_id = uid;
    uint64_t fp = fingerprint(u);

    psl_entry_t *e = psl_find(&s->ledger, uid);
    bool reopen = e && (e->flags & PSL_F_REOPEN);
    ps_plan_t plan = reopen ? PSP_HASH : ps_plan_cheap(e, fp);
    if (plan == PSP_SKIP) {
        return (e->state == PSL_ACCEPTED || e->state == PSL_SEALED) ? UNIT_DONE : UNIT_TERMINAL;
    }
    if (plan == PSP_POLL) {
        poll_receipt(s, io, uid);
        return UNIT_DONE;
    }

    if (!ps_unit_hash(u)) return UNIT_TRANSIENT;
    e = psl_get(&s->ledger, uid);
    if (!e) return UNIT_TRANSIENT;
    strlcpy(e->local, local, sizeof(e->local));
    e->night = night;
    e->end_s = u->end_s;
    int rev = 0;
    if (reopen) {
        e->flags &= (uint8_t)~PSL_F_REOPEN;
        s->ledger.dirty = true;
        plan = ps_plan_content(e, fp, u->content, &rev);
    } else {
        plan = ps_plan_content(e, fp, u->content, &rev);
    }
    if (plan != PSP_UPLOAD) {
        s->ledger.dirty = true;
        if (plan == PSP_POLL) poll_receipt(s, io, uid);
        e = psl_find(&s->ledger, uid);
        return (e && (e->state == PSL_ACCEPTED || e->state == PSL_SEALED)) ? UNIT_DONE : UNIT_TERMINAL;
    }

    for (int round = 0; round < 3; round++) {
        e = psl_find(&s->ledger, uid);
        u->revision = rev;
        ps_idem_key(s->run.salt, uid, rev, u->content, e->idem_gen, u->idem, sizeof(u->idem));
        bool has_ppg = false;
        for (int i = 0; i < u->n_files; i++)
            if (strcmp(u->files[i].slot, "raw_ppg") == 0) has_ppg = true;

        ps_result_t r;
        ps_upload(io, u, &s->status, &r);
        e = psl_find(&s->ledger, uid);
        e->ts = (uint32_t)now_s();
        s->ledger.dirty = true;
        ESP_LOGI(TAG, "slot %c: %s unit %.6s… rev %d → %s%s%s", s->letter, u->kind, uid, rev,
                 ps_outcome_name(r.o), r.reason[0] ? " " : "", r.reason);

        switch (r.o) {
        case PSO_ACCEPTED:
        case PSO_SEALED:
            e->state = r.o == PSO_ACCEPTED ? PSL_ACCEPTED : PSL_SEALED;
            e->revision = (uint16_t)rev;
            e->fp = fp;
            memcpy(e->content, u->content, sizeof(e->content));
            strlcpy(e->receipt, r.receipt, sizeof(e->receipt));
            e->reason[0] = '\0';
            e->flags &= (uint8_t)~(PSL_F_PPG_SENT | PSL_F_PPG_NOT_REQ | PSL_F_STALE);
            if (has_ppg) e->flags |= PSL_F_PPG_SENT;
            if (ppg_withheld) e->flags |= PSL_F_PPG_NOT_REQ;
            ledger_save(s);
            return UNIT_DONE;
        case PSO_REJECTED:
        case PSO_INVALID:
        case PSO_TOO_LARGE:
        case PSO_CONFLICT:
            e->state = r.o == PSO_REJECTED ? PSL_REJECTED
                     : r.o == PSO_CONFLICT ? PSL_CONFLICT : PSL_INVALID;
            e->revision = (uint16_t)rev;
            e->fp = fp;
            memcpy(e->content, u->content, sizeof(e->content));
            strlcpy(e->reason, r.reason[0] ? r.reason : ps_outcome_name(r.o), sizeof(e->reason));
            ledger_save(s);
            return UNIT_TERMINAL;
        case PSO_PPG_NOT_PERMITTED:
            /* The destination changed its mind about raw PPG since the status
             * call: send the rest now, keep the PPG for a later opt-in. */
            ps_unit_drop_ppg(u);
            ppg_withheld = true;
            if (ps_plan_content(e, fp, u->content, &rev) != PSP_UPLOAD) {
                ledger_save(s);
                return UNIT_DONE;
            }
            continue;
        case PSO_RESTART:
            e->idem_gen++;
            continue;
        case PSO_STOP:
            ledger_save(s);
            stop_slot(s, "The destination no longer accepts this device. Pair again.");
            return UNIT_STOP;
        case PSO_PAUSE:
            ledger_save(s);
            hold_slot(s, r.retry_after_s > PS_PAUSE_S ? r.retry_after_s : PS_PAUSE_S,
                      "Uploads are paused by the destination.");
            return UNIT_PAUSE;
        case PSO_CHANGED:
            ledger_save(s);
            return UNIT_TRANSIENT;       /* re-hashed on the next pass */
        case PSO_TRANSIENT:
        default:
            ledger_save(s);
            if (r.retry_after_s > PS_INPASS_MAX_WAIT_S)
                hold_slot(s, r.retry_after_s, "Destination busy; retrying later.");
            return UNIT_TRANSIENT;
        }
    }
    ledger_save(s);
    return UNIT_TRANSIENT;
}

static upload_result_t to_result(unit_res_t r)
{
    switch (r) {
    case UNIT_STOP:
    case UNIT_PAUSE:     return UPLOAD_ERR_PERMANENT;
    case UNIT_TRANSIENT: return UPLOAD_ERR_TRANSIENT;
    default:             return UPLOAD_OK;
    }
}

/* ── Backend callbacks ───────────────────────────────────────────────── */

static bool usable_locked(const ps_inst_t *s)
{
    return s->cfg.st == PS_ST_ACTIVE && s->cfg.en && s->cfg.dom[0] &&
           ps_bearer_valid(s->cfg.tok) && ps_is_id(s->cfg.inst) && s->cfg.has_salt &&
           now_s() >= s->hold_until;
}

static bool inst_configured(ps_inst_t *s)
{
    slot_lock(s);
    bool ok = usable_locked(s);
    slot_unlock(s);
    return ok;
}

/* Raw PPG with an end after the destination's minimum and the destination
 * accepting it.  Called after session_begin refreshed the status. */
static bool ppg_wanted(const ps_inst_t *s, int64_t end_s)
{
    return s->have_status && ps_ppg_allowed(s->status.accept_ppg, end_s, s->status.ppg_min_end);
}

/* Entries whose raw PPG was withheld and is now acceptable get one resend. */
static void reopen_ppg(ps_inst_t *s)
{
    int n = 0;
    for (int i = 0; i < s->ledger.n; i++) {
        psl_entry_t *e = &s->ledger.e[i];
        if (!(e->flags & PSL_F_PPG_NOT_REQ) || !ppg_wanted(s, e->end_s)) continue;
        e->flags = (uint8_t)((e->flags & ~PSL_F_PPG_NOT_REQ) | PSL_F_REOPEN);
        n++;
    }
    if (n) {
        s->ledger.dirty = true;
        ledger_save(s);
        ESP_LOGI(TAG, "slot %c: %d recording(s) will be resent with raw PPG", s->letter, n);
        upload_sched_request_backend_reset(s->be_id);
    }
}

static upload_result_t inst_session_begin(ps_inst_t *s)
{
    close_conns(s);
    s->receipts_polled = 0;
    if (!clock_ok()) return UPLOAD_ERR_TRANSIENT;

    slot_lock(s);
    if (!usable_locked(s)) {
        slot_unlock(s);
        return UPLOAD_NOT_CONFIGURED;
    }
    s->run = s->cfg;
    s->run_gen = s->gen;
    slot_unlock(s);
    if (!ps_upload_host(s->run.dom, s->host, sizeof(s->host))) return UPLOAD_ERR_PERMANENT;

    ledger_ready(s);

    io_ctx_t c = { .s = s, .host = s->host, .bearer = s->run.tok, .inst = s->run.inst,
                   .api = &s->api_tls, .api_dead = &s->api_dead };
    ps_io_t io = make_io(&c);
    ps_status_t st;
    char code[32] = "";
    int http = ps_get_status(&io, &st, code, sizeof(code));
    ps_disp_t d = ps_api_disposition(http, code);
    if (http >= 200 && http < 300) {
        if (strcmp(st.state, "active") != 0) {
            stop_slot(s, "The destination no longer accepts this device. Pair again.");
            return UPLOAD_ERR_PERMANENT;
        }
        slot_lock(s);
        s->status = st;
        s->have_status = true;
        if (s->gen == s->run_gen) {
            bool changed = adopt_hw_key(s, &st);
            if (strcmp(s->cfg.exp, st.expires_at) != 0) {
                strlcpy(s->cfg.exp, st.expires_at, sizeof(s->cfg.exp));
                changed = true;
            }
            if (changed) slot_save(s);
            memcpy(s->run.hwk, s->cfg.hwk, sizeof(s->run.hwk));
            s->run.hwv = s->cfg.hwv;
        }
        set_err(s, NULL);
        slot_unlock(s);
    } else if (d == PS_D_STOP) {
        stop_slot(s, "The destination no longer accepts this device. Pair again.");
        return UPLOAD_ERR_PERMANENT;
    } else if (d == PS_D_PAUSE) {
        hold_slot(s, PS_PAUSE_S, "Uploads are paused by the destination.");
        return UPLOAD_ERR_PERMANENT;
    } else {
        slot_lock(s);
        set_err(s, http < 0 ? "Cannot reach the destination." : "Destination error; retrying later.");
        slot_unlock(s);
        return UPLOAD_ERR_TRANSIENT;
    }

    /* Forget entries far outside the upload window, then settle receipts
     * left sealed by earlier passes. */
    uint32_t keep_from = utc_night_num(now_s() - (int64_t)(uploader_max_days() + 14) * 86400);
    if (psl_prune(&s->ledger, keep_from) > 0) ledger_save(s);
    prune_settings_files(keep_from);
    for (int i = 0; i < s->ledger.n && s->receipts_polled < PS_RECEIPTS_PER_PASS; i++) {
        if (s->ledger.e[i].state != PSL_SEALED || (s->ledger.e[i].flags & PSL_F_STALE)) continue;
        char uid[PS_ID_LEN + 1];
        memcpy(uid, s->ledger.e[i].unit_id, sizeof(uid));
        poll_receipt(s, &io, uid);
    }
    ledger_save(s);
    reopen_ppg(s);
    return UPLOAD_OK;
}

static void inst_session_end(ps_inst_t *s)
{
    if (s->ledger_loaded) ledger_save(s);
    close_conns(s);
    memset(s->run.tok, 0, sizeof(s->run.tok));
}

static bool history_ok(const ps_inst_t *s, int64_t start_s, uint32_t night)
{
    return ps_history_includes(start_s, night, s->run.since, s->run.from);
}

/* CPAP: one unit per finished SNTv4 session (overview + flow) of the day. */
static upload_result_t inst_day_end(ps_inst_t *s, const char *day, bool any)
{
    if (!any) return UPLOAD_OK;
    if (!s->status.accept_cpap) {
        slot_lock(s);
        set_err(s, "The destination does not accept CPAP data at the moment.");
        slot_unlock(s);
        return UPLOAD_ERR_TRANSIENT;
    }
    uint32_t night = ps_night_num(day);
    ps_unit_t u;
    memset(&u, 0, sizeof(u));
    if (!night || !ps_night_label(day, u.night, sizeof(u.night))) return UPLOAD_SKIPPED;

    char dir[160];
    snprintf(dir, sizeof(dir), "%s/%s", SD_STREAMS_DIR, day);
    DIR *d = opendir(dir);
    if (!d) return UPLOAD_SKIPPED;
    char (*sids)[48] = calloc(PS_MAX_SESSIONS_DAY, sizeof(*sids));
    if (!sids) {
        closedir(d);
        return UPLOAD_ERR_TRANSIENT;
    }
    int n = 0;
    struct dirent *ent;
    static const char suf[] = "_session.json";
    while ((ent = readdir(d)) != NULL && n < PS_MAX_SESSIONS_DAY) {
        size_t l = strlen(ent->d_name);
        if (l <= sizeof(suf) - 1 || strcmp(ent->d_name + l - (sizeof(suf) - 1), suf) != 0) continue;
        size_t pl = l - (sizeof(suf) - 1);
        if (pl >= sizeof(sids[0])) continue;
        memcpy(sids[n], ent->d_name, pl);
        sids[n][pl] = '\0';
        n++;
    }
    closedir(d);

    ps_io_t io;
    io_ctx_t c = { .s = s, .host = s->host, .bearer = s->run.tok, .inst = s->run.inst,
                   .api = &s->api_tls, .api_dead = &s->api_dead };
    io = make_io(&c);

    int considered = 0;
    upload_result_t out = UPLOAD_OK;
    char *ov = malloc(PS_PATH_MAX), *fl = malloc(PS_PATH_MAX), *sj = malloc(PS_PATH_MAX);
    char *setp = malloc(PS_PATH_MAX), *json = malloc(PS_SETTINGS_JSON_CAP);
    projects_facts_t *facts = malloc(sizeof(*facts));
    if (!ov || !fl || !sj || !setp || !json || !facts) {
        free(ov); free(fl); free(sj); free(setp); free(json); free(facts); free(sids);
        return UPLOAD_ERR_TRANSIENT;
    }
    for (int i = 0; i < n && out == UPLOAD_OK; i++) {
        snprintf(sj, PS_PATH_MAX, "%s/%s_session.json", dir, sids[i]);
        char *raw = read_small(sj, 8192);
        cJSON *j = raw ? cJSON_Parse(raw) : NULL;
        free(raw);
        if (!j) continue;
        const cJSON *jst = cJSON_GetObjectItem(j, "state");
        const char *state = cJSON_IsString(jst) ? jst->valuestring : "";
        const cJSON *js = cJSON_GetObjectItem(j, "start_epoch_ms");
        const cJSON *je = cJSON_GetObjectItem(j, "end_epoch_ms");
        bool usable = cJSON_IsTrue(cJSON_GetObjectItem(j, "clock_drift_usable")) ||
                      cJSON_IsTrue(cJSON_GetObjectItem(j, "clock_drift_valid"));
        int64_t start = cJSON_IsNumber(js) ? (int64_t)(js->valuedouble / 1000) : 0;
        int64_t end = cJSON_IsNumber(je) ? (int64_t)(je->valuedouble / 1000) : 0;
        const char *sr = cJSON_GetStringValue(cJSON_GetObjectItem(j, "start_reason"));
        const char *er = cJSON_GetStringValue(cJSON_GetObjectItem(j, "stop_reason"));
        const cJSON *recovered = cJSON_GetObjectItem(j, "recovered");
        if (!strcmp(state, "active") || !strcmp(state, "storage_failed") ||
            !strncmp(state, "aborted_", 8) || !cJSON_IsBool(recovered) ||
            !ps_session_set(&u, sr, er, cJSON_IsTrue(recovered))) {
            cJSON_Delete(j);
            continue;
        }
        cJSON_Delete(j);
        if (start <= 0 || end <= start || !history_ok(s, start, night)) continue;

        struct stat st;
        snprintf(ov, PS_PATH_MAX, "%s/%s_overview.snt", dir, sids[i]);
        snprintf(fl, PS_PATH_MAX, "%s/%s_flow.snt", dir, sids[i]);
        if (!file_ok(ov, &st) || !file_ok(fl, &st) || !is_snt4(ov) || !is_snt4(fl)) continue;
        considered++;

        memset(facts, 0, sizeof(*facts));
        if (s_cpap_facts && !s_cpap_facts(day, sids[i], facts)) {
            out = UPLOAD_ERR_TRANSIENT;
            break;
        }
        u.kind = "cpap";
        u.start_s = start;
        u.end_s = end;
        u.time_source = usable ? "ntp" : "rtc";
        u.family = facts->family;
        unit_source(s, &u, "cpap", facts->serial);
        memset(facts->serial, 0, sizeof(facts->serial));
        u.n_files = 2;
        u.files[0] = (ps_file_t){ .slot = "overview", .path = ov };
        u.files[1] = (ps_file_t){ .slot = "flow", .path = fl };
        if (settings_file(day, sids[i], facts->has_settings ? &facts->settings : NULL,
                          json, setp, PS_PATH_MAX))
            u.files[u.n_files++] = (ps_file_t){ .slot = "settings", .path = setp };
        u.hashed = false;
        char local[PS_PATH_MAX];
        snprintf(local, sizeof(local), "%s/%s", dir, sids[i]);
        out = to_result(run_unit(s, &io, &u, local, night, false));
    }
    free(ov); free(fl); free(sj); free(setp); free(json); free(facts); free(sids);
    if (out == UPLOAD_OK && considered == 0) return UPLOAD_SKIPPED;
    return out;
}

/* Oximetry: vitals, plus raw PPG where the destination accepts it. */
static upload_result_t inst_put_oximetry(ps_inst_t *s, const upload_ox_ref_t *ref)
{
    if (!ref || !ref->recording_id[0]) return UPLOAD_ERR_UNIT_REJECTED;
    if (!s->status.accept_ox) {
        slot_lock(s);
        set_err(s, "The destination does not accept oximetry at the moment.");
        slot_unlock(s);
        return UPLOAD_ERR_TRANSIENT;
    }
    uint32_t night = ps_night_num(ref->day);
    ps_unit_t u;
    memset(&u, 0, sizeof(u));
    if (!night || !ps_night_label(ref->day, u.night, sizeof(u.night))) return UPLOAD_SKIPPED;

    char vitals[PS_PATH_MAX], manifest[PS_PATH_MAX];
    snprintf(vitals, sizeof(vitals), "%s/generations/%u/data/vitals.snt",
             ref->root_path, (unsigned)ref->generation);
    snprintf(manifest, sizeof(manifest), "%s/generations/%u/manifest.json",
             ref->root_path, (unsigned)ref->generation);
    struct stat st;
    if (!file_ok(vitals, &st) || !is_snt4(vitals)) return UPLOAD_SKIPPED;

    char *raw = read_small(manifest, 16384);
    cJSON *j = raw ? cJSON_Parse(raw) : NULL;
    free(raw);
    /* The ring serial recorded with this recording, never the ring paired
     * now; the generation manifest and the recording pointer must agree. */
    char serial[PROJECTS_SERIAL_CAP] = "";
    const cJSON *dev = j ? cJSON_GetObjectItem(j, "device") : NULL;
    const cJSON *dk = dev ? cJSON_GetObjectItem(dev, "device_key") : NULL;
    if (cJSON_IsString(dk) && strlen(dk->valuestring) < sizeof(serial)) {
        char pointer[PS_PATH_MAX];
        snprintf(pointer, sizeof(pointer), "%s/recording.json", ref->root_path);
        char *praw = read_small(pointer, 8192);
        cJSON *pj = praw ? cJSON_Parse(praw) : NULL;
        free(praw);
        const cJSON *pk = pj ? cJSON_GetObjectItem(pj, "device_key") : NULL;
        if (!pk || (cJSON_IsString(pk) && strcmp(pk->valuestring, dk->valuestring) == 0))
            strlcpy(serial, dk->valuestring, sizeof(serial));
        cJSON_Delete(pj);
    }
    const cJSON *t = j ? cJSON_GetObjectItem(j, "time") : NULL;
    const cJSON *js = t ? cJSON_GetObjectItem(t, "start_epoch_ms") : NULL;
    const cJSON *je = t ? cJSON_GetObjectItem(t, "end_epoch_ms") : NULL;
    const cJSON *jc = t ? cJSON_GetObjectItem(t, "confidence") : NULL;
    int64_t start = cJSON_IsNumber(js) ? (int64_t)(js->valuedouble / 1000) : 0;
    int64_t end = cJSON_IsNumber(je) ? (int64_t)(je->valuedouble / 1000) : 0;
    /* The ring's clock is set from this device's clock at pairing, so a time
     * taken from the ring's own header is as good as the device clock; one
     * recovered from a file name is not. */
    bool from_header = cJSON_IsString(jc) &&
                       (strcmp(jc->valuestring, "high") == 0 || strcmp(jc->valuestring, "device") == 0);
    cJSON_Delete(j);
    if (start <= 0 || end <= start) return UPLOAD_SKIPPED;
    if (!history_ok(s, start, night)) return UPLOAD_SKIPPED;

    u.kind = "ox";
    u.start_s = start;
    u.end_s = end;
    u.time_source = from_header ? "ntp" : "rtc";
    u.family = serial[0] && s_ring_family ? s_ring_family(serial) : NULL;
    unit_source(s, &u, "ring", serial);
    memset(serial, 0, sizeof(serial));
    u.n_files = 1;
    u.files[0] = (ps_file_t){ .slot = "vitals", .path = vitals };
    bool withheld = false;
    if (ref->has_ppg && ref->ppg_path[0] && file_ok(ref->ppg_path, &st) && is_snt4(ref->ppg_path)) {
        if (ppg_wanted(s, end)) {
            u.files[u.n_files++] = (ps_file_t){ .slot = "raw_ppg", .path = ref->ppg_path };
        } else if (!s->status.accept_ppg) {
            withheld = true;             /* resend if the owner opts in later */
        }
    }

    io_ctx_t c = { .s = s, .host = s->host, .bearer = s->run.tok, .inst = s->run.inst,
                   .api = &s->api_tls, .api_dead = &s->api_dead };
    ps_io_t io = make_io(&c);
    unit_res_t r = run_unit(s, &io, &u, ref->root_path, night, withheld);
    if (r == UNIT_TERMINAL) return UPLOAD_SKIPPED;
    return to_result(r);
}

static upload_result_t ps_ok_day(const char *day) { (void)day; return UPLOAD_OK; }
static upload_result_t ps_ok_group(const char *day, const upload_group_ref_t *g)
{
    (void)day; (void)g;
    return UPLOAD_OK;                    /* sessions go up whole at day_end */
}
static upload_result_t ps_ok_bundle(const char *day, const upload_bundle_ref_t *b, bool changed)
{
    (void)day; (void)b; (void)changed;
    return UPLOAD_OK;                    /* upload v2 takes no root bundle */
}
static upload_result_t ps_ok_ox_day_end(const char *day, bool any)
{
    (void)day; (void)any;
    return UPLOAD_OK;
}

static bool ps_no_test(const uploader_config_t *cfg, char *msg, size_t n)
{
    (void)cfg;
    snprintf(msg, n, "Use the Project S card to check this destination");
    return false;
}

#define PS_WRAPPERS(L, IDX)                                                              \
    static bool L##_configured(void) { return inst_configured(&s_slots[IDX]); }          \
    static upload_result_t L##_begin(void) { return inst_session_begin(&s_slots[IDX]); } \
    static void L##_end(void) { inst_session_end(&s_slots[IDX]); }                       \
    static upload_result_t L##_day_end(const char *d, bool a)                            \
    { return inst_day_end(&s_slots[IDX], d, a); }                                        \
    static upload_result_t L##_ox(const upload_ox_ref_t *r)                              \
    { return inst_put_oximetry(&s_slots[IDX], r); }

PS_WRAPPERS(psa, 0)
PS_WRAPPERS(psb, 1)

#define PS_BACKEND(NAME, ID, LABEL, L)       \
    const upload_backend_t NAME = {          \
        .id             = ID,                \
        .label          = LABEL,             \
        .bundle_only_ok = false,             \
        .supports_ox    = true,              \
        .ox_ppg_only    = false,             \
        .supports_stage = false,             \
        .stage_fmt      = UPLOAD_STAGE_FMT_CSV, \
        .is_configured  = L##_configured,    \
        .session_begin  = L##_begin,         \
        .day_begin      = ps_ok_day,         \
        .put_group      = ps_ok_group,       \
        .ox_day_begin   = NULL,              \
        .put_oximetry   = L##_ox,            \
        .ox_day_end     = ps_ok_ox_day_end,  \
        .stage_day_begin = NULL,             \
        .put_stage      = NULL,              \
        .stage_day_end  = NULL,              \
        .put_bundle     = ps_ok_bundle,      \
        .day_end        = L##_day_end,       \
        .session_end    = L##_end,           \
        .test           = ps_no_test,        \
    };

PS_BACKEND(projects_a_backend, "projects_a", "Project S (A)", psa)
PS_BACKEND(projects_b_backend, "projects_b", "Project S (B)", psb)

/* ── Live capture ────────────────────────────────────────────────────── */

void projects_settings_changed(void)
{
    for (int i = 0; i < 2; i++) {
        ps_inst_t *s = &s_slots[i];
        slot_lock(s);
        bool on = s->cfg.st == PS_ST_ACTIVE && s->cfg.en;
        slot_unlock(s);
        if (on) upload_sched_request_backend_reset(s->be_id);
    }
}

bool projects_live_capture_wanted(void)
{
    for (int i = 0; i < 2; i++) {
        ps_inst_t *s = &s_slots[i];
        slot_lock(s);
        bool want = s->cfg.st == PS_ST_ACTIVE && s->cfg.en &&
                    (!s->have_status || s->status.accept_ppg);
        slot_unlock(s);
        if (want) return true;
    }
    return false;
}

/* ── Portal API ──────────────────────────────────────────────────────── */

static void add_iso(cJSON *o, const char *k, int64_t t)
{
    if (t <= 0) {
        cJSON_AddNullToObject(o, k);
        return;
    }
    char b[24];
    ps_iso_utc(t, b, sizeof(b));
    cJSON_AddStringToObject(o, k, b);
}

#define PS_MACHINES_MAX 4

typedef struct {
    projects_machine_t m[PS_MACHINES_MAX];
    int n;
} machines_t;

static void machines_load(machines_t *ms)
{
    memset(ms, 0, sizeof(*ms));
    if (s_machines) ms->n = s_machines(ms->m, PS_MACHINES_MAX);
    if (ms->n < 0 || ms->n > PS_MACHINES_MAX) ms->n = 0;
}

static void machines_clear(machines_t *ms)
{
    memset(ms, 0, sizeof(*ms));
}

/* §11.7 display: model, the last 4 characters of the serial (shown only by
 * this device's own portal) and the code this slot's account will see.
 * Caller holds s->mu. */
static void add_machines(cJSON *o, const ps_inst_t *s, const machines_t *ms)
{
    cJSON *arr = cJSON_AddArrayToObject(o, "machines");
    for (int i = 0; ms && i < ms->n; i++) {
        const projects_machine_t *m = &ms->m[i];
        size_t len = strlen(m->serial);
        if (len < 4) continue;
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "kind", m->kind);
        cJSON_AddStringToObject(e, "model", m->model);
        cJSON_AddStringToObject(e, "serial_end", m->serial + len - 4);
        char hw[PS_ID_LEN + 1], code[PS_CODE_SHOW + 1] = "";
        if (s->cfg.hwv && ps_hw_id(s->cfg.hwk, s->cfg.hwv, m->kind, m->serial, hw, sizeof(hw)))
            ps_display_code(hw, code, sizeof(code));
        cJSON_AddStringToObject(e, "code", code);
        cJSON_AddItemToArray(arr, e);
    }
}

static cJSON *slot_json(ps_inst_t *s, const machines_t *ms)
{
    cJSON *o = cJSON_CreateObject();
    slot_lock(s);
    const ps_saved_t *c = &s->cfg;
    cJSON_AddStringToObject(o, "slot", s->letter == 'a' ? "a" : "b");
    cJSON_AddStringToObject(o, "state", ps_state_name((ps_slot_state_t)c->st));
    cJSON_AddBoolToObject(o, "enabled", c->en);
    cJSON_AddStringToObject(o, "domain", c->dom);
    char host[PS_HOST_MAX + 1] = "";
    if (c->dom[0]) ps_upload_host(c->dom, host, sizeof(host));
    cJSON_AddStringToObject(o, "host", host);
    if (c->st == PS_ST_PENDING && ps_bearer_valid(c->tok)) {
        char req[PS_REQUEST_MAX + 1];
        if (ps_pairing_request(c->tok, c->dom, req, sizeof(req)))
            cJSON_AddStringToObject(o, "request", req);
    }
    cJSON_AddStringToObject(o, "history", c->from ? "from" : "new");
    if (c->from) {
        char lbl[11];
        char d[12];
        snprintf(d, sizeof(d), "%08u", (unsigned)c->from);
        if (ps_night_label(d, lbl, sizeof(lbl))) cJSON_AddStringToObject(o, "from", lbl);
    }
    add_iso(o, "since", c->since);
    cJSON_AddStringToObject(o, "expires_at", c->exp);
    int64_t hold = s->hold_until - now_s();
    cJSON_AddNumberToObject(o, "hold_s", hold > 0 ? (double)hold : 0);
    cJSON_AddStringToObject(o, "error", s->err);
    if (s->have_status) {
        cJSON *a = cJSON_AddObjectToObject(o, "accept");
        cJSON_AddBoolToObject(a, "cpap", s->status.accept_cpap);
        cJSON_AddBoolToObject(a, "ox", s->status.accept_ox);
        cJSON_AddBoolToObject(a, "ppg", s->status.accept_ppg);
        add_iso(a, "ppg_min_end", s->status.ppg_min_end);
    }
    cJSON *k = cJSON_AddObjectToObject(o, "counts");
    cJSON_AddNumberToObject(k, "accepted", s->counts.accepted);
    cJSON_AddNumberToObject(k, "processing", s->counts.sealed);
    cJSON_AddNumberToObject(k, "stale", s->counts.stale);
    cJSON_AddNumberToObject(k, "rejected", s->counts.rejected);
    cJSON_AddNumberToObject(k, "conflict", s->counts.conflict);
    cJSON_AddNumberToObject(k, "invalid", s->counts.invalid);
    cJSON_AddNumberToObject(k, "ppg_not_requested", s->counts.ppg_not_requested);
    if (c->st == PS_ST_ACTIVE) add_machines(o, s, ms);
    slot_unlock(s);
    return o;
}

char *projects_status_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "slots");
    machines_t *ms = malloc(sizeof(*ms));
    if (ms) machines_load(ms);
    for (int i = 0; i < 2; i++) cJSON_AddItemToArray(arr, slot_json(&s_slots[i], ms));
    if (ms) machines_clear(ms);
    free(ms);
    cJSON_AddNumberToObject(root, "max_days", uploader_max_days());
    cJSON_AddBoolToObject(root, "clock_ok", clock_ok());
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* Nights and recordings on or after `from` inside the upload window. */
static void preview_counts(uint32_t from, int *nights, int *recordings)
{
    *nights = 0;
    *recordings = 0;
    int max = uploader_max_days();
    int nd = upload_index_day_count();
    for (int i = 0; i < nd && i < max; i++) {
        upload_day_t *d = upload_index_day_at(i);
        if (d && d->day >= from && d->n_groups > 0) (*nights)++;
    }
    *recordings = upload_ox_count_from(from);
}

typedef struct {
    char  msg[160];
    bool  ok;
    cJSON *extra;
} act_out_t;

static void reply(act_out_t *o, bool ok, const char *msg)
{
    o->ok = ok;
    strlcpy(o->msg, msg, sizeof(o->msg));
}

/* Caller holds s->mu.  Starts a fresh pending credential for `base`. */
static bool begin_pairing(ps_inst_t *s, const char *base, act_out_t *o)
{
    uint8_t rnd[32];
    esp_fill_random(rnd, sizeof(rnd));
    char tok[PS_BEARER_LEN + 1];
    ps_bearer_make(rnd, tok, sizeof(tok));
    memset(rnd, 0, sizeof(rnd));

    ps_saved_t *c = &s->cfg;
    /* A new domain never learns anything about the old one: no `replaces`. */
    bool same_domain = strcmp(c->dom, base) == 0;
    if (same_domain && ps_is_id(c->inst)) strlcpy(c->prev, c->inst, sizeof(c->prev));
    else if (!same_domain) c->prev[0] = '\0';
    strlcpy(c->dom, base, sizeof(c->dom));
    strlcpy(c->tok, tok, sizeof(c->tok));
    memset(tok, 0, sizeof(tok));
    c->st = PS_ST_PENDING;
    c->en = 0;
    memset(c->hwk, 0, sizeof(c->hwk));   /* the new pairing may be another account */
    c->hwv = 0;
    s->gen++;
    s->hold_until = 0;
    s->have_status = false;
    set_err(s, NULL);
    if (slot_save(s) != ESP_OK) {
        reply(o, false, "Could not save the pairing on this device.");
        return false;
    }
    reply(o, true, "Copy the pairing request into the destination, then type the code it shows.");
    return true;
}

static bool act_activate(ps_inst_t *s, const char *typed, act_out_t *o)
{
    char code[PS_CODE_LEN + 1];
    if (!ps_code_normalise(typed, code, sizeof(code))) {
        reply(o, false, "The code has 8 letters and digits.");
        return false;
    }
    slot_lock(s);
    if (s->cfg.st != PS_ST_PENDING || !ps_bearer_valid(s->cfg.tok)) {
        slot_unlock(s);
        reply(o, false, "Start pairing first.");
        return false;
    }
    char host[PS_HOST_MAX + 1], tok[PS_BEARER_LEN + 1], prev[PS_ID_LEN + 1];
    ps_upload_host(s->cfg.dom, host, sizeof(host));
    strlcpy(tok, s->cfg.tok, sizeof(tok));
    strlcpy(prev, s->cfg.prev, sizeof(prev));
    uint32_t gen = s->gen;
    slot_unlock(s);

    esp_tls_t *tls = NULL;
    bool dead = false;
    ps_inst_t scratch = { .letter = s->letter };   /* own S3 slot, unused */
    io_ctx_t c = { .s = &scratch, .host = host, .bearer = tok, .inst = "",
                   .api = &tls, .api_dead = &dead };
    ps_io_t io = make_io(&c);
    char fw[33];
    fw_version(fw);
    ps_status_t st;
    char ecode[32] = "";
    int http = ps_activate(&io, code, prev[0] ? prev : NULL, fw, s->letter, &st, ecode, sizeof(ecode));
    ps_activate_result_t res = ps_activate_classify(http, ecode, st.state);
    if (res == PS_ACT_RES_RETRY && http < 0) {
        /* The answer was lost: the code may have been used.  Ask. */
        if (tls) uph_disconnect(tls);
        tls = NULL;
        int h2 = ps_get_status(&io, &st, ecode, sizeof(ecode));
        if (h2 >= 200 && h2 < 300 && strcmp(st.state, "active") == 0) res = PS_ACT_RES_ACTIVE;
    }
    if (tls) uph_disconnect(tls);
    memset(tok, 0, sizeof(tok));

    slot_lock(s);
    if (s->gen != gen) {
        slot_unlock(s);
        reply(o, false, "Pairing changed meanwhile; start again.");
        return false;
    }
    bool ok = false;
    switch (res) {
    case PS_ACT_RES_ACTIVE: {
        if (!ps_is_id(st.installation_id) || !ps_is_id(st.destination_id)) {
            reply(o, false, "The destination sent an unusable answer.");
            break;
        }
        ps_saved_t *cf = &s->cfg;
        bool reset = ps_dest_decide(cf->dest, st.destination_id) == PS_DEST_RESET || !cf->has_salt;
        strlcpy(cf->inst, st.installation_id, sizeof(cf->inst));
        strlcpy(cf->dest, st.destination_id, sizeof(cf->dest));
        strlcpy(cf->exp, st.expires_at, sizeof(cf->exp));
        adopt_hw_key(s, &st);
        cf->prev[0] = '\0';
        cf->st = PS_ST_ACTIVE;
        if (reset) {
            esp_fill_random(cf->salt, sizeof(cf->salt));
            cf->has_salt = 1;
            cf->since = now_s();
            cf->from = 0;
            cf->en = 0;
            s->ledger_reset = true;
            memset(&s->counts, 0, sizeof(s->counts));
        }
        s->status = st;
        s->have_status = true;
        s->gen++;
        set_err(s, NULL);
        ok = slot_save(s) == ESP_OK;
        reply(o, ok, !ok ? "Paired, but saving failed. Pair again."
                    : reset ? "Paired. Choose what to upload, then turn uploads on."
                            : "Paired again with the same destination. Progress is kept.");
        if (ok) upload_sched_request_backend_reset(s->be_id);
        break;
    }
    case PS_ACT_RES_WRONG_CODE:
        reply(o, false, "That code is not right. Check it and try again.");
        break;
    case PS_ACT_RES_RESTART:
        memset(s->cfg.tok, 0, sizeof(s->cfg.tok));
        s->cfg.st = s->cfg.inst[0] ? PS_ST_STOPPED : PS_ST_NONE;
        s->gen++;
        slot_save(s);
        reply(o, false, "This pairing expired or was refused. Start again.");
        break;
    case PS_ACT_RES_BAD_REQUEST:
        reply(o, false, "The destination did not understand the request.");
        break;
    default:
        reply(o, false, http < 0 ? "Cannot reach the destination. Check the domain and the network."
                                 : "The destination is busy. Try again shortly.");
        break;
    }
    slot_unlock(s);
    return ok;
}

static bool act_refresh(ps_inst_t *s, act_out_t *o)
{
    slot_lock(s);
    bool active = s->cfg.st == PS_ST_ACTIVE && ps_bearer_valid(s->cfg.tok);
    char host[PS_HOST_MAX + 1] = "", tok[PS_BEARER_LEN + 1] = "", inst[PS_ID_LEN + 1] = "";
    if (active) {
        ps_upload_host(s->cfg.dom, host, sizeof(host));
        strlcpy(tok, s->cfg.tok, sizeof(tok));
        strlcpy(inst, s->cfg.inst, sizeof(inst));
    }
    uint32_t gen = s->gen;
    slot_unlock(s);
    if (!active) {
        reply(o, false, "This slot is not paired.");
        return false;
    }
    esp_tls_t *tls = NULL;
    bool dead = false;
    ps_inst_t scratch = { .letter = s->letter };
    io_ctx_t c = { .s = &scratch, .host = host, .bearer = tok, .inst = inst,
                   .api = &tls, .api_dead = &dead };
    ps_io_t io = make_io(&c);
    ps_status_t st;
    char code[32] = "";
    int http = ps_get_status(&io, &st, code, sizeof(code));
    if (tls) uph_disconnect(tls);
    memset(tok, 0, sizeof(tok));
    ps_disp_t d = ps_api_disposition(http, code);

    slot_lock(s);
    bool ok = false;
    if (s->gen != gen) {
        reply(o, false, "Settings changed meanwhile.");
    } else if (http >= 200 && http < 300 && strcmp(st.state, "active") == 0) {
        s->status = st;
        s->have_status = true;
        s->hold_until = 0;
        set_err(s, NULL);
        bool changed = adopt_hw_key(s, &st);
        if (strcmp(s->cfg.exp, st.expires_at) != 0) {
            strlcpy(s->cfg.exp, st.expires_at, sizeof(s->cfg.exp));
            changed = true;
        }
        if (changed) slot_save(s);
        reply(o, ok = true, "Connected.");
    } else if (d == PS_D_STOP || (http >= 200 && http < 300)) {
        s->cfg.st = PS_ST_STOPPED;
        s->gen++;
        slot_save(s);
        set_err(s, "The destination no longer accepts this device. Pair again.");
        reply(o, false, s->err);
    } else if (d == PS_D_PAUSE) {
        s->hold_until = now_s() + PS_PAUSE_S;
        set_err(s, "Uploads are paused by the destination.");
        reply(o, false, s->err);
    } else {
        reply(o, false, http < 0 ? "Cannot reach the destination." : "The destination is busy.");
    }
    slot_unlock(s);
    if (ok) upload_sched_request_pass();
    return ok;
}

esp_err_t projects_action(const char *json_in, char **json_out)
{
    *json_out = NULL;
    act_out_t o = { .ok = false };
    cJSON *in = json_in ? cJSON_Parse(json_in) : NULL;
    const cJSON *jslot = in ? cJSON_GetObjectItem(in, "slot") : NULL;
    const cJSON *jact = in ? cJSON_GetObjectItem(in, "action") : NULL;
    ps_inst_t *s = (cJSON_IsString(jslot) && strlen(jslot->valuestring) == 1)
                   ? slot_by_letter(jslot->valuestring[0]) : NULL;
    const char *act = cJSON_IsString(jact) ? jact->valuestring : "";
    const cJSON *jdom = in ? cJSON_GetObjectItem(in, "domain") : NULL;
    const char *dom_in = cJSON_IsString(jdom) ? jdom->valuestring : "";

    if (!s) {
        reply(&o, false, "Unknown slot.");
    } else if (strcmp(act, "check") == 0 || strcmp(act, "pair") == 0) {
        char base[PS_DOMAIN_MAX + 1], host[PS_HOST_MAX + 1];
        ps_dom_err_t e = ps_domain_canon(dom_in, base, sizeof(base));
        if (e != PS_DOM_OK) {
            reply(&o, false, ps_domain_err_text(e));
        } else if (!ps_upload_host(base, host, sizeof(host))) {
            reply(&o, false, "Domain too long.");
        } else if (strcmp(act, "check") == 0) {
            o.extra = cJSON_CreateObject();
            cJSON_AddStringToObject(o.extra, "domain", base);
            cJSON_AddStringToObject(o.extra, "host", host);
            reply(&o, true, "Confirm the destination.");
        } else if (!clock_ok()) {
            reply(&o, false, "The device clock is not set yet. Connect to the internet and wait a minute.");
        } else {
            slot_lock(s);
            begin_pairing(s, base, &o);
            slot_unlock(s);
        }
    } else if (strcmp(act, "activate") == 0) {
        const cJSON *jc = cJSON_GetObjectItem(in, "code");
        if (!clock_ok()) {
            reply(&o, false, "The device clock is not set yet. Connect to the internet and wait a minute.");
        } else if (!upload_sched_probe_begin()) {
            reply(&o, false, "An upload is running. Try again in a minute.");
        } else {
            act_activate(s, cJSON_IsString(jc) ? jc->valuestring : "", &o);
            upload_sched_probe_end();
        }
    } else if (strcmp(act, "refresh") == 0) {
        if (!upload_sched_probe_begin()) {
            reply(&o, false, "An upload is running. Try again in a minute.");
        } else {
            act_refresh(s, &o);
            upload_sched_probe_end();
        }
    } else if (strcmp(act, "cancel") == 0) {
        slot_lock(s);
        if (s->cfg.st == PS_ST_PENDING) {
            memset(s->cfg.tok, 0, sizeof(s->cfg.tok));
            s->cfg.st = s->cfg.inst[0] ? PS_ST_STOPPED : PS_ST_NONE;
            s->cfg.en = 0;
            s->gen++;
            slot_save(s);
        }
        slot_unlock(s);
        reply(&o, true, "Pairing cancelled. Uploads stay off.");
    } else if (strcmp(act, "enable") == 0) {
        const cJSON *je = cJSON_GetObjectItem(in, "enabled");
        const cJSON *jh = cJSON_GetObjectItem(in, "history");
        const cJSON *jf = cJSON_GetObjectItem(in, "from");
        slot_lock(s);
        if (s->cfg.st != PS_ST_ACTIVE) {
            reply(&o, false, "Pair this slot first.");
        } else {
            uint32_t from = s->cfg.from;
            bool bad = false;
            if (cJSON_IsString(jh) && strcmp(jh->valuestring, "new") == 0) {
                from = 0;
            } else if (cJSON_IsString(jh) && strcmp(jh->valuestring, "from") == 0) {
                from = cJSON_IsString(jf) ? ps_night_num(jf->valuestring) : 0;
                bad = from == 0;
            }
            if (bad) {
                reply(&o, false, "Pick a start date.");
            } else {
                bool widen = from && (!s->cfg.from || from < s->cfg.from);
                bool narrowed = from != s->cfg.from && !widen;
                s->cfg.from = from;
                if (cJSON_IsBool(je)) s->cfg.en = cJSON_IsTrue(je);
                if (!s->cfg.since) s->cfg.since = now_s();
                s->gen++;
                bool saved = slot_save(s) == ESP_OK;
                reply(&o, saved, saved ? (s->cfg.en ? "Uploads are on." : "Uploads are off.")
                                       : "Could not save.");
                /* Earlier nights were marked skipped for this slot: open them
                 * again.  Narrowing needs nothing: it only stops future sends. */
                if (saved && (widen || narrowed)) upload_sched_request_backend_reset(s->be_id);
                else if (saved && s->cfg.en) upload_sched_request_pass();
            }
        }
        slot_unlock(s);
    } else if (strcmp(act, "preview") == 0) {
        const cJSON *jf = cJSON_GetObjectItem(in, "from");
        uint32_t from = cJSON_IsString(jf) ? ps_night_num(jf->valuestring) : 0;
        if (!from) {
            reply(&o, false, "Pick a start date.");
        } else {
            int nights, recs;
            preview_counts(from, &nights, &recs);
            o.extra = cJSON_CreateObject();
            cJSON_AddNumberToObject(o.extra, "nights", nights);
            cJSON_AddNumberToObject(o.extra, "oximetry", recs);
            slot_lock(s);
            bool ppg = s->have_status && s->status.accept_ppg;
            int64_t min_end = s->have_status ? s->status.ppg_min_end : 0;
            slot_unlock(s);
            cJSON_AddBoolToObject(o.extra, "raw_ppg", ppg);
            add_iso(o.extra, "raw_ppg_from", ppg ? min_end : 0);
            reply(&o, true, "");
        }
    } else if (strcmp(act, "unpair") == 0) {
        slot_lock(s);
        nvs_job_t j = { .ns = s->ns, .cfg = &s->cfg, .erase = true };
        esp_err_t e = uploader_nvs_run(nvs_save_job, &j);
        memset(&s->cfg, 0, sizeof(s->cfg));
        s->gen++;
        s->hold_until = 0;
        s->have_status = false;
        s->ledger_reset = true;
        memset(&s->counts, 0, sizeof(s->counts));
        set_err(s, NULL);
        slot_unlock(s);
        upload_sched_request_backend_reset(s->be_id);
        reply(&o, e == ESP_OK, e == ESP_OK
              ? "Removed from this device. Also remove it in the destination's device list."
              : "Could not erase the slot settings.");
    } else {
        reply(&o, false, "Unknown action.");
    }
    cJSON_Delete(in);

    cJSON *out = o.extra ? o.extra : cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", o.ok);
    cJSON_AddStringToObject(out, "message", o.msg);
    if (s) {
        machines_t *ms = malloc(sizeof(*ms));
        if (ms) machines_load(ms);
        cJSON_AddItemToObject(out, "slot_state", slot_json(s, ms));
        if (ms) machines_clear(ms);
        free(ms);
    }
    *json_out = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return *json_out ? ESP_OK : ESP_ERR_NO_MEM;
}
