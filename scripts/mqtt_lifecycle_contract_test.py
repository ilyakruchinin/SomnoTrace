#!/usr/bin/env python3
# SomnoTrace - MQTT lifecycle and lock-ordering contract tests (issue #362)
# Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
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

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / os.environ.get("MAIN_DIR", "main")
mqtt = (MAIN / "mqtt_manager.c").read_text()
mqtt_h = (MAIN / "mqtt_manager.h").read_text()


def function(source, name):
    match = re.search(
        r"^(?:static )?[\w* ]+\b" + re.escape(name) + r"\([^;]+?\)\n\{",
        source,
        re.M,
    )
    if not match:
        raise AssertionError(f"missing function: {name}")
    end = source.index("\n}", match.end()) + 2
    return source[match.start():end]


code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

typedef int esp_err_t;
typedef int esp_event_base_t;
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
typedef void *QueueHandle_t;
typedef struct fake_mqtt_client *esp_mqtt_client_handle_t;
typedef const char *const char_ptr;

#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
#define portMAX_DELAY 0
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGI(tag, fmt, ...) ((void)0)
#define ESP_LOGW(tag, fmt, ...) ((void)0)
#define ESP_LOGE(tag, fmt, ...) ((void)0)
#define esp_err_to_name(e) ((e) == ESP_OK ? "OK" : "FAIL")
#define strlcpy(dst, src, sz) do { snprintf((dst), (sz), "%s", (src)); } while (0)

#define IP_EVENT 1
#define WIFI_EVENT 2
#define IP_EVENT_STA_GOT_IP 10
#define WIFI_EVENT_STA_DISCONNECTED 20
#define ESP_EVENT_ANY_ID -1

#define MQTT_EVENT_CONNECTED 1
#define MQTT_EVENT_DISCONNECTED 2
#define MQTT_EVENT_DATA 3
#define MQTT_EVENT_ERROR 4
#define MQTT_ERROR_TYPE_TCP_TRANSPORT 1
#define MQTT_ERROR_TYPE_CONNECTION_REFUSED 2

typedef enum {
    MQTT_STATE_DISABLED = 0,
    MQTT_STATE_DISCONNECTED,
    MQTT_STATE_CONNECTING,
    MQTT_STATE_CONNECTED,
} mqtt_conn_state_t;

#define MQTT_URI_MAX 128
#define MQTT_USER_MAX 64
#define MQTT_PASS_MAX 64
#define MQTT_PREFIX_MAX 32
#define MQTT_DEFAULT_PREFIX "somnotrace"

typedef struct {
    bool enabled;
    char broker_uri[MQTT_URI_MAX];
    char username[MQTT_USER_MAX];
    char password[MQTT_PASS_MAX];
    char topic_prefix[MQTT_PREFIX_MAX];
    bool discovery_en;
} mqtt_config_t;

typedef struct {
    int error_type;
    int esp_tls_last_esp_err;
    int esp_tls_stack_err;
    int esp_transport_sock_errno;
    int connect_return_code;
} esp_mqtt_error_codes_t;

typedef struct {
    esp_mqtt_client_handle_t client;
    bool retain;
    const char *topic;
    int topic_len;
    const char *data;
    int data_len;
    esp_mqtt_error_codes_t *error_handle;
} *esp_mqtt_event_handle_t;

typedef void (*esp_event_handler_t)(void *handler_args, esp_event_base_t base,
                                    int32_t event_id, void *event_data);

typedef struct {
    struct {
        struct { const char *uri; } address;
        struct { void *crt_bundle_attach; } verification;
    } broker;
    struct {
        const char *username;
        struct { const char *password; } authentication;
        const char *client_id;
    } credentials;
    struct {
        struct {
            const char *topic;
            const char *msg;
            int msg_len;
            int qos;
            int retain;
        } last_will;
        int keepalive;
    } session;
    struct {
        int stack_size;
        int priority;
    } task;
    struct {
        int size;
        int out_size;
    } buffer;
} esp_mqtt_client_config_t;

typedef struct {
    bool up;
} netprov_link_t;

struct fake_mqtt_client {
    int id;
    esp_event_handler_t cb;
    bool running;
};

static const char *TAG = "mqtt_test";
static int s_dummy_mtx = 1;
static int s_dummy_task = 2;
static int s_mtx_locks = 0;
static int s_mtx_take_calls = 0;
static int s_notify_count = 0;
static bool s_link_up = false;

