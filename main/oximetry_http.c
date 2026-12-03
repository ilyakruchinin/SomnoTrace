/*
 * SomnoTrace - HTTP endpoints for canonical oximetry recordings
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3, or (at your option) any later version.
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

#include "oximetry_http.h"
#include "oximetry_canonical.h"
#include "upload_ox.h"
#include "somno_ml.h"
#include "web_auth.h"
#include "httpd_defer.h"
#include "session_graph.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sd_storage.h"

#include "esp_log.h"

char *ox_store_conversion_diagnostics_json(void);

static const char *TAG = "ox_http";

static bool query(httpd_req_t *req, const char *key, char *out, size_t out_size)
{
    char buf[512];
    if (httpd_req_get_url_query_str(req, buf, sizeof(buf)) != ESP_OK) return false;
    return httpd_query_key_value(buf, key, out, out_size) == ESP_OK;
}

static esp_err_t json_send(httpd_req_t *req, char *json)
{
    if (!json) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    cJSON_free(json);
    return e;
}

static esp_err_t oximetry_recordings_impl(httpd_req_t *req)
{
    char date_str[16];
    if (query(req, "date", date_str, sizeof(date_str)) && strlen(date_str) == 8) {
        cJSON *arr = NULL;
        if (oximetry_canonical_list_ready_for_day(date_str, &arr) == ESP_OK && arr) {
            char *s = cJSON_PrintUnformatted(arr);
            cJSON_Delete(arr);
            return json_send(req, s);
        }
        return json_send(req, strdup("[]"));
    }
    return json_send(req, oximetry_canonical_list_json());
}

/* Canonical listing scans the SD — deferred off the httpd task. */
static esp_err_t oximetry_recordings_handler(httpd_req_t *req)
{
    return httpd_defer_dispatch(req, oximetry_recordings_impl);
}

#define OX_DAYS_REVALIDATE_US  (300LL * 1000000LL)
#define OX_DAYS_REVAL_DELAY_US (5LL * 1000000LL)

static SemaphoreHandle_t  s_ox_days_mux = NULL;
static esp_timer_handle_t s_ox_days_reval_timer = NULL;
static char              *s_ox_days_json = NULL;
static size_t            s_ox_days_len = 0;
static int64_t           s_ox_days_built_us = 0;
static uint32_t          s_ox_days_gen = 0;
static bool              s_ox_days_valid = false;
static bool              s_ox_days_dirty = false;
static bool              s_ox_days_refresh_queued = false;

static void *ox_alloc_psram(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(sz);
}

static bool ox_days_refresh_now(void)
{
    if (!sd_storage_is_ready()) return false;

    uint32_t snap_gen = 0;
    if (s_ox_days_mux) {
        xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
        snap_gen = s_ox_days_gen;
        xSemaphoreGive(s_ox_days_mux);
    }

    cJSON *arr = NULL;
    char *s = NULL;
    if (oximetry_canonical_list_days(&arr) == ESP_OK && arr) {
        s = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
    }
    if (!s) {
        s = ox_alloc_psram(3);
        if (!s) return false;
        strcpy(s, "[]");
    }
    size_t slen = strlen(s);
    char *psram_json = ox_alloc_psram(slen + 1);
    if (!psram_json) {
        cJSON_free(s);
        return false;
    }
    memcpy(psram_json, s, slen + 1);
    cJSON_free(s);

    if (s_ox_days_mux) xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
    free(s_ox_days_json);
    s_ox_days_json = psram_json;
    s_ox_days_len = slen;
    s_ox_days_built_us = esp_timer_get_time();
    s_ox_days_valid = true;
    if (s_ox_days_gen == snap_gen) s_ox_days_dirty = false;
    if (s_ox_days_mux) xSemaphoreGive(s_ox_days_mux);
    return true;
}

static void ox_days_bg_refresh_cb(void *arg)
{
    (void)arg;
    ox_days_refresh_now();
    if (s_ox_days_mux) {
        xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
        s_ox_days_refresh_queued = false;
        xSemaphoreGive(s_ox_days_mux);
    }
}

