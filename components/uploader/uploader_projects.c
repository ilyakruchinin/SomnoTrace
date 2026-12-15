/*
 * SomnoTrace - Project S upload backend (presigned S3 streaming + concealed setup key)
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

#include "uploader.h"
#include "upload_paths.h"
#include "upload_http.h"
#include "upload_index.h"
#include "upload_ox.h"
#include "upload_sched.h"
#include "projects_key.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_tls.h"
#include "mbedtls/sha256.h"
#include "cJSON.h"

static const char *TAG = "upload_ps";

#define PS_API_TIMEOUT_MS   20000
#define PS_PUT_TIMEOUT_MS   60000
#define PS_TEST_TIMEOUT_MS  10000
#define PS_HDR_CAP          8192
#define PS_RESP_CAP         32768
#define PS_INIT_BUF_CAP     (PS_RESP_CAP + 4096)
#define PS_MAX_FILES        8
#define PS_MAX_SESSIONS_DAY 16

static char s_host[128];
static char s_token[96];

static esp_tls_t *s_api_tls;
static bool       s_api_peer_close;
static esp_tls_t *s_s3_tls;
static char       s_s3_host[128];
static bool       s_s3_peer_close;

/* Irreversible GDPR-safe per-device identifier: SHA-256("somnotrace-device:" || STA MAC),
 * truncated to 12 hex characters ("st_<12hex>"). */
static void ps_device_hash(char out[20])
{
    static bool s_ready = false;
    static char s_cached[20] = "st_unknown";
    if (!s_ready) {
        uint8_t mac[6] = {0};
        if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
            static const char k_salt[] = "somnotrace-device:";
            uint8_t digest[32] = {0};
            mbedtls_sha256_context ctx;
            mbedtls_sha256_init(&ctx);
            mbedtls_sha256_starts(&ctx, 0);
            mbedtls_sha256_update(&ctx, (const unsigned char *)k_salt, sizeof(k_salt) - 1);
            mbedtls_sha256_update(&ctx, mac, sizeof(mac));
            mbedtls_sha256_finish(&ctx, digest);
            mbedtls_sha256_free(&ctx);
            snprintf(s_cached, sizeof(s_cached),
                     "st_%02x%02x%02x%02x%02x%02x",
                     digest[0], digest[1], digest[2], digest[3], digest[4], digest[5]);
        }
        s_ready = true;
    }
    strlcpy(out, s_cached, 20);
}

static void ps_sanitize_fw(const char *raw, char out[40])
{
    size_t j = 0;
    if (raw) {
        for (size_t i = 0; raw[i] && j + 1 < 40; i++) {
            unsigned char c = (unsigned char)raw[i];
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_' || c == '+') {
                out[j++] = (char)c;
            }
        }
    }
    if (j == 0) {
        strlcpy(out, "0", 40);
    } else {
        out[j] = '\0';
    }
}

static void ps_build_client_headers(char *out, size_t out_cap)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    char fw[40];
    ps_sanitize_fw(desc ? desc->version : NULL, fw);

    char dev_id[20];
    ps_device_hash(dev_id);

    char stats[48] = {0};
    int slot = upload_index_backend_slot("projects");
    if (slot >= 0) {
        int max_days = uploader_max_days();
        int c_done = 0, c_tot = 0, o_done = 0, o_tot = 0;
        upload_index_backend_progress(slot, max_days, &c_done, &c_tot);
        int c_skip = upload_index_backend_skipped(slot, max_days);
        upload_ox_backend_progress(slot, max_days, &o_done, &o_tot);
        int o_skip = upload_ox_backend_skipped(slot, max_days);
        int pend = upload_index_backend_pending(slot, max_days) + upload_ox_cached_pending(slot);
        snprintf(stats, sizeof(stats), ";st=c%d/%d/%d,o%d/%d/%d,p%d",
                 c_done, c_tot, c_skip, o_done, o_tot, o_skip, pend);
    }

    snprintf(out, out_cap,
             "User-Agent: SomnoTrace/%s (ESP32-S3; id=%s)\r\n"
             "X-SomnoTrace-Client: fw=%s;id=%s;snt=4%s\r\n",
             fw, dev_id, fw, dev_id, stats);
}