static int s_publish_calls = 0;
static int s_offline_publishes = 0;
static int s_online_publishes = 0;
static int s_subscribe_calls = 0;
static int s_discovery_publishes = 0;
static int s_init_calls = 0;
static int s_start_calls = 0;
static int s_stop_calls = 0;
static int s_destroy_calls = 0;
static int s_next_client_id = 1;
static bool s_dispatch_disconnect_on_stop = true;
static bool s_fail_next_start = false;
static void *esp_crt_bundle_attach = (void *)0x1;

static void xSemaphoreTake(SemaphoreHandle_t m, int wait)
{
    (void)wait;
    assert(m != NULL);
    assert(s_mtx_locks == 0); /* catch recursive lock */
    s_mtx_locks++;
    s_mtx_take_calls++;
}

static void xSemaphoreGive(SemaphoreHandle_t m)
{
    assert(m != NULL);
    assert(s_mtx_locks == 1);
    s_mtx_locks--;
}

static void xTaskNotifyGive(TaskHandle_t t)
{
    (void)t;
    s_notify_count++;
}

static void vTaskDelay(int ticks)
{
    (void)ticks;
    assert(s_mtx_locks == 0);
}

static void netprov_get_link(netprov_link_t *out)
{
    out->up = s_link_up;
}

static const char *netprov_mdns_name_cached(void)
{
    return "somnotrace";
}

typedef struct { const char *version; } esp_app_desc_t;
static const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t d = { .version = "v4.0.6-test" };
    return &d;
}

static void handle_command_message(const char *t, int tl, const char *d, int dl)
{
    (void)t; (void)tl; (void)d; (void)dl;
}

static esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *cfg)
{
    assert(s_mtx_locks == 0);
    assert(cfg->broker.address.uri && cfg->broker.address.uri[0] != '\0');
    assert(cfg->session.last_will.topic && cfg->session.last_will.topic[0] != '\0');
    s_init_calls++;
    struct fake_mqtt_client *c = calloc(1, sizeof(*c));
    assert(c);
    c->id = s_next_client_id++;
    return c;
}

static void esp_mqtt_client_register_event(esp_mqtt_client_handle_t client,
                                           int event_id,
                                           esp_event_handler_t handler,
                                           void *handler_arg)
{
    (void)event_id; (void)handler_arg;
    assert(s_mtx_locks == 0);
    client->cb = handler;
}

static esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t client)
{
    assert(s_mtx_locks == 0);
    s_start_calls++;
    if (s_fail_next_start) {
        s_fail_next_start = false;
        return ESP_FAIL;
    }
    client->running = true;
    return ESP_OK;
}

static esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t client)
{
    assert(s_mtx_locks == 0);
    s_stop_calls++;
    /* Simulate esp_mqtt_task holding api_lock while dispatching
     * MQTT_EVENT_DISCONNECTED synchronously during teardown: if s_mtx were
     * held by the caller, this callback would deadlock just like issue #362. */
    if (s_dispatch_disconnect_on_stop && client->cb) {
        struct {
            esp_mqtt_client_handle_t client;
            bool retain;
            const char *topic;
            int topic_len;
            const char *data;
            int data_len;
            esp_mqtt_error_codes_t *error_handle;
        } ev = { .client = client };
        client->cb(NULL, 0, MQTT_EVENT_DISCONNECTED, &ev);
    }
    client->running = false;
    return ESP_OK;
}

static esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t client)
{
    assert(s_mtx_locks == 0);
    s_destroy_calls++;
    free(client);
    return ESP_OK;
}

static int esp_mqtt_client_publish(esp_mqtt_client_handle_t client,
                                   const char *topic,
                                   const char *data,
                                   int len,
                                   int qos,
                                   int retain)
{
    (void)len; (void)qos; (void)retain;
    assert(s_mtx_locks == 0); /* NEVER hold s_mtx across esp_mqtt_client_publish */
    assert(client != NULL);
    assert(topic != NULL);
    s_publish_calls++;
    if (data && strcmp(data, "offline") == 0) s_offline_publishes++;
    if (data && strcmp(data, "online") == 0) s_online_publishes++;
    if (strstr(topic, "homeassistant/") == topic) s_discovery_publishes++;
    return 0;
}