static void ox_days_reval_timer_cb(void *arg)
{
    (void)arg;
    if (!httpd_defer_post(ox_days_bg_refresh_cb, NULL)) {
        if (s_ox_days_mux && xSemaphoreTake(s_ox_days_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
            s_ox_days_refresh_queued = false;
            xSemaphoreGive(s_ox_days_mux);
        }
    }
}

static esp_err_t oximetry_days_impl(httpd_req_t *req)
{
    ox_days_refresh_now();
    char *copy = NULL;
    size_t len = 0;
    if (s_ox_days_mux) xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
    if (s_ox_days_json && s_ox_days_len > 0) {
        copy = ox_alloc_psram(s_ox_days_len + 1);
        if (copy) {
            memcpy(copy, s_ox_days_json, s_ox_days_len + 1);
            len = s_ox_days_len;
        }
    }
    if (s_ox_days_mux) xSemaphoreGive(s_ox_days_mux);

    httpd_resp_set_type(req, "application/json");
    if (!copy) {
        httpd_resp_send(req, "[]", 2);
        return ESP_OK;
    }
    httpd_resp_send(req, copy, len);
    free(copy);
    return ESP_OK;
}

static esp_err_t oximetry_days_handler(httpd_req_t *req)
{
    if (s_ox_days_mux) {
        char *copy = NULL;
        size_t len = 0;
        xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
        bool hit = s_ox_days_valid && !s_ox_days_dirty && s_ox_days_json != NULL;
        if (hit) {
            copy = ox_alloc_psram(s_ox_days_len + 1);
            if (copy) {
                memcpy(copy, s_ox_days_json, s_ox_days_len + 1);
                len = s_ox_days_len;
                int64_t age = esp_timer_get_time() - s_ox_days_built_us;
                if (age >= OX_DAYS_REVALIDATE_US && !s_ox_days_refresh_queued && s_ox_days_reval_timer) {
                    s_ox_days_refresh_queued = true;
                    if (esp_timer_start_once(s_ox_days_reval_timer, OX_DAYS_REVAL_DELAY_US) != ESP_OK) {
                        s_ox_days_refresh_queued = false;
                    }
                }
            }
        }
        xSemaphoreGive(s_ox_days_mux);
        if (copy) {
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, copy, len);
            free(copy);
            return ESP_OK;
        }
    }
    return httpd_defer_dispatch(req, oximetry_days_impl);
}

void oximetry_http_invalidate_days_cache(void)
{
    if (!s_ox_days_mux) return;
    xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
    s_ox_days_dirty = true;
    s_ox_days_gen++;
    xSemaphoreGive(s_ox_days_mux);
}

void oximetry_http_warm_days_cache(void)
{
    if (!s_ox_days_mux) return;
    xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
    bool need = !s_ox_days_valid && !s_ox_days_refresh_queued;
    if (need) s_ox_days_refresh_queued = true;
    xSemaphoreGive(s_ox_days_mux);
    if (need && !httpd_defer_post(ox_days_bg_refresh_cb, NULL)) {
        xSemaphoreTake(s_ox_days_mux, portMAX_DELAY);
        s_ox_days_refresh_queued = false;
        xSemaphoreGive(s_ox_days_mux);
    }
}

static esp_err_t oximetry_recording_impl(httpd_req_t *req)
{
    char id[OXIMETRY_CANONICAL_MAX_COMPONENT];
    if (!query(req, "id", id, sizeof(id))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing id");
        return ESP_FAIL;
    }
    return json_send(req, oximetry_canonical_manifest_json(id));
}

static esp_err_t oximetry_recording_handler(httpd_req_t *req)
{
    return httpd_defer_dispatch(req, oximetry_recording_impl);
}

static esp_err_t oximetry_uploads_handler(httpd_req_t *req)
{
    (void)req;
    return json_send(req, upload_ox_status_json());
}

static esp_err_t oximetry_diagnostics_impl(httpd_req_t *req)
{
    (void)req;
    return json_send(req, ox_store_conversion_diagnostics_json());
}

static esp_err_t oximetry_diagnostics_handler(httpd_req_t *req)
{
    return httpd_defer_dispatch(req, oximetry_diagnostics_impl);
}