static void ps_close_api(void)
{
    if (s_api_tls) {
        uph_disconnect(s_api_tls);
        s_api_tls = NULL;
    }
    s_api_peer_close = false;
}

static void ps_close_s3(void)
{
    if (s_s3_tls) {
        uph_disconnect(s_s3_tls);
        s_s3_tls = NULL;
    }
    s_s3_host[0] = '\0';
    s_s3_peer_close = false;
}

static bool ps_ensure_api(void)
{
    if (s_api_tls && !s_api_peer_close) return true;
    ps_close_api();
    s_api_tls = uph_connect(s_host, PS_API_TIMEOUT_MS);
    if (!s_api_tls && s_s3_tls) {
        /* Free the S3 socket if internal TLS heap is tight, then retry once. */
        ps_close_s3();
        s_api_tls = uph_connect(s_host, PS_API_TIMEOUT_MS);
    }
    return s_api_tls != NULL;
}

static bool ps_ensure_s3(const char *host)
{
    if (s_s3_tls && !s_s3_peer_close && strcmp(s_s3_host, host) == 0) {
        return true;
    }
    ps_close_s3();
    s_s3_tls = uph_connect(host, PS_PUT_TIMEOUT_MS);
    if (!s_s3_tls && s_api_tls) {
        /* Free the API socket if internal TLS heap is tight, then retry once. */
        ps_close_api();
        s_s3_tls = uph_connect(host, PS_PUT_TIMEOUT_MS);
    }
    if (!s_s3_tls) return false;
    strlcpy(s_s3_host, host, sizeof(s_s3_host));
    return true;
}

static int ps_api_post(const char *path, const char *body,
                       size_t buf_cap, size_t body_cap, char **resp_out)
{
    if (resp_out) *resp_out = NULL;
    bool reused = (s_api_tls != NULL && !s_api_peer_close);
    if (!ps_ensure_api()) return -1;

    char extra_hdrs[256];
    ps_build_client_headers(extra_hdrs, sizeof(extra_hdrs));

    bool pc = false;
    int status = uph_request_ex(s_api_tls, s_host, "POST", path, NULL,
                                s_token, "application/json", extra_hdrs, body,
                                "application/json", buf_cap, body_cap,
                                resp_out, NULL, &pc);
    if (pc) s_api_peer_close = true;
    if (status < 0 && reused) {
        if (resp_out) {
            free(*resp_out);
            *resp_out = NULL;
        }
        s_api_peer_close = true;
        if (!ps_ensure_api()) return -1;
        pc = false;
        status = uph_request_ex(s_api_tls, s_host, "POST", path, NULL,
                                s_token, "application/json", extra_hdrs, body,
                                "application/json", buf_cap, body_cap,
                                resp_out, NULL, &pc);
        if (pc) s_api_peer_close = true;
    }
    return status;
}

static int ps_s3_put(const char *full_url, const char *local_path, const char *md5_b64)
{
    char host[128];
    const char *path_q = NULL;
    if (!uph_parse_https_url(full_url, host, sizeof(host), &path_q)) {
        return -1;
    }

    bool reused = (s_s3_tls != NULL && !s_s3_peer_close && strcmp(s_s3_host, host) == 0);
    if (!ps_ensure_s3(host)) return -1;

    bool pc = false;
    int status = uph_put_raw_on_conn(s_s3_tls, host, path_q, local_path,
                                     "application/octet-stream", md5_b64,
                                     true, &pc);
    if (pc) s_s3_peer_close = true;
    if (status < 0 && reused) {
        s_s3_peer_close = true;
        if (!ps_ensure_s3(host)) return -1;
        pc = false;
        status = uph_put_raw_on_conn(s_s3_tls, host, path_q, local_path,
                                         "application/octet-stream", md5_b64,
                                         true, &pc);
        if (pc) s_s3_peer_close = true;
    }
    return status;
}