static int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t client, const char *topic, int qos)
{
    (void)qos;
    assert(s_mtx_locks == 0);
    assert(client && topic);
    s_subscribe_calls++;
    return 0;
}

'''

# Extract exact defines and functions from mqtt_manager.c
defs_match = re.search(
    r"#define MQTT_REQ_STOP.*?static void request_lifecycle\(uint32_t bits\)\n\{.*?\n\}",
    mqtt,
    re.S,
)
assert defs_match, "missing lifecycle defs/state in mqtt_manager.c"
code += defs_match.group(0) + "\n\n"
code += "static void init_device_id(void);\n"
code += "static void publish_discovery_payloads(void);\n\n"

for fn in (
    "init_device_id",
    "update_topic_strings",
    "mqtt_manager_is_enabled",
    "mqtt_manager_get_state",
    "mqtt_event_handler",
    "do_stop_client",
    "do_start_client",
    "process_lifecycle_requests",
    "mqtt_manager_start",
    "mqtt_manager_stop",
    "on_wifi_event",
    "add_device_info",
    "publish_entity_discovery",
):
    if fn == "init_device_id":
        # Replace esp_read_mac dependency inside init_device_id stub cleanly
        continue
    code += function(mqtt, fn) + "\n\n"

code += r'''
static void init_device_id(void)
{
    snprintf(s_device_id, sizeof(s_device_id), "somnotrace_aabbccddeeff");
}

static void publish_discovery_payloads(void)
{
    cJSON *cfg = cJSON_CreateObject();
    cJSON_AddStringToObject(cfg, "name", "Test");
    publish_entity_discovery("binary_sensor", "test_sensor", cfg);
}

static void reset_counters(void)
{
    s_mtx_take_calls = 0;
    s_notify_count = 0;
    s_publish_calls = 0;
    s_offline_publishes = 0;
    s_online_publishes = 0;
    s_subscribe_calls = 0;
    s_discovery_publishes = 0;
    s_init_calls = 0;
    s_start_calls = 0;
    s_stop_calls = 0;
    s_destroy_calls = 0;
}

static void simulate_broker_connect(void)
{
    struct {
        esp_mqtt_client_handle_t client;
        bool retain;
        const char *topic;
        int topic_len;
        const char *data;
        int data_len;
        esp_mqtt_error_codes_t *error_handle;
    } ev = { .client = s_client };
    assert(s_client != NULL);
    mqtt_event_handler(NULL, 0, MQTT_EVENT_CONNECTED, &ev);
    assert(s_mtx_locks == 0);
}