static esp_err_t oximetry_file_handler(httpd_req_t *req)
{
    char id[OXIMETRY_CANONICAL_MAX_COMPONENT];
    char track[24];
    char date[16] = "";
    if (!query(req, "id", id, sizeof(id)) || !query(req, "track", track, sizeof(track))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing id or track");
        return ESP_FAIL;
    }
    query(req, "date", date, sizeof(date));
    char path[OXIMETRY_CANONICAL_MAX_PATH];
    if (oximetry_canonical_resolve_track_for_day(date[0] ? date : NULL, id, track,
                                                 path, sizeof(path)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "track not found");
        return ESP_FAIL;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "track not found");
        return ESP_FAIL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) {
        fclose(f);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    uint8_t gz_magic[2] = {0, 0};
    bool is_gzip = (size >= 2 && fread(gz_magic, 1, 2, f) == 2 &&
                    gz_magic[0] == 0x1Fu && gz_magic[1] == 0x8Bu);
    fseek(f, 0, SEEK_SET);

    httpd_resp_set_type(req, strcmp(track, "events") == 0 ? "application/jsonl" :
                        "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=3600");
    /* Do NOT set Content-Encoding: gzip on SNTv4 tracks: browsers truncate
     * HTTP gzip decoding after member 0 of concatenated multi-member gzip
     * streams.  portal.html inflates all concatenated members in JS. */
    if (is_gzip) {
        httpd_resp_set_hdr(req, "Accept-Ranges", "none");
    } else {
        httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    }
    long start = 0, end = size - 1;
    char range[64];
    if (!is_gzip &&
        httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) == ESP_OK &&
        strncmp(range, "bytes=", 6) == 0) {
        char *dash = strchr(range + 6, '-');
        if (dash) {
            *dash = '\0';
            start = strtol(range + 6, NULL, 10);
            if (*(dash + 1)) end = strtol(dash + 1, NULL, 10);
            if (start < 0) start = 0;
            if (end >= size) end = size - 1;
            if (start > end || start >= size) {
                fclose(f); httpd_resp_set_status(req, "416 Range Not Satisfiable");
                return httpd_resp_send(req, NULL, 0);
            }
            char content_range[64];
            snprintf(content_range, sizeof(content_range), "bytes %ld-%ld/%ld", start, end, size);
            httpd_resp_set_hdr(req, "Content-Range", content_range);
            httpd_resp_set_status(req, "206 Partial Content");
        }
    }
    if (req->method == HTTP_HEAD) {
        char len[24]; snprintf(len, sizeof(len), "%ld", end - start + 1);
        httpd_resp_set_hdr(req, "Content-Length", len);
        fclose(f); return httpd_resp_send(req, NULL, 0);
    }
    /* Stream via the shared download worker — a long oximetry track would
     * otherwise occupy the single httpd task for the whole transfer. */
    fclose(f);
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t e = session_graph_enqueue_file(req, path, start, end - start + 1);
    if (e != ESP_OK) ESP_LOGW(TAG, "track enqueue failed: %s", esp_err_to_name(e));
    return e;
}

/* GET /api/somnostage/state — ML availability + provisional live state.
 * Stub/fork builds return available=false; the "live" block is RAM-only,
 * rough, and never a substitute for a completed .sst hypnogram. */
static esp_err_t somnostage_state_handler(httpd_req_t *req)
{
    somno_ml_live_state_t st;
    somno_ml_live_state(&st);
    char body[320];
    int n;
    if (!somno_ml_available()) {
        n = snprintf(body, sizeof(body),
                     "{\"available\":false}");
    } else {
        n = snprintf(body, sizeof(body),
                     "{\"available\":true,\"model\":\"%s\",\"active\":%s"
                     ",\"stage\":%d,\"confidence\":%.3f,\"provisional\":true}",
                     somno_ml_model_semver(),
                     st.active ? "true" : "false",
                     st.stage, (double)st.confidence);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, body, n);
    return ESP_OK;
}

void oximetry_http_register_handlers(httpd_handle_t server)
{
    if (!s_ox_days_mux) {
        s_ox_days_mux = xSemaphoreCreateMutex();
        if (!s_ox_days_mux) ESP_LOGE(TAG, "failed to create ox days cache mutex");
    }
    if (!s_ox_days_reval_timer) {
        const esp_timer_create_args_t targs = {
            .callback = ox_days_reval_timer_cb,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ox_days_reval",
        };
        if (esp_timer_create(&targs, &s_ox_days_reval_timer) != ESP_OK) {
            ESP_LOGW(TAG, "failed to create ox days reval timer");
        }
    }
    httpd_uri_t list = {
        .uri = "/api/oximetry/recordings", .method = HTTP_GET,
        .handler = oximetry_recordings_handler,
    };
    httpd_uri_t recording = {
        .uri = "/api/oximetry/recording", .method = HTTP_GET,
        .handler = oximetry_recording_handler,
    };
    httpd_uri_t uploads = {
        .uri = "/api/oximetry/uploads", .method = HTTP_GET,
        .handler = oximetry_uploads_handler,
    };
    httpd_uri_t diagnostics = {
        .uri = "/api/oximetry/diagnostics", .method = HTTP_GET,
        .handler = oximetry_diagnostics_handler,
    };
    httpd_uri_t file = {
        .uri = "/api/oximetry/file", .method = HTTP_GET,
        .handler = oximetry_file_handler,
    };
    httpd_uri_t file_head = {
        .uri = "/api/oximetry/file", .method = HTTP_HEAD,
        .handler = oximetry_file_handler,
    };
    httpd_uri_t days = {
        .uri = "/api/oximetry/days", .method = HTTP_GET,
        .handler = oximetry_days_handler,
    };
    httpd_uri_t sst_state = {
        .uri = "/api/somnostage/state", .method = HTTP_GET,
        .handler = somnostage_state_handler,
    };
    web_auth_register(server, &list);
    web_auth_register(server, &days);
    web_auth_register(server, &recording);
    web_auth_register(server, &uploads);
    web_auth_register(server, &diagnostics);
    web_auth_register(server, &file);
    web_auth_register(server, &file_head);
    web_auth_register(server, &sst_state);
}