static void format_iso_date(const char *yyyymmdd, char out[12])
{
    if (!yyyymmdd || strlen(yyyymmdd) != 8) {
        out[0] = '\0';
        return;
    }
    snprintf(out, 12, "%.4s-%.2s-%.2s", yyyymmdd, yyyymmdd + 4, yyyymmdd + 6);
}

static upload_result_t map_http_status(int status)
{
    if (status < 0) return UPLOAD_ERR_TRANSIENT;
    if (status == 401 || status == 403 || status == 451) return UPLOAD_ERR_PERMANENT;
    if (status == 400 || status == 409 || status == 413) return UPLOAD_ERR_UNIT_REJECTED;
    if (status == 429 || status >= 500) return UPLOAD_ERR_TRANSIENT;
    if (status < 200 || status >= 300) return UPLOAD_ERR_TRANSIENT;
    return UPLOAD_OK;
}

static char *read_small_file(const char *path, size_t max_bytes)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0 || (size_t)fsz > max_bytes) {
        fclose(f);
        return NULL;
    }
    char *buf = heap_caps_malloc((size_t)fsz + 1, MALLOC_CAP_SPIRAM);
    if (!buf) buf = malloc((size_t)fsz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t nr = fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    buf[nr] = '\0';
    return buf;
}

static cJSON *build_cpap_device_meta(const char *day_dir, const char *sid)
{
    cJSON *out = cJSON_CreateObject();
    if (!out) return NULL;

    char *dm_raw = read_small_file(SD_DEVICE_METADATA_PATH, 16 * 1024);
    if (dm_raw) {
        cJSON *dm = cJSON_Parse(dm_raw);
        free(dm_raw);
        if (dm) {
            cJSON *m = cJSON_GetObjectItem(dm, "model");
            if (!m) m = cJSON_GetObjectItem(dm, "device_name");
            if (cJSON_IsString(m) && m->valuestring[0]) {
                cJSON_AddStringToObject(out, "model", m->valuestring);
            }
            cJSON_Delete(dm);
        }
    }

    const char *suffixes[] = {
        ".live.settings.json",
        ".cached.settings.json",
        "_settings.json",
    };
    char *set_raw = NULL;
    for (int i = 0; i < 3; i++) {
        char spath[384];
        snprintf(spath, sizeof(spath), "%s/%s%s", day_dir, sid, suffixes[i]);
        set_raw = read_small_file(spath, 32 * 1024);
        if (set_raw) break;
    }
    if (set_raw) {
        cJSON *root = cJSON_Parse(set_raw);
        free(set_raw);
        if (root) {
            cJSON *sp = cJSON_GetObjectItem(root, "SettingProfiles");
            cJSON *ap = sp ? cJSON_GetObjectItem(sp, "ActiveProfiles") : NULL;
            cJSON *tp = sp ? cJSON_GetObjectItem(sp, "TherapyProfiles") : NULL;
            cJSON *fp = sp ? cJSON_GetObjectItem(sp, "FeatureProfiles") : NULL;

            cJSON *tpn = ap ? cJSON_GetObjectItem(ap, "TherapyProfile") : NULL;
            if (cJSON_IsString(tpn)) {
                cJSON_AddStringToObject(out, "mode", tpn->valuestring);
            }
            if (tp) {
                cJSON *v;
                cJSON *cpap = cJSON_GetObjectItem(tp, "CpapProfile");
                if (cpap && (v = cJSON_GetObjectItem(cpap, "SetPressure")) && cJSON_IsNumber(v)) {
                    cJSON_AddNumberToObject(out, "cpap_set", v->valuedouble);
                }
                cJSON *autoset = cJSON_GetObjectItem(tp, "AutoSetProfile");
                if (autoset) {
                    if ((v = cJSON_GetObjectItem(autoset, "MinPressure")) && cJSON_IsNumber(v)) {
                        cJSON_AddNumberToObject(out, "auto_min", v->valuedouble);
                    }
                    if ((v = cJSON_GetObjectItem(autoset, "MaxPressure")) && cJSON_IsNumber(v)) {
                        cJSON_AddNumberToObject(out, "auto_max", v->valuedouble);
                    }
                }
            }
            if (fp) {
                cJSON *v;
                cJSON *epr = cJSON_GetObjectItem(fp, "EprFeature");
                if (epr) {
                    if ((v = cJSON_GetObjectItem(epr, "EprEnable")) && cJSON_IsString(v)) {
                        cJSON_AddBoolToObject(out, "epr_enable", strcmp(v->valuestring, "On") == 0);
                    }
                    if ((v = cJSON_GetObjectItem(epr, "EprPressure")) && cJSON_IsNumber(v)) {
                        cJSON_AddNumberToObject(out, "epr_level", v->valuedouble);
                    }
                    if ((v = cJSON_GetObjectItem(epr, "EprType")) && cJSON_IsString(v)) {
                        cJSON_AddStringToObject(out, "epr_type", v->valuestring);
                    }
                }
            }
            cJSON_Delete(root);
        }
    }

    if (!out->child) {
        cJSON_Delete(out);
        return NULL;
    }
    return out;
}