int main(void)
{
    (void)TAG;
    (void)s_cmd_q;
    s_mtx = &s_dummy_mtx;
    s_telemetry_task = &s_dummy_task;
    s_cfg.enabled = true;
    snprintf(s_cfg.broker_uri, sizeof(s_cfg.broker_uri), "mqtt://192.168.1.10:1883");
    snprintf(s_cfg.topic_prefix, sizeof(s_cfg.topic_prefix), "somnotrace");
    s_cfg.discovery_en = true;
    s_conn_state = MQTT_STATE_DISCONNECTED;

    /* 1. IP_EVENT_STA_GOT_IP on sys_evt takes ZERO locks and does ZERO esp-mqtt work */
    reset_counters();
    s_link_up = true;
    on_wifi_event(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, NULL);
    assert(s_mtx_locks == 0);
    assert(s_mtx_take_calls == 0);
    assert(s_init_calls == 0 && s_start_calls == 0 && s_stop_calls == 0);
    assert(s_client == NULL);
    assert(s_notify_count == 1);
    assert(s_lifecycle_req == MQTT_REQ_START);

    /* 2. mqtt_pub processes MQTT_REQ_START -> starts client & connects */
    process_lifecycle_requests();
    assert(s_mtx_locks == 0);
    assert(s_init_calls == 1 && s_start_calls == 1);
    assert(s_client != NULL);
    assert(mqtt_manager_get_state() == MQTT_STATE_CONNECTING);

    simulate_broker_connect();
    assert(mqtt_manager_get_state() == MQTT_STATE_CONNECTED);
    assert(s_online_publishes == 1);
    assert(s_discovery_publishes == 1);
    assert(s_subscribe_calls == 3);

    /* 3. Deauth while connected (the issue #362 bug!):
     *    on_wifi_event MUST NOT acquire s_mtx or call esp_mqtt_client_stop/publish. */
    reset_counters();
    s_link_up = false;
    on_wifi_event(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
    assert(s_mtx_locks == 0);
    assert(s_mtx_take_calls == 0);
    assert(s_stop_calls == 0 && s_destroy_calls == 0 && s_publish_calls == 0);
    assert(s_notify_count == 1);
    assert(s_lifecycle_req == MQTT_REQ_NET_DOWN);

    /* mqtt_pub handles teardown off sys_evt, skips "offline" publish over dead link,
     * and handles nested MQTT_EVENT_DISCONNECTED cleanly without deadlocking. */
    process_lifecycle_requests();
    assert(s_mtx_locks == 0);
    assert(s_stop_calls == 1 && s_destroy_calls == 1);
    assert(s_offline_publishes == 0);
    assert(s_client == NULL);
    assert(mqtt_manager_get_state() == MQTT_STATE_DISCONNECTED);

    /* 4. Rapid drop -> reconnect before mqtt_pub wakes up:
     *    Old client must still be stopped without "offline", then a new client started. */
    s_link_up = true;
    on_wifi_event(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, NULL);
    process_lifecycle_requests();
    simulate_broker_connect();
    esp_mqtt_client_handle_t first_client = s_client;
    assert(first_client != NULL);

    reset_counters();
    s_link_up = false;
    on_wifi_event(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
    s_link_up = true;
    on_wifi_event(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, NULL);
    assert(s_mtx_take_calls == 0);
    assert((s_lifecycle_req & (MQTT_REQ_NET_DOWN | MQTT_REQ_START)) == (MQTT_REQ_NET_DOWN | MQTT_REQ_START));

    process_lifecycle_requests();
    assert(s_stop_calls == 1 && s_destroy_calls == 1);
    assert(s_offline_publishes == 0);
    assert(s_init_calls == 1 && s_start_calls == 1);
    assert(s_client != NULL);
    assert(mqtt_manager_get_state() == MQTT_STATE_CONNECTING);
    simulate_broker_connect();
    assert(mqtt_manager_get_state() == MQTT_STATE_CONNECTED);

    /* 5. Graceful stop while link is up DOES publish "offline" cleanly before stop */
    reset_counters();
    assert(mqtt_manager_stop() == ESP_OK);
    assert(s_stop_calls == 0); /* async via mqtt_pub */
    process_lifecycle_requests();
    assert(s_offline_publishes == 1);
    assert(s_stop_calls == 1 && s_destroy_calls == 1);
    assert(s_client == NULL);
    assert(mqtt_manager_get_state() == MQTT_STATE_DISCONNECTED);

    /* 6. Failed esp_mqtt_client_start resets state & cleans up handle */
    reset_counters();
    s_fail_next_start = true;
    assert(mqtt_manager_start() == ESP_OK);
    process_lifecycle_requests();
    assert(s_init_calls == 1 && s_start_calls == 1 && s_destroy_calls == 1);
    assert(s_client == NULL);
    assert(mqtt_manager_get_state() == MQTT_STATE_DISCONNECTED);

    puts("mqtt_lifecycle_contract_test: lock-free Wi-Fi events, lifecycle ownership and recovery passed");
    return 0;
}
'''

# Sanity-check that on_wifi_event has no mutex or esp_mqtt_ calls
on_wifi_src = function(mqtt, "on_wifi_event")
assert "s_mtx" not in on_wifi_src
assert "esp_mqtt_" not in on_wifi_src
assert "mqtt_manager_start" not in on_wifi_src
assert "mqtt_manager_stop" not in on_wifi_src

assert "if (!s_mtx)" in function(mqtt, "mqtt_manager_start")

cjson_dir = os.environ.get("CJSON_DIR")
if cjson_dir:
    includes = [f"-I{cjson_dir}"]
    library = [str(Path(cjson_dir) / "cJSON.c")]
else:
    includes = ["-I/usr/include/cjson"]
    library = ["-lcjson"]

with tempfile.TemporaryDirectory(prefix="somnotrace-mqtt-lifecycle-") as tmp:
    source = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    source.write_text(code)
    command = shlex.split(os.environ.get("CC", "gcc")) + [
        "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O1", "-g",
        *includes, str(source), *library, "-o", str(binary),
    ]
    if not os.environ.get("SNT_NO_SANITIZE"):
        command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    subprocess.run(command, check=True)
    subprocess.run([str(binary)], check=True)