static upload_result_t ps_upload_unit(const char *unit_type,
                                      const char *day_yyyymmdd,
                                      const char *unit_id,
                                      cJSON *device_meta,
                                      const char *const *local_paths,
                                      const char *const *names,
                                      int n_files)
{
    if (!s_host[0] || !s_token[0]) return UPLOAD_NOT_CONFIGURED;
    if (n_files <= 0 || n_files > PS_MAX_FILES) return UPLOAD_ERR_UNIT_REJECTED;

    char iso_date[12];
    format_iso_date(day_yyyymmdd, iso_date);
    if (!iso_date[0]) return UPLOAD_ERR_UNIT_REJECTED;

    cJSON *req_obj = cJSON_CreateObject();
    if (!req_obj) return UPLOAD_ERR_TRANSIENT;
    cJSON_AddStringToObject(req_obj, "unit_type", unit_type);
    cJSON_AddStringToObject(req_obj, "session_date", iso_date);
    cJSON_AddStringToObject(req_obj, "unit_id", unit_id);
    if (device_meta) cJSON_AddItemReferenceToObject(req_obj, "device_meta", device_meta);

    cJSON *files_arr = cJSON_AddArrayToObject(req_obj, "files");
    for (int i = 0; i < n_files; i++) {
        struct stat st;
        if (stat(local_paths[i], &st) != 0 || st.st_size <= 0) {
            ESP_LOGW(TAG, "missing/empty file %s", local_paths[i]);
            cJSON_Delete(req_obj);
            return UPLOAD_ERR_UNIT_REJECTED;
        }
        char md5_hex[33];
        if (!uph_file_md5_hex(local_paths[i], md5_hex)) {
            ESP_LOGW(TAG, "md5 failed for %s", local_paths[i]);
            cJSON_Delete(req_obj);
            return UPLOAD_ERR_TRANSIENT;
        }
        cJSON *fo = cJSON_CreateObject();
        cJSON_AddStringToObject(fo, "name", names[i]);
        cJSON_AddNumberToObject(fo, "size", (double)st.st_size);
        cJSON_AddStringToObject(fo, "md5", md5_hex);
        cJSON_AddItemToArray(files_arr, fo);
    }

    char *init_body = cJSON_PrintUnformatted(req_obj);
    cJSON_Delete(req_obj);
    if (!init_body) return UPLOAD_ERR_TRANSIENT;

    /* Reuse persistent keep-alive connections across the pass (auto-reconnecting
     * on server idle close, and shedding the idle peer if RAM is tight). */
    char *resp_body = NULL;
    int status = ps_api_post("/api/v1/uploads/init", init_body,
                             PS_INIT_BUF_CAP, PS_RESP_CAP, &resp_body);
    cJSON_free(init_body);

    upload_result_t res = map_http_status(status);
    if (res != UPLOAD_OK || !resp_body) {
        ESP_LOGW(TAG, "%s %s init HTTP %d", unit_type, unit_id, status);
        free(resp_body);
        return res != UPLOAD_OK ? res : UPLOAD_ERR_TRANSIENT;
    }

    cJSON *init_json = cJSON_Parse(resp_body);
    free(resp_body);
    if (!init_json) return UPLOAD_ERR_TRANSIENT;

    cJSON *bid = cJSON_GetObjectItem(init_json, "batch_id");
    cJSON *uploads = cJSON_GetObjectItem(init_json, "uploads");
    if (!cJSON_IsString(bid) || !cJSON_IsArray(uploads)) {
        cJSON_Delete(init_json);
        return UPLOAD_ERR_TRANSIENT;
    }

    char batch_id[48];
    strlcpy(batch_id, bid->valuestring, sizeof(batch_id));

    cJSON *item = NULL;
    cJSON_ArrayForEach(item, uploads) {
        cJSON *uname = cJSON_GetObjectItem(item, "name");
        cJSON *uput  = cJSON_GetObjectItem(item, "put_url");
        cJSON *uhdrs = cJSON_GetObjectItem(item, "headers");
        if (!cJSON_IsString(uname) || !cJSON_IsString(uput)) {
            cJSON_Delete(init_json);
            return UPLOAD_ERR_TRANSIENT;
        }
        const char *local_match = NULL;
        for (int i = 0; i < n_files; i++) {
            if (strcmp(names[i], uname->valuestring) == 0) {
                local_match = local_paths[i];
                break;
            }
        }
        if (!local_match) {
            cJSON_Delete(init_json);
            return UPLOAD_ERR_TRANSIENT;
        }
        const char *md5_b64 = NULL;
        if (uhdrs) {
            cJSON *cmd5 = cJSON_GetObjectItem(uhdrs, "Content-MD5");
            if (cJSON_IsString(cmd5)) md5_b64 = cmd5->valuestring;
        }
        ESP_LOGI(TAG, "uploading %s", uname->valuestring);
        int put_st = ps_s3_put(uput->valuestring, local_match, md5_b64);
        if (put_st < 200 || put_st >= 300) {
            ESP_LOGW(TAG, "PUT %s failed HTTP %d", uname->valuestring, put_st);
            cJSON_Delete(init_json);
            return UPLOAD_ERR_TRANSIENT;
        }
    }
    cJSON_Delete(init_json);

    char comp_path[96];
    snprintf(comp_path, sizeof(comp_path), "/api/v1/uploads/%s/complete", batch_id);

    int comp_st = ps_api_post(comp_path, "{}", PS_HDR_CAP, 4096, NULL);

    res = map_http_status(comp_st);
    if (res == UPLOAD_OK) {
        ESP_LOGI(TAG, "uploaded %s unit %s (%s)", unit_type, unit_id, iso_date);
    } else {
        ESP_LOGW(TAG, "%s %s complete HTTP %d", unit_type, unit_id, comp_st);
    }
    return res;
}

static bool ps_is_configured(void)
{
    if (!uploader_is_projects_configured()) return false;
    uploader_config_t cfg;
    if (uploader_load_config(&cfg) != ESP_OK) return false;
    char h[128], t[96];
    return projects_parse_key(cfg.ps_key, h, sizeof(h), t, sizeof(t));
}

static upload_result_t ps_session_begin(void)
{
    ps_close_api();
    ps_close_s3();
    uploader_config_t cfg;
    if (uploader_load_config(&cfg) != ESP_OK || !cfg.ps_enabled || !cfg.ps_key[0]) {
        return UPLOAD_NOT_CONFIGURED;
    }
    if (!projects_parse_key(cfg.ps_key, s_host, sizeof(s_host), s_token, sizeof(s_token))) {
        ESP_LOGW(TAG, "invalid setup key format");
        return UPLOAD_ERR_PERMANENT;
    }
    return UPLOAD_OK;
}

static upload_result_t ps_day_begin(const char *day)
{
    (void)day;
    return UPLOAD_OK;
}

static upload_result_t ps_put_group(const char *day, const upload_group_ref_t *g)
{
    (void)day;
    (void)g;
    return UPLOAD_OK;
}

static upload_result_t ps_put_bundle(const char *day,
                                     const upload_bundle_ref_t *b, bool changed)
{
    (void)day;
    (void)b;
    (void)changed;
    return UPLOAD_OK;
}

static bool ends_with(const char *s, const char *suffix)
{
    if (!s || !suffix) return false;
    size_t sl = strlen(s);
    size_t sufl = strlen(suffix);
    return sl >= sufl && strcmp(s + sl - sufl, suffix) == 0;
}

static bool is_snt4_file(const char *path)
{
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t hdr[4] = {0};
    size_t nr = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (nr >= 2 && hdr[0] == 0x1f && hdr[1] == 0x8b) return true;
    if (nr == 4 && hdr[0] == 'S' && hdr[1] == 'N' && hdr[2] == 'T' && hdr[3] == '4') {
        return true;
    }
    return false;
}

static upload_result_t ps_day_end(const char *day, bool any_uploaded)
{
    if (!any_uploaded) return UPLOAD_OK;

    char day_dir[256];
    snprintf(day_dir, sizeof(day_dir), "%s/%s", SD_STREAMS_DIR, day);
    DIR *d = opendir(day_dir);
    if (!d) return UPLOAD_SKIPPED;

    char (*sids)[48] = heap_caps_calloc(PS_MAX_SESSIONS_DAY, sizeof(*sids), MALLOC_CAP_SPIRAM);
    if (!sids) sids = calloc(PS_MAX_SESSIONS_DAY, sizeof(*sids));
    if (!sids) {
        closedir(d);
        return UPLOAD_ERR_TRANSIENT;
    }

    int n_sids = 0;
    const char *suf = "_session.json";
    size_t slen = strlen(suf);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && n_sids < PS_MAX_SESSIONS_DAY) {
        size_t flen = strlen(ent->d_name);
        if (flen <= slen || strcmp(ent->d_name + flen - slen, suf) != 0) continue;
        size_t plen = flen - slen;
        if (plen == 0 || plen >= sizeof(sids[0])) continue;
        memcpy(sids[n_sids], ent->d_name, plen);
        sids[n_sids][plen] = '\0';
        n_sids++;
    }
    closedir(d);

    static const char *const k_suffixes_v4[] = {
        "_overview.snt",
        "_flow.snt",
        "_session.json",
    };

    int n_uploaded = 0;
    upload_result_t overall = UPLOAD_OK;
    for (int si = 0; si < n_sids; si++) {
        char sj_path[384];
        snprintf(sj_path, sizeof(sj_path), "%s/%s_session.json", day_dir, sids[si]);
        char *sj_raw = read_small_file(sj_path, 8192);
        if (!sj_raw) continue;
        cJSON *sj = cJSON_Parse(sj_raw);
        free(sj_raw);
        if (!sj) continue;
        cJSON *st = cJSON_GetObjectItem(sj, "state");
        const char *st_str = cJSON_IsString(st) ? st->valuestring : "";
        bool skip = (strcmp(st_str, "active") == 0 ||
                     strcmp(st_str, "storage_failed") == 0 ||
                     strncmp(st_str, "aborted_", 8) == 0);
        cJSON_Delete(sj);
        if (skip) continue;

        char ov_path[384];
        snprintf(ov_path, sizeof(ov_path), "%s/%s_overview.snt", day_dir, sids[si]);
        struct stat ov_st;
        if (stat(ov_path, &ov_st) != 0 || !S_ISREG(ov_st.st_mode) ||
            ov_st.st_size <= 0 || !is_snt4_file(ov_path)) {
            ESP_LOGI(TAG, "skipping legacy non-SNTv4 session %s", sids[si]);
            continue;
        }

        char paths[PS_MAX_FILES][384];
        char names[PS_MAX_FILES][72];
        const char *path_ptrs[PS_MAX_FILES];
        const char *name_ptrs[PS_MAX_FILES];
        int nf = 0;

        for (size_t fi = 0; fi < (sizeof(k_suffixes_v4) / sizeof(k_suffixes_v4[0])) && nf < PS_MAX_FILES; fi++) {
            snprintf(names[nf], sizeof(names[nf]), "%s%s", sids[si], k_suffixes_v4[fi]);
            snprintf(paths[nf], sizeof(paths[nf]), "%s/%s", day_dir, names[nf]);
            struct stat fst;
            if (stat(paths[nf], &fst) == 0 && S_ISREG(fst.st_mode) && fst.st_size > 0) {
                if (ends_with(names[nf], ".snt") && !is_snt4_file(paths[nf])) {
                    ESP_LOGW(TAG, "skipping non-SNTv4 file %s", names[nf]);
                    continue;
                }
                path_ptrs[nf] = paths[nf];
                name_ptrs[nf] = names[nf];
                nf++;
            }
        }
        if (nf == 0) continue;

        cJSON *meta = build_cpap_device_meta(day_dir, sids[si]);
        upload_result_t r = ps_upload_unit("cpap", day, sids[si], meta,
                                           path_ptrs, name_ptrs, nf);
        if (meta) cJSON_Delete(meta);
        if (r != UPLOAD_OK) {
            overall = r;
            break;
        }
        n_uploaded++;
    }

    free(sids);
    if (overall == UPLOAD_OK && n_uploaded == 0) return UPLOAD_SKIPPED;
    return overall;
}

static upload_result_t ps_ox_day_end(const char *day, bool any_uploaded)
{
    (void)day;
    (void)any_uploaded;
    return UPLOAD_OK;
}

/* Upload one oximetry or live-PPG recording unit to Project S.
 *
 * On-SD files keep their legacy/canonical local layout so both old and new
 * recordings remain readable in SomnoTrace without SD migration:
 *   - vitals:  <root>/generations/<gen>/data/vitals.snt
 *   - raw PPG: ref->ppg_path (typically raw_ppg_<recording_id>.snt)
 *
 * When uploaded to Project S, both files are named using the verbatim
 * `<recording_id>_<kind>.snt` convention matching CPAP sessions
 * (`<session_id>_overview.snt`, `<session_id>_flow.snt`):
 *   - `<recording_id>_vitals.snt`
 *   - `<recording_id>_raw_ppg.snt`
 *
 * This avoids S3 key collisions across multiple oximetry/PPG sessions on the
 * same night with zero server-side file renaming or merging. */
static upload_result_t ps_put_oximetry(const upload_ox_ref_t *ref)
{
    if (!ref || !ref->recording_id[0]) {
        return UPLOAD_ERR_UNIT_REJECTED;
    }

    char vitals_path[320];
    snprintf(vitals_path, sizeof(vitals_path), "%s/generations/%u/data/vitals.snt",
             ref->root_path, (unsigned)ref->generation);
    struct stat vst;
    if (stat(vitals_path, &vst) != 0 || !S_ISREG(vst.st_mode) ||
        vst.st_size <= 0 || !is_snt4_file(vitals_path)) {
        ESP_LOGI(TAG, "skipping legacy non-SNTv4 oximetry %s", ref->recording_id);
        return UPLOAD_SKIPPED;
    }

    char vitals_name[96];
    int vn = snprintf(vitals_name, sizeof(vitals_name), "%s_vitals.snt", ref->recording_id);
    if (vn <= 0 || vn >= (int)sizeof(vitals_name)) {
        ESP_LOGW(TAG, "recording_id too long for vitals upload name: %s", ref->recording_id);
        return UPLOAD_ERR_UNIT_REJECTED;
    }

    const char *paths[2] = { vitals_path, NULL };
    const char *names[2] = { vitals_name, NULL };
    int nf = 1;
    char ppg_name[96];
    if (ref->has_ppg && ref->ppg_path[0]) {
        struct stat pst;
        if (stat(ref->ppg_path, &pst) == 0 && S_ISREG(pst.st_mode) && pst.st_size > 0) {
            const char *bn = strrchr(ref->ppg_path, '/');
            const char *base = bn ? (bn + 1) : ref->ppg_path;
            if (ends_with(base, ".snt") && is_snt4_file(ref->ppg_path)) {
                int pn = snprintf(ppg_name, sizeof(ppg_name), "%s_raw_ppg.snt", ref->recording_id);
                if (pn <= 0 || pn >= (int)sizeof(ppg_name)) {
                    ESP_LOGW(TAG, "recording_id too long for PPG upload name: %s", ref->recording_id);
                    return UPLOAD_ERR_UNIT_REJECTED;
                }
                paths[nf] = ref->ppg_path;
                names[nf] = ppg_name;
                nf++;
            } else {
                ESP_LOGI(TAG, "skipping non-SNTv4 PPG file %s", base);
            }
        }
    }

    const char *unit_type = (nf == 2) ? "ppg" : "ox";
    char unit_id[96];
    if (nf == 2) {
        int un = snprintf(unit_id, sizeof(unit_id), "%s_raw_ppg", ref->recording_id);
        if (un <= 0 || un >= (int)sizeof(unit_id)) {
            return UPLOAD_ERR_UNIT_REJECTED;
        }
    } else {
        strlcpy(unit_id, ref->recording_id, sizeof(unit_id));
    }

    return ps_upload_unit(unit_type, ref->day, unit_id, NULL, paths, names, nf);
}

static void ps_session_end(void)
{
    ps_close_api();
    ps_close_s3();
    memset(s_host, 0, sizeof(s_host));
    memset(s_token, 0, sizeof(s_token));
}

static bool ps_test(const uploader_config_t *cfg, char *msg, size_t msg_len)
{
    if (!cfg || !cfg->ps_key[0]) {
        snprintf(msg, msg_len, "Enter a Project S key first");
        return false;
    }

    char host[128], tok[96];
    if (!projects_parse_key(cfg->ps_key, host, sizeof(host), tok, sizeof(tok))) {
        snprintf(msg, msg_len, "Invalid key format (expected ps1_...)");
        return false;
    }

    esp_tls_t *tls = uph_connect(host, PS_TEST_TIMEOUT_MS);
    if (!tls) {
        snprintf(msg, msg_len, "Could not connect to upload server");
        return false;
    }

    char extra_hdrs[256];
    ps_build_client_headers(extra_hdrs, sizeof(extra_hdrs));

    char *body = NULL;
    int status = uph_request_ex(tls, host, "GET", "/api/v1/me", NULL, tok,
                                "application/json", extra_hdrs, NULL, NULL,
                                PS_HDR_CAP, 4096, &body, NULL, NULL);
    uph_disconnect(tls);

    if (status == 200) {
        char label[64] = {0};
        if (body) {
            cJSON *j = cJSON_Parse(body);
            if (j) {
                cJSON *t = cJSON_GetObjectItem(j, "token");
                cJSON *lbl = t ? cJSON_GetObjectItem(t, "label") : NULL;
                if (cJSON_IsString(lbl) && lbl->valuestring[0]) {
                    strlcpy(label, lbl->valuestring, sizeof(label));
                }
                cJSON_Delete(j);
            }
        }
        free(body);
        if (label[0]) {
            snprintf(msg, msg_len, "Connected (%s)", label);
        } else {
            snprintf(msg, msg_len, "Connected");
        }
        return true;
    }

    free(body);
    if (status == 401 || status == 403) {
        snprintf(msg, msg_len, "Key rejected or revoked (HTTP %d)", status);
    } else if (status == 451) {
        snprintf(msg, msg_len, "Region unavailable (HTTP 451)");
    } else if (status < 0) {
        snprintf(msg, msg_len, "TLS / network error");
    } else {
        snprintf(msg, msg_len, "Server returned HTTP %d", status);
    }
    return false;
}

const upload_backend_t projects_backend = {
    .id             = "projects",
    .label          = "Project S",
    .bundle_only_ok = false,
    .supports_ox    = true,
    .ox_ppg_only    = false,
    .supports_stage = false,
    .stage_fmt      = UPLOAD_STAGE_FMT_CSV,
    .is_configured  = ps_is_configured,
    .session_begin  = ps_session_begin,
    .day_begin      = ps_day_begin,
    .put_group      = ps_put_group,
    .ox_day_begin   = NULL,
    .put_oximetry   = ps_put_oximetry,
    .ox_day_end     = ps_ox_day_end,
    .stage_day_begin = NULL,
    .put_stage      = NULL,
    .stage_day_end  = NULL,
    .put_bundle     = ps_put_bundle,
    .day_end        = ps_day_end,
    .session_end    = ps_session_end,
    .test           = ps_test,
};
