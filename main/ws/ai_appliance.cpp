#include "ws/include/ai_appliance.h"

#include <arpa/inet.h>
#include <cmath>
#include <ctype.h>
#include <inttypes.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

#if __has_include("esp32s3/rom/tjpgd.h")
#include "esp32s3/rom/tjpgd.h"
#elif __has_include("rom/tjpgd.h")
#include "rom/tjpgd.h"
#endif

#include "app_config.h"
#include "backlight.h"
#include "ws/include/cloud_msg_sniff.h"
#include "esp_openclaw_node.h"
#include "lv_port.h"
#include "lvgl.h"
#include "mdns_discovery.h"
#include "pressure.h"
#include "public_api.h"
#include "settings.h"
#include "state_sniffer.h"
#include "tca9535.h"
#include "units.h"
#include "utils.h"
#include "weather_logger.h"
#include "wifi.h"
#include "ws/include/ws_data.h"
#include "ws/include/ws_fields.h"
#include "ws/include/ws_gps.h"
#include "ws/include/ws_handler.h"
#ifndef CONFIG_SCREENLESS
#include "ui/views/include/ui_view_sniffer.h"
#endif

namespace AiAppliance {

std::atomic<bool> g_ai_active_atomic{false};

static const char *TAG = "AiAppliance";
static const char *NVS_NAMESPACE = "ai_app";

// PCA9535 IO1_5 = Port 1 bit 5 = pin 13 in tca9535 driver (0..7 = Port 0, 8..15 = Port 1)
static constexpr uint8_t WG1200_BUZZER_PIN = 13;
static constexpr int LCD_WIDTH = 480;
static constexpr int LCD_HEIGHT = 480;
static constexpr size_t TJPGD_WORKBUF_SIZE = 4096;
static constexpr size_t MAX_HTTP_IMAGE_BYTES = 262144; // 256 KB
static constexpr size_t MAX_LAN_FETCH_BYTES = 65536;   // 64 KB
static constexpr size_t MAX_CLOUD_WS_MSG_BYTES = 65536; // 64 KB (matches OpenClaw cap)

// Strict lock hierarchy (never invert):
//   1. g_transport_mutex (protects g_oc_node, g_oc_lease, g_cloud_ws lifecycle/TX)
//   2. lv_port_sem_take() (LVGL render mutex)
//   3. g_state_mutex     (leaf RAM-only mutex for g_cfg, g_status, g_ask_state)
static SemaphoreHandle_t g_state_mutex = nullptr;
static SemaphoreHandle_t g_transport_mutex = nullptr;
static TaskHandle_t g_sup_task_handle = nullptr;

static std::atomic<bool> g_ota_active{false};
static std::atomic<bool> g_nvs_save_pending{false};
static std::atomic<bool> g_oc_needs_reconnect{false};
static std::atomic<bool> g_cloud_needs_reconnect{false};
static std::atomic<bool> g_cloud_rpc_busy{false};
static std::atomic<bool> g_pair_approval_active{false};
static std::atomic<bool> g_cloud_disconnected{false};
static uint32_t g_cloud_backoff_ms = 8000;
static uint32_t g_cloud_retry_ms = 0;
static char g_cloud_pending_token[65] = {};
// Flash writes run only on the supervisor's internal DRAM stack.
static SemaphoreHandle_t g_cloud_commit_mutex = nullptr;
static SemaphoreHandle_t g_cloud_commit_done = nullptr;
static std::atomic<bool> g_cloud_commit_pending{false};
// Request slot. Written by persist_cloud_credentials() and snapshotted by the supervisor
// under g_cloud_commit_slot_mux; the sequence number pairs a result with its request so a
// caller that timed out can never be answered by, or answer for, another request.
static portMUX_TYPE g_cloud_commit_slot_mux = portMUX_INITIALIZER_UNLOCKED;
static char g_cloud_commit_token[65] = {};
static bool g_cloud_commit_paired = false;
static uint32_t g_cloud_commit_seq = 0;
static uint32_t g_cloud_commit_done_seq = 0;
static esp_err_t g_cloud_commit_result = ESP_FAIL;
static constexpr TickType_t CLOUD_COMMIT_TIMEOUT_TICKS = pdMS_TO_TICKS(5000);
// Set at boot when a 0.9.1 unit has a device token but no `cld_paired` key yet.
static std::atomic<bool> g_cloud_paired_migration_pending{false};
static bool persist_cloud_credentials(const char *token, bool paired);
static void pair_approval_complete(cJSON *status, void *ctx);
static cJSON *busy_payload() {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON_AddStringToObject(r, "error", "device_busy");
    return r;
}
static std::atomic<bool> g_oc_force_explicit_auth{false};

EXT_RAM_BSS_ATTR static Config g_cfg = {};
EXT_RAM_BSS_ATTR static RuntimeStatus g_status = {};
// Last "bridge.clients" snapshot from the cloud bridge. Guarded by g_state_mutex. Kept across a
// bridge disconnect (the UI greys the rows out) and cleared only when the station unpairs.
EXT_RAM_BSS_ATTR static CloudClientInfo g_cloud_clients[kMaxCloudClients] = {};
static uint8_t g_cloud_client_count = 0;
static bool g_cloud_clients_synced = false; // a snapshot has arrived since boot / last unpair
static bool g_initialized = false;

// Buzzer queue & task
struct BuzzerPattern {
    uint32_t duration_ms;
    uint32_t count;
    uint32_t gap_ms;
};
static QueueHandle_t g_buzzer_queue = nullptr;

// Touch prompt (display.ask_touch) state
struct TouchAskState {
    char request_id[48];
    char title[96];
    char message[256];
    char options[4][48];
    int option_count;
    char status[20]; // "idle", "pending", "answered", "timeout", "cancelled"
    char selected[48];
    char session_key[128];
    int64_t created_at;
    int64_t answered_at;
    uint32_t timeout_s;
};
EXT_RAM_BSS_ATTR static TouchAskState g_ask_state = {};
static EventGroupHandle_t g_ask_events = nullptr;
static constexpr EventBits_t ASK_DONE_BIT = (1 << 0);

static AskCompleteCb g_ask_async_cb = nullptr;
static void *g_ask_async_ctx = nullptr;
static char g_ask_async_req_id[48] = {};
static esp_timer_handle_t g_ask_wait_timer = nullptr;

struct DetachedAskWaiter {
    AskCompleteCb cb;
    void *ctx;
    cJSON *status_json;
};

// Async worker queue for offloaded Cloud Bridge commands, outbound events & HTTP async completion
enum class WorkKind : uint8_t {
    CLOUD_RX_MSG = 1,
    OUTBOUND_EVENT = 2,
    ASK_ASYNC_COMPLETE = 3,
    UI_VISIBILITY_SYNC = 4,
    CLOUD_PAIR_REQUEST = 5,
};

struct WorkItem {
    WorkKind kind;
    char event_name[40];
    char *json_str;
    AskCompleteCb ask_cb;
    void *ask_ctx;
    cJSON *ask_json;
};
static QueueHandle_t g_worker_queue = nullptr;
// Set by request_cloud_pairing_async(), cleared by the worker once the pairing attempt has finished.
static std::atomic<bool> g_cloud_pair_request_pending{false};

// LVGL top-layer overlay widgets
#ifndef CONFIG_SCREENLESS
static lv_obj_t *g_overlay_root = nullptr;
static lv_obj_t *g_toast_root = nullptr;
static lv_timer_t *g_overlay_timer = nullptr;
static lv_timer_t *g_toast_timer = nullptr;
static lv_timer_t *g_pair_countdown_timer = nullptr;
static lv_obj_t *g_pair_countdown_label = nullptr;
static void pair_countdown_cb(lv_timer_t *) {
    RuntimeStatus st = get_runtime_status();
    uint32_t now = (uint32_t)time(NULL);
    uint32_t left = st.cloud_pair_expires_at > now ? st.cloud_pair_expires_at - now : 0;
    if (g_pair_countdown_label) lv_label_set_text_fmt(g_pair_countdown_label, "Expires in %u:%02u", (unsigned)(left / 60), (unsigned)(left % 60));
}
static uint16_t *g_canvas_rgb565 = nullptr;
static lv_img_dsc_t g_canvas_dsc = {};
#endif

// Native OpenClaw Node state (protected by g_transport_mutex)
static esp_openclaw_node_handle_t g_oc_node = nullptr;
static esp_openclaw_node_connect_lease_t g_oc_lease = 0;
static int64_t g_oc_last_connect_attempt_ms = 0;

// Layer 2 Cloud Bridge WebSocket state (handle protected by g_transport_mutex; rx_buf owned by ws task)
static esp_websocket_client_handle_t g_cloud_ws = nullptr;
static bool g_cloud_ws_started = false;
static char *g_cloud_rx_buf = nullptr;
static size_t g_cloud_rx_len = 0;
static size_t g_cloud_rx_cap = 0;
static bool g_cloud_rx_in_text = false;
static int64_t g_cloud_last_reconnect_ms = 0;

// Weather threshold alert cooldowns
static int64_t g_last_gust_alert_sec = 0;
static int64_t g_last_rain_alert_sec = 0;
static int64_t g_last_press_alert_sec = 0;
static float g_baseline_pressure_hpa = NAN;
static int64_t g_baseline_pressure_ts = 0;

// Forward declarations
static void notify_touch_answer_async(const TouchAskState &snap);
static void rebuild_openclaw_node_if_needed();
static void stop_cloud_bridge_ws();
static void enqueue_ui_visibility_sync();
static void dispatch_detached_ask_waiter(const DetachedAskWaiter &w);

static void lock_state() {
    if (g_state_mutex) {
        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
    }
}

static void unlock_state() {
    if (g_state_mutex) {
        xSemaphoreGive(g_state_mutex);
    }
}

static void lock_transport() {
    if (g_transport_mutex) {
        xSemaphoreTake(g_transport_mutex, portMAX_DELAY);
    }
}

static void unlock_transport() {
    if (g_transport_mutex) {
        xSemaphoreGive(g_transport_mutex);
    }
}

static void refresh_active_flag_locked() {
    bool enabled = (g_cfg.openclaw_enabled || g_cfg.cloud_bridge_enabled) &&
                   !g_ota_active.load(std::memory_order_relaxed);
    g_ai_active_atomic.store(enabled, std::memory_order_relaxed);
}

static void wake_supervisor() {
    if (g_sup_task_handle != nullptr) {
        xTaskNotifyGive(g_sup_task_handle);
    }
}

static char *dup_to_psram_or_heap(const char *s) {
    if (s == nullptr) return nullptr;
    size_t n = strlen(s) + 1;
    char *copy = static_cast<char *>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (copy == nullptr) {
        copy = static_cast<char *>(malloc(n));
    }
    if (copy != nullptr) {
        memcpy(copy, s, n);
    }
    return copy;
}

static bool enqueue_work_item(WorkItem &item) {
    if (g_worker_queue != nullptr && xQueueSend(g_worker_queue, &item, 0) == pdTRUE) {
        return true;
    }
    if (item.kind == WorkKind::ASK_ASYNC_COMPLETE && item.ask_cb != nullptr) {
        // Never drop an async HTTP completion handle even if the worker queue is full
        item.ask_cb(item.ask_json, item.ask_ctx);
        item.ask_json = nullptr;
    }
    if (item.json_str != nullptr) {
        free(item.json_str);
        item.json_str = nullptr;
    }
    if (item.ask_json != nullptr) {
        cJSON_Delete(item.ask_json);
        item.ask_json = nullptr;
    }
    return false;
}

static void enqueue_ui_visibility_sync() {
    WorkItem item = {};
    item.kind = WorkKind::UI_VISIBILITY_SYNC;
    enqueue_work_item(item);
}

// ============================================================================
// 1. NVS Configuration Persistence (Committed Exclusively on DRAM Supervisor)
// ============================================================================

static void load_config_from_nvs() {
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.openclaw_enabled = false;
    snprintf(g_cfg.openclaw_session_key, sizeof(g_cfg.openclaw_session_key), "main");
    g_cfg.lan_bridge_enabled = false;
    g_cfg.cloud_bridge_enabled = false;
    snprintf(g_cfg.cloud_bridge_url, sizeof(g_cfg.cloud_bridge_url),
             "wss://esp.weatherxm.com/ws/device");
    g_cfg.wind_gust_ms_threshold = 15.0f;
    g_cfg.rain_rate_mmh_threshold = 5.0f;
    g_cfg.pressure_drop_hpa_threshold = 4.0f;

    nvs_handle_t h = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t u8 = 0;
        if (nvs_get_u8(h, "oc_en", &u8) == ESP_OK) g_cfg.openclaw_enabled = (u8 != 0);
        if (nvs_get_u8(h, "lan_en", &u8) == ESP_OK) g_cfg.lan_bridge_enabled = (u8 != 0);
        if (nvs_get_u8(h, "cld_en", &u8) == ESP_OK) g_cfg.cloud_bridge_enabled = (u8 != 0);

        size_t len = sizeof(g_cfg.openclaw_setup_code);
        nvs_get_str(h, "oc_setup", g_cfg.openclaw_setup_code, &len);
        len = sizeof(g_cfg.openclaw_gw_uri);
        nvs_get_str(h, "oc_uri", g_cfg.openclaw_gw_uri, &len);
        len = sizeof(g_cfg.openclaw_gw_token);
        nvs_get_str(h, "oc_tok", g_cfg.openclaw_gw_token, &len);
        len = sizeof(g_cfg.openclaw_session_key);
        if (nvs_get_str(h, "oc_sess", g_cfg.openclaw_session_key, &len) != ESP_OK ||
            g_cfg.openclaw_session_key[0] == '\0') {
            snprintf(g_cfg.openclaw_session_key, sizeof(g_cfg.openclaw_session_key), "main");
        }
        len = sizeof(g_cfg.default_camera_url);
        nvs_get_str(h, "cam_url", g_cfg.default_camera_url, &len);
        len = sizeof(g_cfg.cloud_bridge_url);
        nvs_get_str(h, "cld_url", g_cfg.cloud_bridge_url, &len);
        len = sizeof(g_cfg.cloud_device_token);
        nvs_get_str(h, "cld_tok", g_cfg.cloud_device_token, &len);
        esp_err_t paired_err = nvs_get_u8(h, "cld_paired", &u8);
        if (paired_err == ESP_OK) {
            g_cfg.cloud_paired = (u8 != 0);
        } else if (paired_err == ESP_ERR_NVS_NOT_FOUND && g_cfg.cloud_device_token[0] != '\0') {
            // 0.9.1 -> 0.9.3 migration: 0.9.1 had no `cld_paired` key and stored `cld_tok`
            // only once the gateway was paired. Keep that pairing across the OTA. The key
            // itself is written by the supervisor (internal DRAM stack), not from here.
            g_cfg.cloud_paired = true;
            g_cloud_paired_migration_pending.store(true);
            ESP_LOGI(TAG, "Cloud AI pairing carried over from 0.9.1 (cld_paired absent, token present)");
        }

        int32_t v_milli = 0;
        if (nvs_get_i32(h, "th_gust", &v_milli) == ESP_OK) {
            g_cfg.wind_gust_ms_threshold = (float)v_milli / 100.0f;
        }
        if (nvs_get_i32(h, "th_rain", &v_milli) == ESP_OK) {
            g_cfg.rain_rate_mmh_threshold = (float)v_milli / 100.0f;
        }
        if (nvs_get_i32(h, "th_press", &v_milli) == ESP_OK) {
            g_cfg.pressure_drop_hpa_threshold = (float)v_milli / 100.0f;
        }
        nvs_close(h);
    }

    refresh_active_flag_locked();
}

static void save_config_to_nvs_on_dram_stack() {
    Config snap = get_config();

    nvs_handle_t h = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }

    nvs_set_u8(h, "oc_en", snap.openclaw_enabled ? 1 : 0);
    nvs_set_u8(h, "lan_en", snap.lan_bridge_enabled ? 1 : 0);
    nvs_set_u8(h, "cld_en", snap.cloud_bridge_enabled ? 1 : 0);

    nvs_set_str(h, "oc_setup", snap.openclaw_setup_code);
    nvs_set_str(h, "oc_uri", snap.openclaw_gw_uri);
    nvs_set_str(h, "oc_tok", snap.openclaw_gw_token);
    nvs_set_str(h, "oc_sess", snap.openclaw_session_key[0] ? snap.openclaw_session_key : "main");
    nvs_set_str(h, "cam_url", snap.default_camera_url);
    nvs_set_str(h, "cld_url", snap.cloud_bridge_url);
    // cld_tok/cld_paired are committed together by persist_cloud_credentials().

    nvs_set_i32(h, "th_gust", (int32_t)roundf(snap.wind_gust_ms_threshold * 100.0f));
    nvs_set_i32(h, "th_rain", (int32_t)roundf(snap.rain_rate_mmh_threshold * 100.0f));
    nvs_set_i32(h, "th_press", (int32_t)roundf(snap.pressure_drop_hpa_threshold * 100.0f));

    nvs_commit(h);
    nvs_close(h);
}

void set_ota_active(bool active) {
    bool prev = g_ota_active.exchange(active, std::memory_order_relaxed);
    if (prev == active) return;
    lock_state();
    refresh_active_flag_locked();
    unlock_state();
    g_oc_needs_reconnect.store(true, std::memory_order_relaxed);
    g_cloud_needs_reconnect.store(true, std::memory_order_relaxed);
    wake_supervisor();
}

Config get_config() {
    lock_state();
    Config copy = g_cfg;
    unlock_state();
    return copy;
}

RuntimeStatus get_runtime_status() {
    lock_state();
    RuntimeStatus copy = g_status;
    unlock_state();
    return copy;
}

// ============================================================================
// 2. Passive Buzzer Driver (PCA9535 IO1_5 / Pin 13)
// ============================================================================

static void wg1200_buzzer_beep_blocking(uint32_t duration_ms) {
#ifndef CONFIG_SCREENLESS
    if (duration_ms == 0) return;
    if (duration_ms < 20) duration_ms = 20;
    if (duration_ms > 1000) duration_ms = 1000;

    tca9535_set_direction(WG1200_BUZZER_PIN, true);
    int64_t end_us = esp_timer_get_time() + (int64_t)duration_ms * 1000LL;
    int64_t next_yield_us = esp_timer_get_time() + 25000LL;
    while (esp_timer_get_time() < end_us) {
        tca9535_set_level(WG1200_BUZZER_PIN, true);
        esp_rom_delay_us(150);
        tca9535_set_level(WG1200_BUZZER_PIN, false);
        esp_rom_delay_us(150);
        int64_t now_us = esp_timer_get_time();
        if (now_us >= next_yield_us && now_us + 2000LL < end_us) {
            vTaskDelay(1);
            next_yield_us = esp_timer_get_time() + 25000LL;
        }
    }
    // Always leave buzzer pin LOW so Q7 does not draw DC current
    tca9535_set_level(WG1200_BUZZER_PIN, false);
#else
    (void)duration_ms;
#endif
}

static void buzzer_task(void *arg) {
    (void)arg;
    BuzzerPattern pat = {};
    for (;;) {
        if (xQueueReceive(g_buzzer_queue, &pat, portMAX_DELAY) == pdTRUE) {
            uint32_t count = pat.count < 1 ? 1 : (pat.count > 6 ? 6 : pat.count);
            uint32_t dur = pat.duration_ms < 20 ? 20 : (pat.duration_ms > 1000 ? 1000 : pat.duration_ms);
            uint32_t gap = pat.gap_ms < 20 ? 20 : (pat.gap_ms > 1000 ? 1000 : pat.gap_ms);
            for (uint32_t i = 0; i < count; ++i) {
                wg1200_buzzer_beep_blocking(dur);
                if (i + 1 < count) {
                    vTaskDelay(pdMS_TO_TICKS(gap));
                }
            }
        }
    }
}

static void enqueue_buzzer(uint32_t duration_ms, uint32_t count = 1, uint32_t gap_ms = 80) {
    if (duration_ms == 0 || g_buzzer_queue == nullptr) return;
    BuzzerPattern pat = {
        .duration_ms = duration_ms,
        .count = count,
        .gap_ms = gap_ms,
    };
    xQueueOverwrite(g_buzzer_queue, &pat);
}

static bool apply_buzzer_pattern_name(
    const char *pattern,
    uint32_t *out_dur_ms,
    uint32_t *out_count,
    uint32_t *out_gap_ms) {
    if (pattern == nullptr || pattern[0] == '\0') return false;
    if (strcasecmp(pattern, "none") == 0 || strcasecmp(pattern, "silent") == 0 ||
        strcasecmp(pattern, "off") == 0 || strcmp(pattern, "0") == 0) {
        *out_dur_ms = 0;
        *out_count = 0;
        return true;
    }
    if (strcasecmp(pattern, "tick") == 0) {
        *out_dur_ms = 30;
        *out_count = 1;
        *out_gap_ms = 40;
        return true;
    }
    if (strcasecmp(pattern, "chirp") == 0 || strcasecmp(pattern, "short") == 0) {
        *out_dur_ms = 60;
        *out_count = 1;
        *out_gap_ms = 50;
        return true;
    }
    if (strcasecmp(pattern, "beep") == 0) {
        *out_dur_ms = 120;
        *out_count = 1;
        *out_gap_ms = 60;
        return true;
    }
    if (strcasecmp(pattern, "chime") == 0) {
        *out_dur_ms = 90;
        *out_count = 2;
        *out_gap_ms = 60;
        return true;
    }
    if (strcasecmp(pattern, "double") == 0) {
        *out_dur_ms = 120;
        *out_count = 2;
        *out_gap_ms = 80;
        return true;
    }
    if (strcasecmp(pattern, "alert") == 0 || strcasecmp(pattern, "warn") == 0) {
        *out_dur_ms = 180;
        *out_count = 3;
        *out_gap_ms = 90;
        return true;
    }
    if (strcasecmp(pattern, "alarm") == 0 || strcasecmp(pattern, "critical") == 0 ||
        strcasecmp(pattern, "siren") == 0) {
        *out_dur_ms = 100;
        *out_count = 5;
        *out_gap_ms = 70;
        return true;
    }
    return false;
}

cJSON *action_buzzer_play(const cJSON *params) {
    uint32_t duration_ms = 150;
    uint32_t count = 1;
    uint32_t gap_ms = 80;
    const char *pattern_used = nullptr;

    if (cJSON_IsObject(params)) {
        const cJSON *j_pat = cJSON_GetObjectItemCaseSensitive(params, "pattern");
        if (cJSON_IsString(j_pat) && j_pat->valuestring != nullptr) {
            if (apply_buzzer_pattern_name(j_pat->valuestring, &duration_ms, &count, &gap_ms)) {
                pattern_used = j_pat->valuestring;
            }
        }
        const cJSON *j_dur = cJSON_GetObjectItemCaseSensitive(params, "duration_ms");
        if (cJSON_IsNumber(j_dur)) duration_ms = (uint32_t)j_dur->valuedouble;
        const cJSON *j_cnt = cJSON_GetObjectItemCaseSensitive(params, "count");
        if (cJSON_IsNumber(j_cnt)) count = (uint32_t)j_cnt->valuedouble;
        const cJSON *j_gap = cJSON_GetObjectItemCaseSensitive(params, "gap_ms");
        if (cJSON_IsNumber(j_gap)) gap_ms = (uint32_t)j_gap->valuedouble;
    }

    if (duration_ms > 0) {
        if (duration_ms < 20) duration_ms = 20;
        if (duration_ms > 1000) duration_ms = 1000;
        if (count < 1) count = 1;
        if (count > 6) count = 6;
        if (gap_ms < 20) gap_ms = 20;
        if (gap_ms > 1000) gap_ms = 1000;
        enqueue_buzzer(duration_ms, count, gap_ms);
    }

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    if (pattern_used != nullptr) {
        cJSON_AddStringToObject(res, "pattern", pattern_used);
    }
    cJSON_AddNumberToObject(res, "duration_ms", duration_ms);
    cJSON_AddNumberToObject(res, "count", count);
    cJSON_AddNumberToObject(res, "gap_ms", gap_ms);
    return res;
}

// ============================================================================
// 3. Weather Telemetry & History Actions (weather.read, weather.history)
// ============================================================================

static void add_finite_or_null(cJSON *obj, const char *key, float val, int decimals = 2) {
    if (std::isfinite(val)) {
        double scale = pow(10.0, decimals);
        cJSON_AddNumberToObject(obj, key, round((double)val * scale) / scale);
    } else {
        cJSON_AddNullToObject(obj, key);
    }
}

struct StationLocation {
    bool has_coords = false;
    float lat = NAN;
    float lon = NAN;
    char address[64] = {};
    char h3_cell[24] = {};
};

static StationLocation get_station_location() {
    StationLocation loc = {};
    WsGps::GpsData gps = {};
    WsGps::get_last_gps_data(&gps);
    if (WsGps::gps_data_has_required_fields(&gps)) {
        float lat = NAN, lon = NAN;
        if (WsFields::get_field_val_from_pack(&gps.field_pack, WsFields::FieldType::GPS_LAT, NULL, &lat) == WsCommon::RetRes::OK &&
            WsFields::get_field_val_from_pack(&gps.field_pack, WsFields::FieldType::GPS_LON, NULL, &lon) == WsCommon::RetRes::OK &&
            std::isfinite(lat) && std::isfinite(lon) &&
            lat >= -90.0f && lat <= 90.0f && lon >= -180.0f && lon <= 180.0f) {
            loc.has_coords = true;
            loc.lat = lat;
            loc.lon = lon;
        }
    }
    PublicApi::get_cached_address(loc.address, sizeof(loc.address));
    if (!PublicApi::get_cached_cell_index(loc.h3_cell, sizeof(loc.h3_cell)) && loc.has_coords) {
        uint64_t h3 = WsGps::calc_h3_index();
        if (h3 != 0) {
            WsGps::get_cell_id_str(h3, loc.h3_cell, sizeof(loc.h3_cell));
        }
    }
    return loc;
}

cJSON *action_weather_read() {
    WsFields::FieldPack pack = {};
    bool has_pack = StateSniffer::get_latest_weather_pack(&pack);
    float indoor_press_hpa = Pressure::get_latest_val();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "gateway_id", MdnsDiscovery::get_stable_gateway_id());
    cJSON_AddStringToObject(root, "device_name", Settings::get_device_name() ? Settings::get_device_name() : "WeatherXM WG1200");
    cJSON_AddStringToObject(root, "firmware", APP_VERSION);

    bool is_paired = (WsHandler::get_pair_state() == WsHandler::PairState::PAIRED);
    cJSON_AddBoolToObject(root, "station_paired", is_paired);
    cJSON_AddNumberToObject(root, "station_id", (double)WsHandler::get_paired_id());
    cJSON_AddNumberToObject(root, "packet_reception_pct", WsHandler::get_packet_reception());

    float raw_temp = NAN, raw_hum = NAN, raw_wind_speed = NAN, raw_wind_gust = NAN;
    float raw_solar = NAN, raw_precip_rate = NAN, raw_precip_cml = NAN, raw_press = NAN;
    uint16_t raw_wind_dir_u16 = 0;
    bool wind_dir_avail = false;
    uint8_t raw_uv = 0;
    bool uv_avail = false;
    int rssi_dbm = 0;
    bool rssi_avail = false;
    uint16_t bat_mv = 0;
    bool bat_mv_avail = false;
    bool bat_low = false;
    bool bat_low_avail = false;

    if (has_pack) {
        WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_TEMP, NULL, &raw_temp);
        WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_HUM, NULL, &raw_hum);
        WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_WIND_SPEED, NULL, &raw_wind_speed);
        WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_WIND_GUST, NULL, &raw_wind_gust);
        wind_dir_avail = (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_WIND_DIR, NULL, &raw_wind_dir_u16) == WsCommon::RetRes::OK);
        WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_SOLAR_RAD, NULL, &raw_solar);
        uv_avail = (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_UV_INDEX, NULL, &raw_uv) == WsCommon::RetRes::OK);
        if (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_PRECIP_RATE, NULL, &raw_precip_rate) != WsCommon::RetRes::OK) {
            raw_precip_rate = WsData::get_precip_rate();
        }
        WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_PRECIP_CML, NULL, &raw_precip_cml);
        if (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::WEATHER_PRESSURE, NULL, &raw_press) != WsCommon::RetRes::OK) {
            if (indoor_press_hpa > 0.0f) raw_press = indoor_press_hpa;
        }
        rssi_avail = (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::META_RSSI, NULL, &rssi_dbm) == WsCommon::RetRes::OK);
        bat_mv_avail = (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::META_BAT_MV, NULL, &bat_mv) == WsCommon::RetRes::OK);
        bat_low_avail = (WsFields::get_field_val_from_pack(&pack, WsFields::FieldType::META_BAT_LOW, NULL, &bat_low) == WsCommon::RetRes::OK);
    } else if (indoor_press_hpa > 0.0f) {
        raw_press = indoor_press_hpa;
    }

    float feels_like_c = raw_temp;
    if (std::isfinite(raw_temp) && std::isfinite(raw_hum) && std::isfinite(raw_wind_speed)) {
        feels_like_c = Units::calculate_feels_like(raw_temp, raw_wind_speed, raw_hum);
    }
    float precip_daily_mm = WsData::get_daily_precip();

    // pack.ts stays 0 only while the gateway clock is not set yet; say so instead of 1970.
    if (has_pack && pack.ts == 0) {
        cJSON_AddNullToObject(root, "timestamp");
    } else {
        cJSON_AddNumberToObject(root, "timestamp", has_pack ? (double)pack.ts : (double)time(NULL));
    }
    cJSON_AddBoolToObject(root, "has_weather", has_pack && std::isfinite(raw_temp));

    // Canonical SI / Metric fields for AI agents & MCP tools
    add_finite_or_null(root, "temp_c", raw_temp, 2);
    add_finite_or_null(root, "temperature_c", raw_temp, 2);
    add_finite_or_null(root, "feels_like_c", feels_like_c, 2);
    add_finite_or_null(root, "humidity_pct", raw_hum, 1);
    add_finite_or_null(root, "pressure_hpa", raw_press, 2);
    add_finite_or_null(root, "wind_speed_ms", raw_wind_speed, 2);
    add_finite_or_null(root, "wind_gust_ms", raw_wind_gust, 2);
    if (wind_dir_avail && raw_wind_dir_u16 <= 360) {
        cJSON_AddNumberToObject(root, "wind_dir_deg", raw_wind_dir_u16);
        cJSON_AddStringToObject(root, "wind_dir_cardinal", Units::wind_dir_to_cardinal(raw_wind_dir_u16));
    } else {
        cJSON_AddNullToObject(root, "wind_dir_deg");
        cJSON_AddStringToObject(root, "wind_dir_cardinal", "");
    }
    add_finite_or_null(root, "precip_rate_mmh", raw_precip_rate, 2);
    add_finite_or_null(root, "precip_daily_mm", precip_daily_mm, 2);
    add_finite_or_null(root, "precip_cml_mm", raw_precip_cml, 2);
    if (uv_avail) {
        cJSON_AddNumberToObject(root, "uv_index", raw_uv);
    } else {
        cJSON_AddNullToObject(root, "uv_index");
    }
    add_finite_or_null(root, "solar_irradiance_wm2", raw_solar, 1);

    if (rssi_avail) cJSON_AddNumberToObject(root, "lora_rssi_dbm", rssi_dbm);
    if (bat_mv_avail && bat_mv > 0 && bat_mv < 5100) {
        cJSON_AddNumberToObject(root, "battery_mv", bat_mv);
    } else {
        cJSON_AddNullToObject(root, "battery_mv");
    }
    if (bat_low_avail) {
        cJSON_AddBoolToObject(root, "battery_low", bat_low);
    } else {
        cJSON_AddNullToObject(root, "battery_low");
    }

    // Station location metadata (when known via paired GPS or WeatherXM Public API)
    StationLocation loc = get_station_location();
    if (loc.has_coords || loc.address[0] != '\0' || loc.h3_cell[0] != '\0') {
        cJSON *loc_obj = cJSON_CreateObject();
        if (loc.address[0] != '\0') cJSON_AddStringToObject(loc_obj, "address", loc.address);
        else cJSON_AddNullToObject(loc_obj, "address");
        if (loc.has_coords) {
            add_finite_or_null(loc_obj, "lat", loc.lat, 5);
            add_finite_or_null(loc_obj, "lon", loc.lon, 5);
        } else {
            cJSON_AddNullToObject(loc_obj, "lat");
            cJSON_AddNullToObject(loc_obj, "lon");
        }
        if (loc.h3_cell[0] != '\0') cJSON_AddStringToObject(loc_obj, "h3_cell", loc.h3_cell);
        else cJSON_AddNullToObject(loc_obj, "h3_cell");
        cJSON_AddItemToObject(root, "location", loc_obj);
    }

    // Also include active user display units for convenience
    const auto *t_desc = Units::get_temp_unit_desc(nullptr, Settings::get_temp_unit());
    const auto *w_desc = Units::get_wind_speed_unit_desc(nullptr, Settings::get_wind_speed_unit());
    const auto *p_desc = Units::get_precip_unit_desc(nullptr, Settings::get_precip_unit());
    const auto *pr_desc = Units::get_press_unit_desc(nullptr, Settings::get_press_unit());
    cJSON *units = cJSON_CreateObject();
    cJSON_AddStringToObject(units, "temp", t_desc ? t_desc->symbol : "°C");
    cJSON_AddStringToObject(units, "wind", w_desc ? w_desc->symbol : "m/s");
    cJSON_AddStringToObject(units, "precip", p_desc ? p_desc->symbol : "mm");
    cJSON_AddStringToObject(units, "press", pr_desc ? pr_desc->symbol : "hPa");
    cJSON_AddItemToObject(root, "units", units);

    return root;
}

static void fmt_float_or_null(char *dst, size_t cap, float val, int decimals) {
    if (std::isfinite(val)) {
        snprintf(dst, cap, "%.*f", decimals, (double)val);
    } else {
        snprintf(dst, cap, "null");
    }
}

cJSON *action_weather_history(const cJSON *params) {
    int max_points = 48; // Default 4 hours of 5-min rollups (or up to 288 for full 24h)
    if (cJSON_IsObject(params)) {
        const cJSON *j_win = cJSON_GetObjectItemCaseSensitive(params, "window");
        if (cJSON_IsString(j_win) && j_win->valuestring) {
            if (strcmp(j_win->valuestring, "1h") == 0) max_points = 12;
            else max_points = 288;
        }
        const cJSON *j_pts = cJSON_GetObjectItemCaseSensitive(params, "limit");
        if (!cJSON_IsNumber(j_pts)) {
            j_pts = cJSON_GetObjectItemCaseSensitive(params, "points");
        }
        if (cJSON_IsNumber(j_pts)) {
            max_points = (int)j_pts->valuedouble;
            if (max_points < 1) max_points = 1;
            if (max_points > 288) max_points = 288;
        }
    }

    auto aggs = WeatherLogger::get_aggregates();
    size_t total = aggs.size();
    size_t start_idx = (total > (size_t)max_points) ? (total - (size_t)max_points) : 0;
    size_t slice_count = total - start_idx;

    // Serialize rollups_5m into a single PSRAM buffer and attach via cJSON_AddRawToObject
    // so limit=288 never allocates ~3,456 small internal-DRAM cJSON nodes.
    size_t raw_cap = slice_count * 256U + 64U;
    char *raw_buf = static_cast<char *>(heap_caps_malloc(raw_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (raw_buf == nullptr) {
        raw_buf = static_cast<char *>(malloc(raw_cap));
    }

    float min_temp = NAN, max_temp = NAN, max_gust = NAN, total_rain = 0.0f;
    size_t returned_valid = 0;

    size_t off = 0;
    if (raw_buf != nullptr) {
        raw_buf[off++] = '[';
    }

    for (size_t i = start_idx; i < total; ++i) {
        const auto &a = aggs[i];
        if (!a.valid) continue;

        if (raw_buf != nullptr && off + 240U < raw_cap) {
            char s_temp[20], s_hum[20], s_ws[20], s_wg[20], s_wd[20];
            char s_pr[20], s_pa[20], s_p[20], s_sol[20];
            fmt_float_or_null(s_temp, sizeof(s_temp), a.temp_avg, 2);
            fmt_float_or_null(s_hum, sizeof(s_hum), a.hum_avg, 1);
            fmt_float_or_null(s_ws, sizeof(s_ws), a.wind_speed_avg, 2);
            fmt_float_or_null(s_wg, sizeof(s_wg), a.wind_gust_max, 2);
            fmt_float_or_null(s_wd, sizeof(s_wd), a.wind_dir_prevailing, 0);
            fmt_float_or_null(s_pr, sizeof(s_pr), a.precip_avg, 2);
            fmt_float_or_null(s_pa, sizeof(s_pa), a.precip_accum, 2);
            fmt_float_or_null(s_p, sizeof(s_p), a.pressure_avg, 2);
            fmt_float_or_null(s_sol, sizeof(s_sol), a.solar_rad_avg, 1);

            int n = snprintf(
                raw_buf + off,
                raw_cap - off,
                "%s{\"ts\":%" PRId64 ",\"temp_c\":%s,\"humidity_pct\":%s,\"wind_speed_ms\":%s,"
                "\"wind_gust_ms\":%s,\"wind_dir_deg\":%s,\"precip_rate_mmh\":%s,"
                "\"precip_accum_mm\":%s,\"pressure_hpa\":%s,\"solar_wm2\":%s}",
                returned_valid > 0 ? "," : "",
                (int64_t)a.timestamp,
                s_temp, s_hum, s_ws, s_wg, s_wd, s_pr, s_pa, s_p, s_sol);
            if (n > 0 && off + (size_t)n < raw_cap) {
                off += (size_t)n;
            }
        }
        returned_valid++;

        if (std::isfinite(a.temp_avg)) {
            if (std::isnan(min_temp) || a.temp_avg < min_temp) min_temp = a.temp_avg;
            if (std::isnan(max_temp) || a.temp_avg > max_temp) max_temp = a.temp_avg;
        }
        if (std::isfinite(a.wind_gust_max)) {
            if (std::isnan(max_gust) || a.wind_gust_max > max_gust) max_gust = a.wind_gust_max;
        }
        if (std::isfinite(a.precip_accum)) {
            total_rain += a.precip_accum;
        }
    }

    if (raw_buf != nullptr) {
        raw_buf[off++] = ']';
        raw_buf[off] = '\0';
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "total_buckets_24h", (double)total);
    cJSON_AddNumberToObject(root, "returned_buckets", (double)returned_valid);

    cJSON *summary = cJSON_CreateObject();
    add_finite_or_null(summary, "temp_min_c", min_temp, 2);
    add_finite_or_null(summary, "temp_max_c", max_temp, 2);
    add_finite_or_null(summary, "wind_gust_max_ms", max_gust, 2);
    add_finite_or_null(summary, "precip_accum_mm", total_rain, 2);
    cJSON_AddItemToObject(root, "summary", summary);

    if (raw_buf != nullptr) {
        cJSON_AddRawToObject(root, "rollups_5m", raw_buf);
        free(raw_buf);
    } else {
        cJSON_AddItemToObject(root, "rollups_5m", cJSON_CreateArray());
    }

    return root;
}


// ============================================================================
// 4. LVGL Canvas, Cards & Interactive Touch Prompts (display.*)
// ============================================================================

static uint32_t parse_hex_color(const char *hex, uint32_t fallback = 0x38BDF8) {
    if (hex == nullptr || hex[0] == '\0') return fallback;
    if (hex[0] == '#') hex++;
    char *end = nullptr;
    unsigned long v = strtoul(hex, &end, 16);
    if (end == hex) return fallback;
    return (uint32_t)(v & 0xFFFFFFU);
}

static uint32_t accent_from_level(const char *level, uint32_t fallback = 0x38BDF8) {
    if (level == nullptr || level[0] == '\0') return fallback;
    if (strcasecmp(level, "ok") == 0 || strcasecmp(level, "success") == 0 ||
        strcasecmp(level, "good") == 0) {
        return 0x10B981;
    }
    if (strcasecmp(level, "warn") == 0 || strcasecmp(level, "warning") == 0 ||
        strcasecmp(level, "caution") == 0) {
        return 0xF59E0B;
    }
    if (strcasecmp(level, "error") == 0 || strcasecmp(level, "danger") == 0 ||
        strcasecmp(level, "critical") == 0 || strcasecmp(level, "alert") == 0) {
        return 0xEF4444;
    }
    if (strcasecmp(level, "info") == 0) {
        return 0x38BDF8;
    }
    return fallback;
}

static cJSON *build_ask_status_json_locked(const char *request_id) {
    cJSON *res = cJSON_CreateObject();
    if (request_id != nullptr && request_id[0] != '\0' &&
        strcmp(g_ask_state.request_id, request_id) != 0) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "request_id_not_found");
        return res;
    }
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "request_id", g_ask_state.request_id);
    cJSON_AddStringToObject(res, "status", g_ask_state.status[0] ? g_ask_state.status : "idle");
    cJSON_AddStringToObject(res, "title", g_ask_state.title);
    cJSON_AddStringToObject(res, "message", g_ask_state.message);
    cJSON_AddStringToObject(res, "selected", g_ask_state.selected);
    cJSON_AddNumberToObject(res, "created_at", (double)g_ask_state.created_at);
    cJSON_AddNumberToObject(res, "answered_at", (double)g_ask_state.answered_at);
    return res;
}

static DetachedAskWaiter detach_ask_waiter_locked() {
    DetachedAskWaiter w = {nullptr, nullptr, nullptr};
    if (g_ask_wait_timer != nullptr) {
        esp_timer_stop(g_ask_wait_timer);
    }
    if (g_ask_async_cb != nullptr) {
        w.cb = g_ask_async_cb;
        w.ctx = g_ask_async_ctx;
        w.status_json = build_ask_status_json_locked(g_ask_async_req_id);
        g_ask_async_cb = nullptr;
        g_ask_async_ctx = nullptr;
        g_ask_async_req_id[0] = '\0';
    }
    return w;
}

static void dispatch_detached_ask_waiter(const DetachedAskWaiter &w) {
    if (w.cb == nullptr) {
        if (w.status_json != nullptr) {
            cJSON_Delete(w.status_json);
        }
        return;
    }
    WorkItem item = {};
    item.kind = WorkKind::ASK_ASYNC_COMPLETE;
    item.ask_cb = w.cb;
    item.ask_ctx = w.ctx;
    item.ask_json = w.status_json;
    enqueue_work_item(item);
}

static void ask_wait_timer_cb(void *arg) {
    (void)arg;
    lock_state();
    DetachedAskWaiter w = detach_ask_waiter_locked();
    unlock_state();
    dispatch_detached_ask_waiter(w);
}

#ifndef CONFIG_SCREENLESS
// Caller MUST hold lv_port_sem_take()! Returns any cancelled ask snapshot & async HTTP waiter.
static void destroy_overlay_locked(
    DetachedAskWaiter *out_waiter = nullptr,
    TouchAskState *out_cancelled_snap = nullptr,
    bool *out_was_cancelled = nullptr) {
    if (out_was_cancelled != nullptr) *out_was_cancelled = false;

    if (g_pair_countdown_timer) { lv_timer_del(g_pair_countdown_timer); g_pair_countdown_timer = nullptr; }
    g_pair_countdown_label = nullptr;
    if (g_overlay_timer != nullptr) {
        lv_timer_del(g_overlay_timer);
        g_overlay_timer = nullptr;
    }
    if (g_overlay_root != nullptr) {
        lv_obj_del(g_overlay_root);
        g_overlay_root = nullptr;
    }

    DetachedAskWaiter local_waiter = {nullptr, nullptr, nullptr};
    TouchAskState cancelled_snap = {};
    bool cancelled = false;

    lock_state();
    g_status.overlay_active = false;
    g_status.active_ask_request_id[0] = '\0';
    if (strcmp(g_ask_state.status, "pending") == 0) {
        snprintf(g_ask_state.status, sizeof(g_ask_state.status), "cancelled");
        g_ask_state.answered_at = (int64_t)time(NULL);
        cancelled_snap = g_ask_state;
        cancelled = true;
        if (g_ask_events) {
            xEventGroupSetBits(g_ask_events, ASK_DONE_BIT);
        }
        local_waiter = detach_ask_waiter_locked();
    }
    unlock_state();

    if (out_waiter != nullptr) {
        *out_waiter = local_waiter;
    } else {
        dispatch_detached_ask_waiter(local_waiter);
    }
    if (cancelled) {
        if (out_was_cancelled != nullptr && out_cancelled_snap != nullptr) {
            *out_was_cancelled = true;
            *out_cancelled_snap = cancelled_snap;
        } else {
            notify_touch_answer_async(cancelled_snap);
        }
    }
}

static void destroy_toast_locked() {
    if (g_toast_timer != nullptr) {
        lv_timer_del(g_toast_timer);
        g_toast_timer = nullptr;
    }
    if (g_toast_root != nullptr) {
        lv_obj_del(g_toast_root);
        g_toast_root = nullptr;
    }
}

static void overlay_ttl_timer_cb(lv_timer_t *t) {
    bool was_ask = (t != nullptr && t->user_data != nullptr);
    TouchAskState snap = {};
    bool notify_timeout = false;
    DetachedAskWaiter w = {nullptr, nullptr, nullptr};

    if (was_ask) {
        lock_state();
        if (strcmp(g_ask_state.status, "pending") == 0) {
            snprintf(g_ask_state.status, sizeof(g_ask_state.status), "timeout");
            g_ask_state.answered_at = (int64_t)time(NULL);
            snap = g_ask_state;
            notify_timeout = true;
            if (g_ask_events) {
                xEventGroupSetBits(g_ask_events, ASK_DONE_BIT);
            }
            w = detach_ask_waiter_locked();
        }
        unlock_state();
    }

    g_overlay_timer = nullptr; // LVGL one-shot or manually deleted below
    if (t != nullptr) {
        lv_timer_del(t);
    }
    destroy_overlay_locked();

    dispatch_detached_ask_waiter(w);
    if (notify_timeout) {
        notify_touch_answer_async(snap);
    }
}

static void toast_ttl_timer_cb(lv_timer_t *t) {
    g_toast_timer = nullptr;
    if (t != nullptr) {
        lv_timer_del(t);
    }
    destroy_toast_locked();
}

static void overlay_dismiss_btn_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    enqueue_buzzer(30, 1, 40);
    destroy_overlay_locked();
}

static void show_toast_banner(const char *text, uint32_t accent_rgb = 0x00D5FF, uint32_t ttl_ms = 4000) {
    if (text == nullptr || text[0] == '\0') return;
    Backlight::turn_screen_on(BACKLIGHT_WAKE_PROGRAMMATIC);
    lv_port_sem_take();
    destroy_toast_locked();

    lv_obj_t *top = lv_layer_top();
    g_toast_root = lv_obj_create(top);
    lv_obj_set_size(g_toast_root, 440, LV_SIZE_CONTENT);
    lv_obj_align(g_toast_root, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_set_style_bg_color(g_toast_root, lv_color_hex(0x131A24), 0);
    lv_obj_set_style_bg_opa(g_toast_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(g_toast_root, lv_color_hex(accent_rgb), 0);
    lv_obj_set_style_border_width(g_toast_root, 1, 0);
    lv_obj_set_style_radius(g_toast_root, 12, 0);
    lv_obj_set_style_pad_all(g_toast_root, 12, 0);
    lv_obj_clear_flag(g_toast_root, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(g_toast_root);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, 412);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xE6EDF3), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl, text);

    g_toast_timer = lv_timer_create(toast_ttl_timer_cb, ttl_ms, nullptr);
    lv_port_sem_give();
}

static bool ensure_canvas_buffer_allocated() {
    if (g_canvas_rgb565 != nullptr) return true;
    size_t bytes = (size_t)LCD_WIDTH * (size_t)LCD_HEIGHT * sizeof(uint16_t);
    g_canvas_rgb565 = static_cast<uint16_t *>(
        heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (g_canvas_rgb565 == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate 460.8 KB PSRAM canvas buffer");
        return false;
    }
    memset(g_canvas_rgb565, 0, bytes);
    memset(&g_canvas_dsc, 0, sizeof(g_canvas_dsc));
    g_canvas_dsc.header.always_zero = 0;
    g_canvas_dsc.header.w = LCD_WIDTH;
    g_canvas_dsc.header.h = LCD_HEIGHT;
    g_canvas_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    g_canvas_dsc.data_size = bytes;
    g_canvas_dsc.data = reinterpret_cast<const uint8_t *>(g_canvas_rgb565);
    return true;
}

// TinyJPEG (ESP32-S3 ROM tjpgd) decoder context
struct JpegDecodeCtx {
    const uint8_t *src;
    size_t len;
    size_t pos;
    uint16_t *dst;
    int dst_w;
    int dst_h;
    int offset_x;
    int offset_y;
};

static UINT tjpgd_input_cb(JDEC *jd, BYTE *buff, UINT ndata) {
    JpegDecodeCtx *ctx = static_cast<JpegDecodeCtx *>(jd->device);
    if (ctx->pos >= ctx->len) return 0;
    size_t rem = ctx->len - ctx->pos;
    UINT to_read = (ndata < rem) ? ndata : (UINT)rem;
    if (buff != nullptr) {
        memcpy(buff, ctx->src + ctx->pos, to_read);
    }
    ctx->pos += to_read;
    return to_read;
}

static UINT tjpgd_output_cb(JDEC *jd, void *bitmap, JRECT *rect) {
    JpegDecodeCtx *ctx = static_cast<JpegDecodeCtx *>(jd->device);
    const uint8_t *rgb = static_cast<const uint8_t *>(bitmap);
    int rw = (int)rect->right - (int)rect->left + 1;
    int rh = (int)rect->bottom - (int)rect->top + 1;

    for (int ry = 0; ry < rh; ++ry) {
        int dy = ctx->offset_y + (int)rect->top + ry;
        if (dy < 0 || dy >= ctx->dst_h) continue;
        uint16_t *row_ptr = ctx->dst + dy * ctx->dst_w;
        for (int rx = 0; rx < rw; ++rx) {
            int dx = ctx->offset_x + (int)rect->left + rx;
            if (dx < 0 || dx >= ctx->dst_w) continue;
            const uint8_t *px = rgb + (ry * rw + rx) * 3;
            uint16_t r5 = (px[0] >> 3) & 0x1F;
            uint16_t g6 = (px[1] >> 2) & 0x3F;
            uint16_t b5 = (px[2] >> 3) & 0x1F;
            uint16_t rgb565 = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
#if LV_COLOR_16_SWAP
            rgb565 = (uint16_t)((rgb565 >> 8) | (rgb565 << 8));
#endif
            row_ptr[dx] = rgb565;
        }
    }
    return 1;
}
#endif // !CONFIG_SCREENLESS

struct HttpDownloadState {
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t max_bytes;
    bool overflow;
};

static esp_err_t http_download_event_cb(esp_http_client_event_t *evt) {
    HttpDownloadState *st = static_cast<HttpDownloadState *>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_DATA && st != nullptr && evt->data_len > 0) {
        if (st->len + (size_t)evt->data_len > st->max_bytes) {
            st->overflow = true;
            return ESP_FAIL;
        }
        if (st->len + (size_t)evt->data_len > st->cap) {
            size_t new_cap = st->cap ? st->cap * 2 : 16384;
            while (new_cap < st->len + (size_t)evt->data_len) {
                new_cap *= 2;
            }
            if (new_cap > st->max_bytes + 1) {
                new_cap = st->max_bytes + 1;
            }
            uint8_t *nb = static_cast<uint8_t *>(
                heap_caps_realloc(st->buf, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (nb == nullptr) {
                nb = static_cast<uint8_t *>(realloc(st->buf, new_cap));
            }
            if (nb == nullptr) {
                st->overflow = true;
                return ESP_ERR_NO_MEM;
            }
            st->buf = nb;
            st->cap = new_cap;
        }
        memcpy(st->buf + st->len, evt->data, evt->data_len);
        st->len += (size_t)evt->data_len;
    }
    return ESP_OK;
}

static esp_err_t download_url_to_psram(
    const char *url,
    size_t max_bytes,
    bool allow_redirects,
    uint8_t **out_buf,
    size_t *out_len,
    int *out_status_code, const char *tls_host = nullptr) {
    if (url == nullptr || out_buf == nullptr || out_len == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_buf = nullptr;
    *out_len = 0;

    HttpDownloadState st = {
        .buf = nullptr,
        .len = 0,
        .cap = 0,
        .max_bytes = max_bytes,
        .overflow = false,
    };

    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 8000;
    cfg.event_handler = http_download_event_cb;
    cfg.user_data = &st;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.common_name = tls_host;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.disable_auto_redirect = !allow_redirects;
    cfg.max_redirection_count = allow_redirects ? 3 : 0;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return ESP_FAIL;
    }

    if (tls_host) esp_http_client_set_header(client, "Host", tls_host);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (out_status_code) *out_status_code = status;
    if (err != ESP_OK || st.overflow || status < 200 || status >= 300 || st.buf == nullptr) {
        if (st.buf) free(st.buf);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }

    *out_buf = st.buf;
    *out_len = st.len;
    return ESP_OK;
}

cJSON *action_display_draw_image_bytes(
    const uint8_t *jpeg_buf,
    size_t jpeg_len,
    int row_offset,
    int ttl_s,
    const char *title) {
    cJSON *res = cJSON_CreateObject();
#ifdef CONFIG_SCREENLESS
    (void)jpeg_buf; (void)jpeg_len; (void)row_offset; (void)ttl_s; (void)title;
    cJSON_AddBoolToObject(res, "ok", false);
    cJSON_AddStringToObject(res, "error", "screenless_build");
    return res;
#else
    if (jpeg_buf == nullptr || jpeg_len < 16) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "invalid_jpeg_payload");
        return res;
    }
    if (!ensure_canvas_buffer_allocated()) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "psram_alloc_failed");
        return res;
    }

    void *workbuf = heap_caps_malloc(TJPGD_WORKBUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (workbuf == nullptr) {
        workbuf = malloc(TJPGD_WORKBUF_SIZE);
    }
    if (workbuf == nullptr) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "tjpgd_workbuf_oom");
        return res;
    }

    JDEC jdec = {};
    JpegDecodeCtx ctx = {
        .src = jpeg_buf,
        .len = jpeg_len,
        .pos = 0,
        .dst = g_canvas_rgb565,
        .dst_w = LCD_WIDTH,
        .dst_h = LCD_HEIGHT,
        .offset_x = 0,
        .offset_y = row_offset,
    };

    JRESULT jres = jd_prepare(&jdec, tjpgd_input_cb, workbuf, TJPGD_WORKBUF_SIZE, &ctx);
    if (jres != JDR_OK) {
        free(workbuf);
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "jpeg_prepare_failed");
        cJSON_AddNumberToObject(res, "jresult", (int)jres);
        return res;
    }

    BYTE scale = 0;
    int scaled_w = jdec.width;
    int scaled_h = jdec.height;
    while (scale < 3 && (scaled_w > LCD_WIDTH * 2 || scaled_h > LCD_HEIGHT * 2)) {
        scale++;
        scaled_w >>= 1;
        scaled_h >>= 1;
    }

    if (row_offset == 0) {
        ctx.offset_x = (scaled_w < LCD_WIDTH) ? ((LCD_WIDTH - scaled_w) / 2) : 0;
        ctx.offset_y = (scaled_h < LCD_HEIGHT) ? ((LCD_HEIGHT - scaled_h) / 2) : 0;
    }

    Backlight::turn_screen_on(BACKLIGHT_WAKE_PROGRAMMATIC);
    lv_port_sem_take();
    if (g_pair_approval_active.load()) {
        lv_port_sem_give();
        free(workbuf);
        cJSON_Delete(res);
        return busy_payload();
    }

    if (row_offset <= 0) {
        memset(g_canvas_rgb565, 0, (size_t)LCD_WIDTH * (size_t)LCD_HEIGHT * sizeof(uint16_t));
    }

    jres = jd_decomp(&jdec, tjpgd_output_cb, scale);
    free(workbuf);

    if (jres != JDR_OK) {
        lv_port_sem_give();
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "jpeg_decomp_failed");
        cJSON_AddNumberToObject(res, "jresult", (int)jres);
        return res;
    }

    DetachedAskWaiter detached_waiter = {nullptr, nullptr, nullptr};
    TouchAskState cancelled_snap = {};
    bool was_cancelled = false;
    destroy_overlay_locked(&detached_waiter, &cancelled_snap, &was_cancelled);

    lv_obj_t *top = lv_layer_top();
    g_overlay_root = lv_obj_create(top);
    lv_obj_set_size(g_overlay_root, LCD_WIDTH, LCD_HEIGHT);
    lv_obj_center(g_overlay_root);
    lv_obj_set_style_bg_color(g_overlay_root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_overlay_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_overlay_root, 0, 0);
    lv_obj_set_style_radius(g_overlay_root, 0, 0);
    lv_obj_set_style_pad_all(g_overlay_root, 0, 0);
    lv_obj_clear_flag(g_overlay_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_overlay_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_overlay_root, overlay_dismiss_btn_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *img = lv_img_create(g_overlay_root);
    lv_img_set_src(img, &g_canvas_dsc);
    lv_obj_center(img);

    if (title != nullptr && title[0] != '\0') {
        lv_obj_t *bar = lv_obj_create(g_overlay_root);
        lv_obj_set_size(bar, 456, LV_SIZE_CONTENT);
        lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -12);
        lv_obj_set_style_bg_color(bar, lv_color_hex(0x0F172A), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_80, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_radius(bar, 12, 0);
        lv_obj_set_style_pad_all(bar, 10, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *lbl = lv_label_create(bar);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, 430);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xF8FAFC), 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(lbl, title);
    }

    // Close pill in top-right corner
    lv_obj_t *close_btn = lv_btn_create(g_overlay_root);
    lv_obj_set_size(close_btn, 44, 44);
    lv_obj_align(close_btn, LV_ALIGN_TOP_RIGHT, -12, 12);
    lv_obj_set_style_bg_color(close_btn, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(close_btn, LV_OPA_80, 0);
    lv_obj_set_style_radius(close_btn, 22, 0);
    lv_obj_add_event_cb(close_btn, overlay_dismiss_btn_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, LV_SYMBOL_CLOSE);
    lv_obj_center(close_lbl);

    lock_state();
    g_status.overlay_active = true;
    unlock_state();

    if (ttl_s > 0) {
        if (ttl_s > 3600) ttl_s = 3600;
        g_overlay_timer = lv_timer_create(overlay_ttl_timer_cb, (uint32_t)ttl_s * 1000U, nullptr);
    }

    lv_port_sem_give();

    dispatch_detached_ask_waiter(detached_waiter);
    if (was_cancelled) {
        notify_touch_answer_async(cancelled_snap);
    }

    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddNumberToObject(res, "width", jdec.width);
    cJSON_AddNumberToObject(res, "height", jdec.height);
    cJSON_AddNumberToObject(res, "scale_div", 1 << scale);
    cJSON_AddNumberToObject(res, "ttl_s", ttl_s);
    return res;
#endif
}

static bool is_url_in_local_subnet(const char *url, bool *out_resolved_non_public = nullptr);

static bool cloud_image_target(const char *url, char *pinned, size_t cap, char *host, size_t host_cap) {
    if (!url || strncmp(url, "https://", 8) || strlen(url) > 512) return false;
    const char *authority = url + 8;
    size_t n = strcspn(authority, "/?#");
    if (!n || n >= host_cap) return false;
    memcpy(host, authority, n); host[n] = '\0';
    // Reject userinfo, IP-v6 literals and custom ports; resolve only IPv4 and pin it.
    if (strpbrk(host, "@:[]") || strchr(host, 92) || strpbrk(url, "\r\n\t ")) return false;
    addrinfo hints = {}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    addrinfo *addresses = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &addresses) || !addresses) return false;
    esp_netif_ip_info_t local = {};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta) esp_netif_get_ip_info(sta, &local);
    bool safe = true;
    for (addrinfo *a = addresses; a; a = a->ai_next) {
        uint32_t be = ((sockaddr_in *)a->ai_addr)->sin_addr.s_addr, ip = ntohl(be);
        if ((ip >> 24) == 0 || (ip >> 24) == 10 || (ip >> 24) == 127 ||
            (ip & 0xfff00000U) == 0xac100000U || (ip & 0xffff0000U) == 0xc0a80000U ||
            (ip & 0xffff0000U) == 0xa9fe0000U || (ip & 0xffc00000U) == 0x64400000U || ip >= 0xe0000000U ||
            (local.netmask.addr && (be & local.netmask.addr) == (local.ip.addr & local.netmask.addr))) safe = false;
    }
    char ip[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &((sockaddr_in *)addresses->ai_addr)->sin_addr, ip, sizeof(ip));
    if (safe) snprintf(pinned, cap, "https://%s%s%s", ip, authority[n] == '/' ? "" : "/", authority + n);
    freeaddrinfo(addresses);
    return safe;
}

static cJSON *action_display_draw_image_impl(const cJSON *params, bool cloud) {
    if (!cJSON_IsObject(params)) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "missing_params");
        return err;
    }

    int row_offset = 0;
    int ttl_s = 60;
    const char *title = nullptr;

    const cJSON *j_row = cJSON_GetObjectItemCaseSensitive(params, "row_offset");
    if (cJSON_IsNumber(j_row)) row_offset = (int)j_row->valuedouble;
    const cJSON *j_ttl = cJSON_GetObjectItemCaseSensitive(params, "ttl_s");
    if (!cJSON_IsNumber(j_ttl)) j_ttl = cJSON_GetObjectItemCaseSensitive(params, "duration_sec");
    if (cJSON_IsNumber(j_ttl)) ttl_s = (int)j_ttl->valuedouble;
    const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(params, "title");
    if (cJSON_IsString(j_title)) title = j_title->valuestring;

    const cJSON *j_buz = cJSON_GetObjectItemCaseSensitive(params, "buzzer");
    if (cJSON_IsString(j_buz) && j_buz->valuestring) {
        uint32_t b_dur = 0, b_cnt = 0, b_gap = 60;
        if (apply_buzzer_pattern_name(j_buz->valuestring, &b_dur, &b_cnt, &b_gap) && b_dur > 0) {
            enqueue_buzzer(b_dur, b_cnt, b_gap);
        }
    }

    const cJSON *j_url = cJSON_GetObjectItemCaseSensitive(params, "url");
    if (!cJSON_IsString(j_url)) j_url = cJSON_GetObjectItemCaseSensitive(params, "image_url");
    if (cJSON_IsString(j_url) && j_url->valuestring != nullptr && j_url->valuestring[0] != '\0') {
        char pinned[560] = {}, tls_host[128] = {};
        if (cloud && !cloud_image_target(j_url->valuestring, pinned, sizeof(pinned), tls_host, sizeof(tls_host))) {
            cJSON *err = cJSON_CreateObject();
            cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "cloud_image_url_forbidden");
            return err;
        }
        bool resolved_non_public = false;
        bool in_local_subnet = !cloud && is_url_in_local_subnet(j_url->valuestring, &resolved_non_public);
        if (resolved_non_public && !in_local_subnet) {
            cJSON *err = cJSON_CreateObject();
            cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "url_private_ip_restricted_to_local_subnet");
            return err;
        }
        uint8_t *jpeg_buf = nullptr;
        size_t jpeg_len = 0;
        int status_code = 0;
        bool allow_redirects = !cloud && !resolved_non_public;
        esp_err_t dl_err = download_url_to_psram(
            cloud ? pinned : j_url->valuestring, MAX_HTTP_IMAGE_BYTES, allow_redirects, &jpeg_buf, &jpeg_len, &status_code, cloud ? tls_host : nullptr);
        if (dl_err != ESP_OK || jpeg_buf == nullptr) {
            cJSON *err = cJSON_CreateObject();
            cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "image_url_download_failed");
            cJSON_AddNumberToObject(err, "http_status", status_code);
            return err;
        }
        cJSON *res = action_display_draw_image_bytes(jpeg_buf, jpeg_len, row_offset, ttl_s, title);
        free(jpeg_buf);
        return res;
    }

    const cJSON *j_b64 = cJSON_GetObjectItemCaseSensitive(params, "jpeg_b64");
    if (!cJSON_IsString(j_b64)) {
        j_b64 = cJSON_GetObjectItemCaseSensitive(params, "image_base64");
    }
    if (!cJSON_IsString(j_b64)) {
        j_b64 = cJSON_GetObjectItemCaseSensitive(params, "data_b64");
    }
    if (cJSON_IsString(j_b64) && j_b64->valuestring != nullptr) {
        const char *b64_str = j_b64->valuestring;
        const char *comma = strchr(b64_str, ',');
        if (comma != nullptr && strncmp(b64_str, "data:", 5) == 0) {
            b64_str = comma + 1;
        }
        size_t slen = strlen(b64_str);
        size_t max_out = (slen * 3) / 4 + 8;
        if (max_out > MAX_HTTP_IMAGE_BYTES) {
            cJSON *err = cJSON_CreateObject();
            cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "jpeg_b64_too_large");
            return err;
        }
        uint8_t *decoded = static_cast<uint8_t *>(
            heap_caps_malloc(max_out, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (decoded == nullptr) {
            decoded = static_cast<uint8_t *>(malloc(max_out));
        }
        if (decoded == nullptr) {
            cJSON *err = cJSON_CreateObject();
            cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "oom");
            return err;
        }
        size_t olen = 0;
        int rc = mbedtls_base64_decode(decoded, max_out, &olen,
                                       reinterpret_cast<const unsigned char *>(b64_str), slen);
        if (rc != 0 || olen < 16) {
            free(decoded);
            cJSON *err = cJSON_CreateObject();
            cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "invalid_base64");
            return err;
        }
        cJSON *res = action_display_draw_image_bytes(decoded, olen, row_offset, ttl_s, title);
        free(decoded);
        return res;
    }

    cJSON *err = cJSON_CreateObject();
    cJSON_AddBoolToObject(err, "ok", false);
    cJSON_AddStringToObject(err, "error", "provide_url_or_jpeg_b64");
    return err;
}

cJSON *action_display_draw_image(const cJSON *params) {
    return action_display_draw_image_impl(params, false);
}

cJSON *action_display_show_card(const cJSON *params) {
    cJSON *res = cJSON_CreateObject();
#ifdef CONFIG_SCREENLESS
    (void)params;
    cJSON_AddBoolToObject(res, "ok", false);
    cJSON_AddStringToObject(res, "error", "screenless_build");
    return res;
#else
    if (!cJSON_IsObject(params)) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "missing_params");
        return res;
    }

    const char *title = "AI Assistant";
    const char *subtitle = "";
    const char *body = "";
    const char *footer = "";
    const char *badge = "OPENCLAW";
    uint32_t accent = 0x00D5FF;
    uint32_t pill_bg = 0x0A2F3C;
    uint32_t pill_border = 0x0B6F86;
    int ttl_s = 30;
    uint32_t beep_ms = 0;
    uint32_t beep_count = 1;
    uint32_t beep_gap_ms = 80;

    const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(params, "title");
    if (cJSON_IsString(j_title) && j_title->valuestring) title = j_title->valuestring;
    const cJSON *j_sub = cJSON_GetObjectItemCaseSensitive(params, "subtitle");
    if (cJSON_IsString(j_sub) && j_sub->valuestring) subtitle = j_sub->valuestring;
    const cJSON *j_body = cJSON_GetObjectItemCaseSensitive(params, "body");
    if (!cJSON_IsString(j_body)) j_body = cJSON_GetObjectItemCaseSensitive(params, "message");
    if (cJSON_IsString(j_body) && j_body->valuestring) body = j_body->valuestring;
    const cJSON *j_foot = cJSON_GetObjectItemCaseSensitive(params, "footer");
    if (cJSON_IsString(j_foot) && j_foot->valuestring) footer = j_foot->valuestring;
    const cJSON *j_badge = cJSON_GetObjectItemCaseSensitive(params, "badge");
    if (cJSON_IsString(j_badge) && j_badge->valuestring && j_badge->valuestring[0] != '\0') {
        badge = j_badge->valuestring;
    }

    const cJSON *j_lvl = cJSON_GetObjectItemCaseSensitive(params, "level");
    if (cJSON_IsString(j_lvl) && j_lvl->valuestring) {
        const char *lv_s = j_lvl->valuestring;
        if (strcasecmp(lv_s, "warn") == 0 || strcasecmp(lv_s, "warning") == 0) {
            accent = 0xFFB74D;
            pill_bg = 0x3A2F22;
            pill_border = 0x7A5A30;
        } else if (strcasecmp(lv_s, "err") == 0 || strcasecmp(lv_s, "error") == 0 ||
                   strcasecmp(lv_s, "critical") == 0 || strcasecmp(lv_s, "danger") == 0) {
            accent = 0xFF5252;
            pill_bg = 0x3A1F25;
            pill_border = 0x7A3038;
        } else if (strcasecmp(lv_s, "ok") == 0 || strcasecmp(lv_s, "success") == 0) {
            accent = 0x00F5A0;
            pill_bg = 0x0D3A31;
            pill_border = 0x0B7A58;
        } else {
            accent = accent_from_level(lv_s, accent);
        }
    }
    const cJSON *j_acc = cJSON_GetObjectItemCaseSensitive(params, "accent");
    if (!cJSON_IsString(j_acc)) j_acc = cJSON_GetObjectItemCaseSensitive(params, "accent_color");
    if (cJSON_IsString(j_acc) && j_acc->valuestring) {
        accent = parse_hex_color(j_acc->valuestring, accent);
        pill_border = accent;
    }

    const cJSON *j_ttl = cJSON_GetObjectItemCaseSensitive(params, "ttl_s");
    if (!cJSON_IsNumber(j_ttl)) j_ttl = cJSON_GetObjectItemCaseSensitive(params, "duration_sec");
    if (cJSON_IsNumber(j_ttl)) ttl_s = (int)j_ttl->valuedouble;

    const cJSON *j_beep = cJSON_GetObjectItemCaseSensitive(params, "beep");
    if (!j_beep) j_beep = cJSON_GetObjectItemCaseSensitive(params, "buzzer");
    if (cJSON_IsBool(j_beep)) {
        if (cJSON_IsTrue(j_beep)) {
            beep_ms = 90;
            beep_count = 2;
            beep_gap_ms = 60;
        }
    } else if (cJSON_IsString(j_beep) && j_beep->valuestring) {
        if (!apply_buzzer_pattern_name(j_beep->valuestring, &beep_ms, &beep_count, &beep_gap_ms)) {
            beep_ms = 90;
            beep_count = 1;
            beep_gap_ms = 60;
        }
    } else if (cJSON_IsNumber(j_beep)) {
        beep_ms = (uint32_t)j_beep->valuedouble;
    }

    const cJSON *j_beep_ms = cJSON_GetObjectItemCaseSensitive(params, "beep_ms");
    if (cJSON_IsNumber(j_beep_ms)) {
        beep_ms = (uint32_t)j_beep_ms->valuedouble;
    }

    Backlight::turn_screen_on(BACKLIGHT_WAKE_PROGRAMMATIC);
    lv_port_sem_take();
    if (g_pair_approval_active.load()) {
        lv_port_sem_give();
        cJSON_Delete(res);
        return busy_payload();
    }

    DetachedAskWaiter detached_waiter = {nullptr, nullptr, nullptr};
    TouchAskState cancelled_snap = {};
    bool was_cancelled = false;
    destroy_overlay_locked(&detached_waiter, &cancelled_snap, &was_cancelled);

    lv_obj_t *top = lv_layer_top();
    g_overlay_root = lv_obj_create(top);
    lv_obj_remove_style_all(g_overlay_root);
    lv_obj_set_size(g_overlay_root, LCD_WIDTH, LCD_HEIGHT);
    lv_obj_center(g_overlay_root);
    lv_obj_set_style_bg_color(g_overlay_root, lv_color_hex(0x05080E), 0);
    lv_obj_set_style_bg_opa(g_overlay_root, LV_OPA_80, 0);
    lv_obj_clear_flag(g_overlay_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_overlay_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_overlay_root, overlay_dismiss_btn_cb, LV_EVENT_CLICKED, nullptr);

    // Modal card (432x304 centered over live screen)
    lv_obj_t *card = lv_obj_create(g_overlay_root);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 432, 304);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 92);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x131A24), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(pill_border), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_clip_corner(card, true, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);

    // 3px top accent bar
    lv_obj_t *accent_bar = lv_obj_create(card);
    lv_obj_remove_style_all(accent_bar);
    lv_obj_set_size(accent_bar, 432, 3);
    lv_obj_align(accent_bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(accent_bar, lv_color_hex(accent), 0);
    lv_obj_set_style_bg_opa(accent_bar, LV_OPA_COVER, 0);
    lv_obj_clear_flag(accent_bar, LV_OBJ_FLAG_CLICKABLE);

    // Pill badge (OPENCLAW)
    lv_obj_t *pill = lv_obj_create(card);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 22);
    lv_obj_align(pill, LV_ALIGN_TOP_LEFT, 22, 22);
    lv_obj_set_style_bg_color(pill, lv_color_hex(pill_bg), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(pill_border), 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, 11, 0);
    lv_obj_set_style_pad_left(pill, 10, 0);
    lv_obj_set_style_pad_right(pill, 10, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl_badge = lv_label_create(pill);
    lv_label_set_text(lbl_badge, badge);
    lv_obj_set_style_text_font(lbl_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl_badge, lv_color_hex(accent), 0);
    lv_obj_set_style_text_letter_space(lbl_badge, 1, 0);
    lv_obj_center(lbl_badge);

    lv_obj_t *lbl_title = lv_label_create(card);
    lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl_title, 388);
    lv_obj_align(lbl_title, LV_ALIGN_TOP_LEFT, 22, 56);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(0xE6EDF3), 0);
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_24, 0);
    lv_label_set_text(lbl_title, title);

    int div_y = 96;
    if (subtitle[0] != '\0') {
        lv_obj_t *lbl_sub = lv_label_create(card);
        lv_label_set_long_mode(lbl_sub, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl_sub, 388);
        lv_obj_align(lbl_sub, LV_ALIGN_TOP_LEFT, 22, 90);
        lv_obj_set_style_text_color(lbl_sub, lv_color_hex(0x8C9CB2), 0);
        lv_obj_set_style_text_font(lbl_sub, &lv_font_montserrat_14, 0);
        lv_label_set_text(lbl_sub, subtitle);
        div_y = 116;
    }

    lv_obj_t *divider = lv_obj_create(card);
    lv_obj_remove_style_all(divider);
    lv_obj_set_size(divider, 388, 1);
    lv_obj_align(divider, LV_ALIGN_TOP_LEFT, 22, div_y);
    lv_obj_set_style_bg_color(divider, lv_color_hex(0x1C2733), 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
    lv_obj_clear_flag(divider, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl_body = lv_label_create(card);
    lv_label_set_long_mode(lbl_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_body, 388);
    lv_obj_align(lbl_body, LV_ALIGN_TOP_LEFT, 22, div_y + 14);
    lv_obj_set_style_text_color(lbl_body, lv_color_hex(0xE6EDF3), 0);
    lv_obj_set_style_text_font(lbl_body, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_line_space(lbl_body, 4, 0);
    lv_label_set_recolor(lbl_body, true);
    lv_label_set_text(lbl_body, body);

    if (footer[0] != '\0') {
        lv_obj_t *lbl_foot = lv_label_create(card);
        lv_label_set_long_mode(lbl_foot, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl_foot, 250);
        lv_obj_align(lbl_foot, LV_ALIGN_BOTTOM_LEFT, 22, -32);
        lv_obj_set_style_text_color(lbl_foot, lv_color_hex(0x5B6B80), 0);
        lv_obj_set_style_text_font(lbl_foot, &lv_font_montserrat_12, 0);
        lv_label_set_text(lbl_foot, footer);
        lv_obj_clear_flag(lbl_foot, LV_OBJ_FLAG_CLICKABLE);
    }

    // Solid cyan primary Dismiss button with dark text
    lv_obj_t *btn_dismiss = lv_btn_create(card);
    lv_obj_remove_style_all(btn_dismiss);
    lv_obj_set_size(btn_dismiss, 118, 44);
    lv_obj_align(btn_dismiss, LV_ALIGN_BOTTOM_RIGHT, -20, -22);
    lv_obj_set_style_bg_color(btn_dismiss, lv_color_hex(0x00D5FF), 0);
    lv_obj_set_style_bg_color(btn_dismiss, lv_color_hex(0x0B6F86), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn_dismiss, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn_dismiss, 10, 0);
    lv_obj_add_event_cb(btn_dismiss, overlay_dismiss_btn_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *lbl_dismiss = lv_label_create(btn_dismiss);
    lv_label_set_text(lbl_dismiss, "Dismiss");
    lv_obj_set_style_text_font(lbl_dismiss, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl_dismiss, lv_color_hex(0x0B0F19), 0);
    lv_obj_center(lbl_dismiss);

    lock_state();
    g_status.overlay_active = true;
    unlock_state();

    if (ttl_s > 0) {
        if (ttl_s > 3600) ttl_s = 3600;
        g_overlay_timer = lv_timer_create(overlay_ttl_timer_cb, (uint32_t)ttl_s * 1000U, nullptr);
    }

    lv_port_sem_give();

    dispatch_detached_ask_waiter(detached_waiter);
    if (was_cancelled) {
        notify_touch_answer_async(cancelled_snap);
    }

    if (beep_ms > 0) {
        enqueue_buzzer(beep_ms, beep_count, beep_gap_ms);
    }

    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddNumberToObject(res, "ttl_s", ttl_s);
    return res;
#endif
}

#ifndef CONFIG_SCREENLESS
static void ask_option_btn_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    TouchAskState snap = {};
    bool answered = false;
    DetachedAskWaiter w = {nullptr, nullptr, nullptr};

    lock_state();
    if (strcmp(g_ask_state.status, "pending") == 0 &&
        idx >= 0 && idx < g_ask_state.option_count) {
        snprintf(g_ask_state.status, sizeof(g_ask_state.status), "answered");
        snprintf(g_ask_state.selected, sizeof(g_ask_state.selected), "%s", g_ask_state.options[idx]);
        g_ask_state.answered_at = (int64_t)time(NULL);
        snap = g_ask_state;
        answered = true;
        if (g_ask_events) {
            xEventGroupSetBits(g_ask_events, ASK_DONE_BIT);
        }
        w = detach_ask_waiter_locked();
    }
    unlock_state();

    enqueue_buzzer(50, 1, 40);
    destroy_overlay_locked();

    dispatch_detached_ask_waiter(w);
    if (answered) {
        notify_touch_answer_async(snap);
    }
}
#endif

cJSON *action_display_ask_touch_async(
    const cJSON *params,
    uint32_t wait_ms,
    AskCompleteCb complete_cb,
    void *user_ctx,
    bool *out_async_started) {
    if (out_async_started != nullptr) {
        *out_async_started = false;
    }

    cJSON *res = cJSON_CreateObject();
#ifdef CONFIG_SCREENLESS
    (void)params; (void)wait_ms; (void)complete_cb; (void)user_ctx;
    cJSON_AddBoolToObject(res, "ok", false);
    cJSON_AddStringToObject(res, "error", "screenless_build");
    return res;
#else
    if (!cJSON_IsObject(params)) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "missing_params");
        return res;
    }

    const char *title = "Question";
    const char *message = "Please choose an option:";
    uint32_t timeout_s = 60;
    uint32_t beep_ms = 120;
    uint32_t beep_count = 2;
    uint32_t beep_gap_ms = 80;

    const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(params, "title");
    if (cJSON_IsString(j_title) && j_title->valuestring) title = j_title->valuestring;
    const cJSON *j_msg = cJSON_GetObjectItemCaseSensitive(params, "message");
    if (!cJSON_IsString(j_msg)) j_msg = cJSON_GetObjectItemCaseSensitive(params, "question");
    if (!cJSON_IsString(j_msg)) j_msg = cJSON_GetObjectItemCaseSensitive(params, "prompt");
    if (!cJSON_IsString(j_msg)) j_msg = cJSON_GetObjectItemCaseSensitive(params, "body");
    if (cJSON_IsString(j_msg) && j_msg->valuestring) message = j_msg->valuestring;

    const cJSON *j_to = cJSON_GetObjectItemCaseSensitive(params, "timeout_s");
    if (!cJSON_IsNumber(j_to)) j_to = cJSON_GetObjectItemCaseSensitive(params, "timeout_sec");
    if (!cJSON_IsNumber(j_to)) j_to = cJSON_GetObjectItemCaseSensitive(params, "ttl_s");
    if (cJSON_IsNumber(j_to) && j_to->valuedouble > 0) {
        timeout_s = (uint32_t)j_to->valuedouble;
        if (timeout_s < 5) timeout_s = 5;
        if (timeout_s > 600) timeout_s = 600;
    }
    const cJSON *j_buz = cJSON_GetObjectItemCaseSensitive(params, "buzzer");
    if (!j_buz) j_buz = cJSON_GetObjectItemCaseSensitive(params, "beep");
    if (cJSON_IsString(j_buz) && j_buz->valuestring) {
        apply_buzzer_pattern_name(j_buz->valuestring, &beep_ms, &beep_count, &beep_gap_ms);
    }
    const cJSON *j_beep = cJSON_GetObjectItemCaseSensitive(params, "beep_ms");
    if (cJSON_IsNumber(j_beep)) {
        beep_ms = (uint32_t)j_beep->valuedouble;
        beep_count = (beep_ms > 0) ? 1 : 0;
    }

    char opts[4][48] = {};
    int opt_count = 0;
    const cJSON *j_opts = cJSON_GetObjectItemCaseSensitive(params, "options");
    if (cJSON_IsArray(j_opts)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, j_opts) {
            if (opt_count >= 4) break;
            if (cJSON_IsString(item) && item->valuestring && item->valuestring[0] != '\0') {
                snprintf(opts[opt_count], sizeof(opts[opt_count]), "%s", item->valuestring);
                opt_count++;
            }
        }
    }
    if (opt_count == 0) {
        snprintf(opts[0], sizeof(opts[0]), "Yes");
        snprintf(opts[1], sizeof(opts[1]), "No");
        opt_count = 2;
    }

    char sess_key[128] = {};
    const cJSON *j_sess = cJSON_GetObjectItemCaseSensitive(params, "session_key");
    if (!cJSON_IsString(j_sess)) j_sess = cJSON_GetObjectItemCaseSensitive(params, "sessionKey");
    if (cJSON_IsString(j_sess) && j_sess->valuestring && j_sess->valuestring[0] != '\0') {
        snprintf(sess_key, sizeof(sess_key), "%s", j_sess->valuestring);
    }

    char req_id[48] = {};
    const cJSON *j_req = cJSON_GetObjectItemCaseSensitive(params, "request_id");
    if (!cJSON_IsString(j_req)) j_req = cJSON_GetObjectItemCaseSensitive(params, "prompt_id");
    if (cJSON_IsString(j_req) && j_req->valuestring && j_req->valuestring[0] != '\0') {
        snprintf(req_id, sizeof(req_id), "%s", j_req->valuestring);
    } else {
        snprintf(req_id, sizeof(req_id), "ask-%" PRIu32, (uint32_t)(esp_timer_get_time() / 1000ULL));
    }

    Backlight::turn_screen_on(BACKLIGHT_WAKE_PROGRAMMATIC);
    lv_port_sem_take();
    if (g_pair_approval_active.load() && complete_cb != pair_approval_complete) {
        lv_port_sem_give();
        cJSON_Delete(res);
        return busy_payload();
    }

    // Cancel any existing overlay/pending prompt first and capture its waiter cleanly
    DetachedAskWaiter superseded_waiter = {nullptr, nullptr, nullptr};
    TouchAskState superseded_snap = {};
    bool superseded_cancelled = false;
    destroy_overlay_locked(&superseded_waiter, &superseded_snap, &superseded_cancelled);

    lock_state();
    // Also detach if any orphaned async waiter remained
    if (superseded_waiter.cb == nullptr && g_ask_async_cb != nullptr) {
        superseded_waiter = detach_ask_waiter_locked();
    }

    memset(&g_ask_state, 0, sizeof(g_ask_state));
    snprintf(g_ask_state.request_id, sizeof(g_ask_state.request_id), "%s", req_id);
    snprintf(g_ask_state.title, sizeof(g_ask_state.title), "%s", title);
    snprintf(g_ask_state.message, sizeof(g_ask_state.message), "%s", message);
    snprintf(g_ask_state.session_key, sizeof(g_ask_state.session_key), "%s", sess_key);
    g_ask_state.option_count = opt_count;
    for (int i = 0; i < opt_count; ++i) {
        snprintf(g_ask_state.options[i], sizeof(g_ask_state.options[i]), "%s", opts[i]);
    }
    snprintf(g_ask_state.status, sizeof(g_ask_state.status), "pending");
    g_ask_state.created_at = (int64_t)time(NULL);
    g_ask_state.timeout_s = timeout_s;
    snprintf(g_status.active_ask_request_id, sizeof(g_status.active_ask_request_id), "%s", req_id);
    g_status.overlay_active = true;
    if (g_ask_events) {
        xEventGroupClearBits(g_ask_events, ASK_DONE_BIT);
    }

    bool async_registered = false;
    if (complete_cb != nullptr && wait_ms > 0) {
        if (wait_ms > 60000) wait_ms = 60000;
        g_ask_async_cb = complete_cb;
        g_ask_async_ctx = user_ctx;
        snprintf(g_ask_async_req_id, sizeof(g_ask_async_req_id), "%s", req_id);
        if (g_ask_wait_timer != nullptr) {
            esp_timer_stop(g_ask_wait_timer);
            esp_timer_start_once(g_ask_wait_timer, (uint64_t)wait_ms * 1000ULL);
        }
        async_registered = true;
    }
    unlock_state();

    lv_obj_t *top = lv_layer_top();
    g_overlay_root = lv_obj_create(top);
    lv_obj_set_size(g_overlay_root, LCD_WIDTH, LCD_HEIGHT);
    lv_obj_center(g_overlay_root);
    lv_obj_set_style_bg_color(g_overlay_root, lv_color_hex(0x0B0F19), 0);
    lv_obj_set_style_bg_opa(g_overlay_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_overlay_root, 0, 0);
    lv_obj_set_style_radius(g_overlay_root, 0, 0);
    lv_obj_set_style_pad_all(g_overlay_root, 20, 0);
    lv_obj_clear_flag(g_overlay_root, LV_OBJ_FLAG_SCROLLABLE);

    // Header badge
    lv_obj_t *lbl_badge = lv_label_create(g_overlay_root);
    lv_obj_align(lbl_badge, LV_ALIGN_TOP_LEFT, 4, 4);
    lv_obj_set_style_text_color(lbl_badge, lv_color_hex(0x00D5FF), 0);
    lv_obj_set_style_text_font(lbl_badge, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(lbl_badge, 1, 0);
    lv_label_set_text(lbl_badge, "AI ACTION REQUIRED");

    // Title
    lv_obj_t *lbl_title = lv_label_create(g_overlay_root);
    lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_title, 432);
    lv_obj_align(lbl_title, LV_ALIGN_TOP_LEFT, 4, 32);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(0xE6EDF3), 0);
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_28, 0);
    lv_label_set_text(lbl_title, title);

    // Body container (compact when 4 options use a 2x2 grid)
    int body_h = (opt_count == 4) ? 186 : 226;
    int btn_area_h = (opt_count == 4) ? 136 : 96;

    lv_obj_t *msg_box = lv_obj_create(g_overlay_root);
    lv_obj_set_size(msg_box, 440, body_h);
    lv_obj_align(msg_box, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_bg_color(msg_box, lv_color_hex(0x131A24), 0);
    lv_obj_set_style_border_color(msg_box, lv_color_hex(0x243540), 0);
    lv_obj_set_style_border_width(msg_box, 1, 0);
    lv_obj_set_style_radius(msg_box, 12, 0);
    lv_obj_set_style_pad_all(msg_box, 18, 0);

    lv_obj_t *lbl_msg = lv_label_create(msg_box);
    lv_label_set_long_mode(lbl_msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_msg, 400);
    lv_obj_set_style_text_color(lbl_msg, lv_color_hex(0xE6EDF3), 0);
    lv_obj_set_style_text_font(lbl_msg, &lv_font_montserrat_20, 0);
    lv_label_set_text(lbl_msg, message);

    // Option buttons container
    lv_obj_t *btn_row = lv_obj_create(g_overlay_root);
    lv_obj_set_size(btn_row, 440, btn_area_h);
    lv_obj_align(btn_row, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_row, 0, 0);
    lv_obj_set_style_pad_all(btn_row, 0, 0);
    lv_obj_clear_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);

    static const uint32_t kBtnColors[4] = {0x00D5FF, 0x16242F, 0x0D3A31, 0x3A2F22};
    static const uint32_t kBtnTextColors[4] = {0x0B0F19, 0xE6EDF3, 0x00F5A0, 0xFFB74D};
    static const uint32_t kBtnBorders[4] = {0x00D5FF, 0x243540, 0x0B7A58, 0x7A5A30};
    if (opt_count == 4) {
        lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_SPACE_BETWEEN);
        lv_obj_set_style_pad_row(btn_row, 10, 0);
        lv_obj_set_style_pad_column(btn_row, 12, 0);
        for (int i = 0; i < 4; ++i) {
            lv_obj_t *btn = lv_btn_create(btn_row);
            lv_obj_set_size(btn, 214, 62);
            lv_obj_set_style_bg_color(btn, lv_color_hex(kBtnColors[i]), 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(kBtnBorders[i]), 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_radius(btn, 12, 0);
            lv_obj_add_event_cb(btn, ask_option_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

            lv_obj_t *bl = lv_label_create(btn);
            lv_label_set_long_mode(bl, LV_LABEL_LONG_DOT);
            lv_obj_set_width(bl, 196);
            lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(bl, &lv_font_montserrat_18, 0);
            lv_obj_set_style_text_color(bl, lv_color_hex(kBtnTextColors[i]), 0);
            lv_label_set_text(bl, opts[i]);
            lv_obj_center(bl);
        }
    } else {
        lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(btn_row, 12, 0);
        int btn_w = (440 - (opt_count - 1) * 12) / opt_count;
        for (int i = 0; i < opt_count; ++i) {
            lv_obj_t *btn = lv_btn_create(btn_row);
            lv_obj_set_size(btn, btn_w, 84);
            lv_obj_set_style_bg_color(btn, lv_color_hex(kBtnColors[i % 4]), 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(kBtnBorders[i % 4]), 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_radius(btn, 12, 0);
            lv_obj_add_event_cb(btn, ask_option_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

            lv_obj_t *bl = lv_label_create(btn);
            lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(bl, btn_w - 16);
            lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(bl, &lv_font_montserrat_20, 0);
            lv_obj_set_style_text_color(bl, lv_color_hex(kBtnTextColors[i % 4]), 0);
            lv_label_set_text(bl, opts[i]);
            lv_obj_center(bl);
        }
    }

    g_overlay_timer = lv_timer_create(overlay_ttl_timer_cb, timeout_s * 1000U, (void *)1);

    lv_port_sem_give();

    dispatch_detached_ask_waiter(superseded_waiter);
    if (superseded_cancelled) {
        notify_touch_answer_async(superseded_snap);
    }

    if (beep_ms > 0 && beep_count > 0) {
        enqueue_buzzer(beep_ms, beep_count, beep_gap_ms);
    }

    if (async_registered) {
        if (out_async_started != nullptr) {
            *out_async_started = true;
        }
        cJSON_Delete(res);
        return nullptr;
    }

    if (wait_ms > 0 && g_ask_events != nullptr) {
        if (wait_ms > 60000) wait_ms = 60000;
        xEventGroupWaitBits(g_ask_events, ASK_DONE_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(wait_ms));
    }

    cJSON_Delete(res);
    return action_display_ask_status(req_id);
#endif
}

cJSON *action_display_ask_touch(const cJSON *params, uint32_t wait_ms) {
    return action_display_ask_touch_async(params, wait_ms, nullptr, nullptr, nullptr);
}

cJSON *action_display_ask_status(const char *request_id) {
    lock_state();
    cJSON *res = build_ask_status_json_locked(request_id);
    unlock_state();
    return res;
}

cJSON *action_display_clear() {
    cJSON *res = cJSON_CreateObject();
#ifndef CONFIG_SCREENLESS
    lv_port_sem_take();
    if (g_pair_approval_active.load()) {
        lv_port_sem_give();
        cJSON_Delete(res);
        return busy_payload();
    }
    DetachedAskWaiter w = {nullptr, nullptr, nullptr};
    TouchAskState snap = {};
    bool was_cancelled = false;
    destroy_overlay_locked(&w, &snap, &was_cancelled);
    destroy_toast_locked();
    lv_port_sem_give();

    dispatch_detached_ask_waiter(w);
    if (was_cancelled) {
        notify_touch_answer_async(snap);
    }
    cJSON_AddBoolToObject(res, "ok", true);
#else
    cJSON_AddBoolToObject(res, "ok", false);
    cJSON_AddStringToObject(res, "error", "screenless_build");
#endif
    return res;
}


// ============================================================================
// 5. LAN Discovery, HTTP Proxy & Camera Snapshot (lan.*)
// ============================================================================

static bool is_url_in_local_subnet(const char *url, bool *out_resolved_non_public) {
    if (out_resolved_non_public != nullptr) {
        *out_resolved_non_public = false;
    }
    if (url == nullptr) return false;

    const char *p = nullptr;
    if (strncmp(url, "http://", 7) == 0) {
        p = url + 7;
    } else if (strncmp(url, "https://", 8) == 0) {
        p = url + 8;
    } else {
        return false;
    }

    char host[128] = {};
    size_t i = 0;
    while (p[i] != '\0' && p[i] != '/' && p[i] != ':' && p[i] != '?' && p[i] != '@' &&
           i + 1 < sizeof(host)) {
        host[i] = p[i];
        i++;
    }
    host[i] = '\0';
    if (host[0] == '\0' || strchr(p, '@') != nullptr) {
        if (out_resolved_non_public != nullptr) *out_resolved_non_public = true;
        return false;
    }

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || res == nullptr) {
        return false;
    }

    struct sockaddr_in *sin = reinterpret_cast<struct sockaddr_in *>(res->ai_addr);
    uint32_t ip_be = sin->sin_addr.s_addr;
    uint32_t ip_h = ntohl(ip_be);
    freeaddrinfo(res);

    bool is_rfc1918 =
        ((ip_h & 0xFF000000U) == 0x0A000000U) || // 10.0.0.0/8
        ((ip_h & 0xFFF00000U) == 0xAC100000U) || // 172.16.0.0/12
        ((ip_h & 0xFFFF0000U) == 0xC0A80000U);   // 192.168.0.0/16

    bool is_special_non_public =
        ((ip_h & 0xFF000000U) == 0x00000000U) || // 0.0.0.0/8
        ((ip_h & 0xFF000000U) == 0x7F000000U) || // 127.0.0.0/8 loopback
        ((ip_h & 0xFFFF0000U) == 0xA9FE0000U) || // 169.254.0.0/16 link-local
        ((ip_h & 0xFFC00000U) == 0x64400000U) || // 100.64.0.0/10 CGNAT
        (ip_h >= 0xE0000000U);                   // multicast & broadcast

    if (out_resolved_non_public != nullptr) {
        *out_resolved_non_public = (is_rfc1918 || is_special_non_public);
    }

    if (!is_rfc1918 || is_special_non_public) {
        return false;
    }

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta == nullptr) {
        return false;
    }
    esp_netif_ip_info_t ip_info = {};
    if (esp_netif_get_ip_info(sta, &ip_info) != ESP_OK ||
        ip_info.ip.addr == 0 || ip_info.netmask.addr == 0) {
        return false;
    }

    // Never allow proxying to the WG1200's own IP
    if (ip_be == ip_info.ip.addr) {
        return false;
    }

    // Must reside on the active Wi-Fi STA local subnet
    if ((ip_be & ip_info.netmask.addr) != (ip_info.ip.addr & ip_info.netmask.addr)) {
        return false;
    }

    // Reject subnet network address and subnet directed broadcast address
    if (ntohl(ip_info.netmask.addr) < 0xFFFFFFFEU) {
        uint32_t net_be = ip_info.ip.addr & ip_info.netmask.addr;
        uint32_t bcast_be = net_be | ~ip_info.netmask.addr;
        if (ip_be == net_be || ip_be == bcast_be) {
            return false;
        }
    }

    return true;
}

#ifndef ARP_TABLE_SIZE
#define ARP_TABLE_SIZE 10
#endif

struct ArpEntryPod {
    char ip[20];
    uint8_t mac[6];
};

struct ArpCollectCtx {
    ArpEntryPod entries[ARP_TABLE_SIZE];
    size_t count;
};

static esp_err_t arp_collect_tcpip_cb(void *ctx_ptr) {
    ArpCollectCtx *ctx = static_cast<ArpCollectCtx *>(ctx_ptr);
    ctx->count = 0;
    for (size_t i = 0; i < ARP_TABLE_SIZE; ++i) {
        ip4_addr_t *ip_ret = nullptr;
        struct netif *netif_ret = nullptr;
        struct eth_addr *eth_ret = nullptr;
        if (etharp_get_entry(i, &ip_ret, &netif_ret, &eth_ret) &&
            ip_ret != nullptr && eth_ret != nullptr) {
            ArpEntryPod &dst = ctx->entries[ctx->count];
            ip4addr_ntoa_r(ip_ret, dst.ip, sizeof(dst.ip));
            memcpy(dst.mac, eth_ret->addr, 6);
            ctx->count++;
        }
    }
    return ESP_OK;
}

cJSON *action_lan_discover(const cJSON *params) {
    Config cfg = get_config();
    cJSON *root = cJSON_CreateObject();
    if (!cfg.lan_bridge_enabled) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", "lan_bridge_disabled");
        cJSON_AddStringToObject(root, "hint", "Enable LAN Smart-Home Bridge on the WG1200 Web Console");
        return root;
    }

    int timeout_ms = 1400;
    if (cJSON_IsObject(params)) {
        const cJSON *j_to = cJSON_GetObjectItemCaseSensitive(params, "timeout_ms");
        if (cJSON_IsNumber(j_to)) {
            timeout_ms = (int)j_to->valuedouble;
            if (timeout_ms < 400) timeout_ms = 400;
            if (timeout_ms > 5000) timeout_ms = 5000;
        }
    }

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "timeout_ms", timeout_ms);

    // 1. mDNS Service Sweep
    cJSON *mdns_arr = cJSON_CreateArray();
    struct SvcQuery {
        const char *service;
        const char *proto;
    };
    static const SvcQuery kQueries[] = {
        {"_home-assistant", "_tcp"},
        {"_hap", "_tcp"},
        {"_esphomelib", "_tcp"},
        {"_matter", "_tcp"},
        {"_http", "_tcp"},
        {"_rtsp", "_tcp"},
    };
    uint32_t per_svc_ms = (uint32_t)(timeout_ms / 2) / (sizeof(kQueries) / sizeof(kQueries[0]));
    if (per_svc_ms < 120) per_svc_ms = 120;
    if (per_svc_ms > 450) per_svc_ms = 450;

    int mdns_total = 0;
    for (size_t q = 0; q < sizeof(kQueries) / sizeof(kQueries[0]) && mdns_total < 24; ++q) {
        mdns_result_t *results = nullptr;
        if (mdns_query_ptr(kQueries[q].service, kQueries[q].proto, per_svc_ms, 8, &results) == ESP_OK &&
            results != nullptr) {
            for (mdns_result_t *r = results; r != nullptr && mdns_total < 24; r = r->next) {
                cJSON *item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "service", kQueries[q].service);
                if (r->instance_name) cJSON_AddStringToObject(item, "instance", r->instance_name);
                if (r->hostname) cJSON_AddStringToObject(item, "hostname", r->hostname);
                cJSON_AddNumberToObject(item, "port", r->port);
                if (r->addr != nullptr) {
                    char ip_str[48] = {};
                    if (r->addr->addr.type == ESP_IPADDR_TYPE_V4) {
                        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&r->addr->addr.u_addr.ip4));
                    }
                    if (ip_str[0] != '\0') {
                        cJSON_AddStringToObject(item, "ip", ip_str);
                    }
                }
                cJSON_AddItemToArray(mdns_arr, item);
                mdns_total++;
            }
            mdns_query_results_free(results);
        }
    }
    cJSON_AddItemToObject(root, "mdns", mdns_arr);

    // 2. SSDP UPnP Multicast Sweep (deduplicated)
    cJSON *ssdp_arr = cJSON_CreateArray();
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock >= 0) {
        int ssdp_budget_ms = timeout_ms / 2;
        if (ssdp_budget_ms < 350) ssdp_budget_ms = 350;
        if (ssdp_budget_ms > 2000) ssdp_budget_ms = 2000;

        struct timeval tv = {
            .tv_sec = ssdp_budget_ms / 1000,
            .tv_usec = (ssdp_budget_ms % 1000) * 1000,
        };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in dest = {};
        dest.sin_family = AF_INET;
        dest.sin_port = htons(1900);
        inet_pton(AF_INET, "239.255.255.250", &dest.sin_addr.s_addr);

        static const char kMsearch[] =
            "M-SEARCH * HTTP/1.1\r\n"
            "HOST: 239.255.255.250:1900\r\n"
            "MAN: \"ssdp:discover\"\r\n"
            "MX: 1\r\n"
            "ST: ssdp:all\r\n\r\n";
        sendto(sock, kMsearch, sizeof(kMsearch) - 1, 0,
               reinterpret_cast<struct sockaddr *>(&dest), sizeof(dest));

        char seen_keys[16][160] = {};
        int seen_count = 0;
        char *rx = static_cast<char *>(heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rx == nullptr) rx = static_cast<char *>(malloc(1024));

        int64_t deadline_us = esp_timer_get_time() + (int64_t)ssdp_budget_ms * 1000LL;
        while (rx != nullptr && seen_count < 16 && esp_timer_get_time() < deadline_us) {
            struct sockaddr_in from = {};
            socklen_t flen = sizeof(from);
            int n = recvfrom(sock, rx, 1023, 0, reinterpret_cast<struct sockaddr *>(&from), &flen);
            if (n <= 0) break;
            rx[n] = '\0';

            char ip_str[20] = {};
            inet_ntop(AF_INET, &from.sin_addr, ip_str, sizeof(ip_str));

            char location[140] = {};
            char server_hdr[96] = {};
            const char *loc = strcasestr(rx, "\nLOCATION:");
            if (loc != nullptr) {
                loc += 10;
                while (*loc == ' ' || *loc == '\t') loc++;
                size_t k = 0;
                while (loc[k] && loc[k] != '\r' && loc[k] != '\n' && k + 1 < sizeof(location)) {
                    location[k] = loc[k];
                    k++;
                }
                location[k] = '\0';
            }
            const char *srv = strcasestr(rx, "\nSERVER:");
            if (srv != nullptr) {
                srv += 8;
                while (*srv == ' ' || *srv == '\t') srv++;
                size_t k = 0;
                while (srv[k] && srv[k] != '\r' && srv[k] != '\n' && k + 1 < sizeof(server_hdr)) {
                    server_hdr[k] = srv[k];
                    k++;
                }
                server_hdr[k] = '\0';
            }

            char dedup_key[160] = {};
            snprintf(dedup_key, sizeof(dedup_key), "%s|%s", ip_str, location);
            bool dup = false;
            for (int s = 0; s < seen_count; ++s) {
                if (strcmp(seen_keys[s], dedup_key) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            snprintf(seen_keys[seen_count], sizeof(seen_keys[seen_count]), "%s", dedup_key);
            seen_count++;

            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "ip", ip_str);
            if (location[0]) cJSON_AddStringToObject(item, "location", location);
            if (server_hdr[0]) cJSON_AddStringToObject(item, "server", server_hdr);
            cJSON_AddItemToArray(ssdp_arr, item);
        }
        if (rx != nullptr) free(rx);
        close(sock);
    }
    cJSON_AddItemToObject(root, "ssdp", ssdp_arr);

    // 3. Thread-Safe LwIP ARP Table Snapshot
    cJSON *arp_arr = cJSON_CreateArray();
    ArpCollectCtx arp_ctx = {};
    if (esp_netif_tcpip_exec(arp_collect_tcpip_cb, &arp_ctx) == ESP_OK) {
        for (size_t i = 0; i < arp_ctx.count; ++i) {
            char mac_str[20] = {};
            const uint8_t *m = arp_ctx.entries[i].mac;
            snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                     m[0], m[1], m[2], m[3], m[4], m[5]);
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "ip", arp_ctx.entries[i].ip);
            cJSON_AddStringToObject(item, "mac", mac_str);
            cJSON_AddItemToArray(arp_arr, item);
        }
    }
    cJSON_AddItemToObject(root, "arp", arp_arr);

    return root;
}

cJSON *action_lan_fetch(const cJSON *params) {
    Config cfg = get_config();
    cJSON *res = cJSON_CreateObject();
    if (!cfg.lan_bridge_enabled) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "lan_bridge_disabled");
        return res;
    }
    if (!cJSON_IsObject(params)) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "missing_params");
        return res;
    }

    const cJSON *j_url = cJSON_GetObjectItemCaseSensitive(params, "url");
    if (!cJSON_IsString(j_url) || j_url->valuestring == nullptr ||
        !is_url_in_local_subnet(j_url->valuestring, nullptr)) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "url_restricted_to_local_subnet_peers");
        return res;
    }

    const char *method_str = "GET";
    const cJSON *j_method = cJSON_GetObjectItemCaseSensitive(params, "method");
    if (cJSON_IsString(j_method) && j_method->valuestring) method_str = j_method->valuestring;

    int timeout_ms = 6000;
    const cJSON *j_to = cJSON_GetObjectItemCaseSensitive(params, "timeout_ms");
    if (cJSON_IsNumber(j_to)) {
        timeout_ms = (int)j_to->valuedouble;
        if (timeout_ms < 500) timeout_ms = 500;
        if (timeout_ms > 15000) timeout_ms = 15000;
    }

    HttpDownloadState st = {
        .buf = nullptr,
        .len = 0,
        .cap = 0,
        .max_bytes = MAX_LAN_FETCH_BYTES,
        .overflow = false,
    };

    esp_http_client_config_t http_cfg = {};
    http_cfg.url = j_url->valuestring;
    http_cfg.timeout_ms = timeout_ms;
    http_cfg.event_handler = http_download_event_cb;
    http_cfg.user_data = &st;
    http_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    http_cfg.skip_cert_common_name_check = true;
    // Never follow HTTP redirects out of the validated local-subnet target
    http_cfg.disable_auto_redirect = true;
    http_cfg.max_redirection_count = 0;

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client == nullptr) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "http_client_init_failed");
        return res;
    }

    esp_http_client_method_t m = HTTP_METHOD_GET;
    if (strcasecmp(method_str, "POST") == 0) m = HTTP_METHOD_POST;
    else if (strcasecmp(method_str, "PUT") == 0) m = HTTP_METHOD_PUT;
    else if (strcasecmp(method_str, "DELETE") == 0) m = HTTP_METHOD_DELETE;
    else if (strcasecmp(method_str, "PATCH") == 0) m = HTTP_METHOD_PATCH;
    esp_http_client_set_method(client, m);

    const cJSON *j_hdrs = cJSON_GetObjectItemCaseSensitive(params, "headers");
    if (cJSON_IsObject(j_hdrs)) {
        const cJSON *h = nullptr;
        cJSON_ArrayForEach(h, j_hdrs) {
            if (h->string && cJSON_IsString(h) && h->valuestring) {
                esp_http_client_set_header(client, h->string, h->valuestring);
            }
        }
    }

    char *alloc_body = nullptr;
    const char *body_ptr = nullptr;
    size_t body_len = 0;
    const cJSON *j_body = cJSON_GetObjectItemCaseSensitive(params, "body");
    if (cJSON_IsString(j_body) && j_body->valuestring) {
        body_ptr = j_body->valuestring;
        body_len = strlen(body_ptr);
    } else if (cJSON_IsObject(j_body) || cJSON_IsArray(j_body)) {
        alloc_body = cJSON_PrintUnformatted(j_body);
        if (alloc_body != nullptr) {
            body_ptr = alloc_body;
            body_len = strlen(alloc_body);
            esp_http_client_set_header(client, "Content-Type", "application/json");
        }
    }
    if (body_ptr != nullptr && body_len > 0) {
        esp_http_client_set_post_field(client, body_ptr, (int)body_len);
    }

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (alloc_body) free(alloc_body);

    if (err != ESP_OK) {
        if (st.buf) free(st.buf);
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", esp_err_to_name(err));
        cJSON_AddBoolToObject(res, "overflow", st.overflow);
        return res;
    }

    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddNumberToObject(res, "status", status_code);
    cJSON_AddNumberToObject(res, "bytes", (double)st.len);

    if (st.buf != nullptr && st.len > 0) {
        bool printable = true;
        for (size_t k = 0; k < st.len; ++k) {
            uint8_t c = st.buf[k];
            if (c == 0) {
                printable = false;
                break;
            }
        }
        if (printable) {
            st.buf[st.len] = '\0';
            cJSON_AddStringToObject(res, "body", reinterpret_cast<const char *>(st.buf));
        } else {
            size_t b64_cap = ((st.len + 2) / 3) * 4 + 8;
            unsigned char *b64 = static_cast<unsigned char *>(
                heap_caps_malloc(b64_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (b64 != nullptr) {
                size_t olen = 0;
                if (mbedtls_base64_encode(b64, b64_cap, &olen, st.buf, st.len) == 0) {
                    b64[olen] = '\0';
                    cJSON_AddStringToObject(res, "body_b64", reinterpret_cast<const char *>(b64));
                }
                free(b64);
            }
        }
    } else {
        cJSON_AddStringToObject(res, "body", "");
    }

    if (st.buf) free(st.buf);
    return res;
}

cJSON *action_lan_camera_snapshot(const cJSON *params) {
    Config cfg = get_config();
    cJSON *res = cJSON_CreateObject();
    if (!cfg.lan_bridge_enabled) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "lan_bridge_disabled");
        return res;
    }

    const char *url = cfg.default_camera_url[0] ? cfg.default_camera_url : nullptr;
    bool show_on_screen = true;
    bool return_b64 = true;
    int ttl_s = 45;
    const char *title = "LAN Camera Snapshot";

    if (cJSON_IsObject(params)) {
        const cJSON *j_url = cJSON_GetObjectItemCaseSensitive(params, "url");
        if (cJSON_IsString(j_url) && j_url->valuestring && j_url->valuestring[0]) {
            url = j_url->valuestring;
        }
        const cJSON *j_show = cJSON_GetObjectItemCaseSensitive(params, "show_on_screen");
        if (!cJSON_IsBool(j_show)) j_show = cJSON_GetObjectItemCaseSensitive(params, "display_on_screen");
        if (!cJSON_IsBool(j_show)) {
            j_show = cJSON_GetObjectItemCaseSensitive(params, "draw_on_screen");
        }
        if (cJSON_IsBool(j_show)) show_on_screen = cJSON_IsTrue(j_show);

        const cJSON *j_b64 = cJSON_GetObjectItemCaseSensitive(params, "return_b64");
        if (cJSON_IsBool(j_b64)) return_b64 = cJSON_IsTrue(j_b64);

        const cJSON *j_ttl = cJSON_GetObjectItemCaseSensitive(params, "ttl_s");
        if (!cJSON_IsNumber(j_ttl)) j_ttl = cJSON_GetObjectItemCaseSensitive(params, "duration_sec");
        if (cJSON_IsNumber(j_ttl)) ttl_s = (int)j_ttl->valuedouble;

        const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(params, "title");
        if (cJSON_IsString(j_title) && j_title->valuestring) title = j_title->valuestring;
    }

    if (url == nullptr || !is_url_in_local_subnet(url, nullptr)) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "camera_url_missing_or_outside_local_subnet");
        return res;
    }

    uint8_t *jpeg_buf = nullptr;
    size_t jpeg_len = 0;
    int http_status = 0;
    if (download_url_to_psram(url, MAX_HTTP_IMAGE_BYTES, false, &jpeg_buf, &jpeg_len, &http_status) != ESP_OK ||
        jpeg_buf == nullptr) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "camera_snapshot_failed");
        cJSON_AddNumberToObject(res, "http_status", http_status);
        return res;
    }

    int img_w = 0;
    int img_h = 0;
    bool drawn = false;

    if (show_on_screen) {
        cJSON *draw_res = action_display_draw_image_bytes(jpeg_buf, jpeg_len, 0, ttl_s, title);
        const cJSON *jw = cJSON_GetObjectItemCaseSensitive(draw_res, "width");
        const cJSON *jh = cJSON_GetObjectItemCaseSensitive(draw_res, "height");
        const cJSON *jok = cJSON_GetObjectItemCaseSensitive(draw_res, "ok");
        if (cJSON_IsNumber(jw)) img_w = (int)jw->valuedouble;
        if (cJSON_IsNumber(jh)) img_h = (int)jh->valuedouble;
        drawn = cJSON_IsTrue(jok);
        cJSON_Delete(draw_res);
    } else {
#ifndef CONFIG_SCREENLESS
        void *workbuf = heap_caps_malloc(TJPGD_WORKBUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (workbuf == nullptr) workbuf = malloc(TJPGD_WORKBUF_SIZE);
        if (workbuf != nullptr) {
            JDEC jdec = {};
            JpegDecodeCtx ctx = {
                .src = jpeg_buf,
                .len = jpeg_len,
                .pos = 0,
                .dst = nullptr,
                .dst_w = 0,
                .dst_h = 0,
                .offset_x = 0,
                .offset_y = 0,
            };
            if (jd_prepare(&jdec, tjpgd_input_cb, workbuf, TJPGD_WORKBUF_SIZE, &ctx) == JDR_OK) {
                img_w = jdec.width;
                img_h = jdec.height;
            }
            free(workbuf);
        }
#endif
    }

    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddNumberToObject(res, "bytes", (double)jpeg_len);
    cJSON_AddNumberToObject(res, "width", img_w);
    cJSON_AddNumberToObject(res, "height", img_h);
    cJSON_AddBoolToObject(res, "shown_on_screen", drawn);

    if (return_b64) {
        if (jpeg_len <= 98304) {
            size_t b64_cap = ((jpeg_len + 2) / 3) * 4 + 8;
            unsigned char *b64 = static_cast<unsigned char *>(
                heap_caps_malloc(b64_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (b64 != nullptr) {
                size_t olen = 0;
                if (mbedtls_base64_encode(b64, b64_cap, &olen, jpeg_buf, jpeg_len) == 0) {
                    b64[olen] = '\0';
                    cJSON_AddStringToObject(res, "jpeg_b64", reinterpret_cast<const char *>(b64));
                }
                free(b64);
            }
        } else {
            cJSON_AddStringToObject(res, "b64_omitted_reason", "snapshot_exceeds_96kb_inline_limit");
        }
    }

    free(jpeg_buf);
    return res;
}

// ============================================================================
// 6. Native esp-openclaw-node Client & Unified Command Dispatcher
// ============================================================================

static cJSON *build_system_info_json() {
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "gateway_id", MdnsDiscovery::get_stable_gateway_id());
    cJSON_AddStringToObject(res, "device_name", Settings::get_device_name() ? Settings::get_device_name() : "WeatherXM WG1200");
    cJSON_AddStringToObject(res, "firmware", APP_VERSION);
    cJSON_AddStringToObject(res, "ip", Wifi::get_ip_str());
    cJSON_AddNumberToObject(res, "wifi_rssi_dbm", Wifi::get_rssi());
    cJSON_AddNumberToObject(res, "uptime_s", (double)Utils::get_tick_sec());
    cJSON_AddNumberToObject(res, "free_internal_bytes", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(res, "free_psram_bytes", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(res, "lcd_width", LCD_WIDTH);
    cJSON_AddNumberToObject(res, "lcd_height", LCD_HEIGHT);
    return res;
}

static cJSON *dispatch_ai_command(const char *cmd_name, const cJSON *params) {
    if (cmd_name == nullptr) return nullptr;
    if (strcmp(cmd_name, "system.info") == 0) return build_system_info_json();
    if (strcmp(cmd_name, "weather.read") == 0) return action_weather_read();
    if (strcmp(cmd_name, "weather.history") == 0) return action_weather_history(params);
    if (strcmp(cmd_name, "buzzer.play") == 0) return action_buzzer_play(params);
    if (strcmp(cmd_name, "display.draw_image") == 0) return action_display_draw_image(params);
    if (strcmp(cmd_name, "display.show_card") == 0) return action_display_show_card(params);
    if (strcmp(cmd_name, "display.ask_touch") == 0) {
        uint32_t wait_ms = 0;
        if (cJSON_IsObject(params)) {
            const cJSON *j_wait_bool = cJSON_GetObjectItemCaseSensitive(params, "wait");
            if (cJSON_IsTrue(j_wait_bool)) {
                uint32_t t_sec = 30;
                const cJSON *j_ts = cJSON_GetObjectItemCaseSensitive(params, "timeout_sec");
                if (!cJSON_IsNumber(j_ts)) j_ts = cJSON_GetObjectItemCaseSensitive(params, "timeout_s");
                if (cJSON_IsNumber(j_ts) && j_ts->valuedouble > 0) t_sec = (uint32_t)j_ts->valuedouble;
                wait_ms = t_sec * 1000U;
                if (wait_ms > 55000U) wait_ms = 55000U;
            }
            const cJSON *jw = cJSON_GetObjectItemCaseSensitive(params, "wait_ms");
            if (cJSON_IsNumber(jw) && jw->valuedouble > 0) {
                wait_ms = (uint32_t)jw->valuedouble;
                if (wait_ms > 55000U) wait_ms = 55000U;
            }
        }
        return action_display_ask_touch(params, wait_ms);
    }
    if (strcmp(cmd_name, "display.ask_status") == 0) {
        const char *req_id = nullptr;
        if (cJSON_IsObject(params)) {
            const cJSON *jr = cJSON_GetObjectItemCaseSensitive(params, "request_id");
            if (cJSON_IsString(jr)) req_id = jr->valuestring;
        }
        return action_display_ask_status(req_id);
    }
    if (strcmp(cmd_name, "display.clear") == 0) return action_display_clear();
    if (strcmp(cmd_name, "lan.discover") == 0) return action_lan_discover(params);
    if (strcmp(cmd_name, "lan.fetch") == 0) return action_lan_fetch(params);
    if (strcmp(cmd_name, "lan.camera_snapshot") == 0) return action_lan_camera_snapshot(params);
    return nullptr;
}

static esp_err_t openclaw_cmd_handler_v2(
    esp_openclaw_node_handle_t node,
    void *context,
    const esp_openclaw_node_command_invocation_t *invocation,
    const char *params_json,
    size_t params_len,
    char **out_payload_json,
    esp_openclaw_node_error_t *out_error) {
    (void)node;
    (void)params_len;
    const char *cmd_name = static_cast<const char *>(context);

    cJSON *params = nullptr;
    if (params_json != nullptr && params_json[0] != '\0') {
        params = cJSON_Parse(params_json);
    }
    if (params == nullptr) {
        params = cJSON_CreateObject();
    }

    // Inherit invocation sessionKey for display.ask_touch if caller did not pass session_key
    if (cmd_name != nullptr && strcmp(cmd_name, "display.ask_touch") == 0 &&
        invocation != nullptr && invocation->session_key != nullptr &&
        invocation->session_key[0] != '\0' &&
        !cJSON_GetObjectItemCaseSensitive(params, "session_key") &&
        !cJSON_GetObjectItemCaseSensitive(params, "sessionKey")) {
        cJSON_AddStringToObject(params, "session_key", invocation->session_key);
    }

    cJSON *res = dispatch_ai_command(cmd_name, params);
    cJSON_Delete(params);

    if (res == nullptr) {
        if (out_error) {
            out_error->code = "UNKNOWN_COMMAND";
            out_error->message = "Unsupported WG1200 command";
        }
        return ESP_ERR_NOT_SUPPORTED;
    }

    char *printed = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    if (printed == nullptr) {
        if (out_error) {
            out_error->code = "OOM";
            out_error->message = "Failed to serialize JSON response";
        }
        return ESP_ERR_NO_MEM;
    }

    *out_payload_json = printed;
    return ESP_OK;
}

static void openclaw_agent_request_res_cb(
    esp_openclaw_node_handle_t node,
    const esp_openclaw_node_gateway_result_t *result,
    void *user_ctx) {
    (void)node;
    (void)user_ctx;
    if (result == nullptr) return;
    if (!result->ok) {
        ESP_LOGW(TAG, "OpenClaw node.event(agent.request) RPC failed: code=%s msg=%s",
                 result->error_code ? result->error_code : "?",
                 result->error_message ? result->error_message : "?");
        return;
    }
    if (result->payload_json == nullptr || result->payload_json[0] == '\0') {
        ESP_LOGI(TAG, "OpenClaw node.event(agent.request) ACK ok (empty payload)");
        return;
    }
    cJSON *ack = cJSON_Parse(result->payload_json);
    if (ack == nullptr) {
        ESP_LOGW(TAG, "OpenClaw node.event(agent.request) ACK unparseable: %s", result->payload_json);
        return;
    }
    const cJSON *j_handled = cJSON_GetObjectItemCaseSensitive(ack, "handled");
    const cJSON *j_reason = cJSON_GetObjectItemCaseSensitive(ack, "reason");
    bool handled = cJSON_IsTrue(j_handled);
    const char *reason = (cJSON_IsString(j_reason) && j_reason->valuestring) ? j_reason->valuestring : "none";
    if (handled) {
        ESP_LOGI(TAG, "OpenClaw agent.request ACK: handled=true reason=%s", reason);
    } else {
        ESP_LOGW(TAG, "OpenClaw agent.request ACK: handled=false reason=%s", reason);
    }
    cJSON_Delete(ack);
}

static void enqueue_outbound_ai_event(const char *event_name, cJSON *payload_obj) {
    if (event_name == nullptr || payload_obj == nullptr) return;
    char *payload_str = cJSON_PrintUnformatted(payload_obj);
    if (payload_str == nullptr) return;

    WorkItem item = {};
    item.kind = WorkKind::OUTBOUND_EVENT;
    snprintf(item.event_name, sizeof(item.event_name), "%s", event_name);
    item.json_str = payload_str;
    enqueue_work_item(item);
}

static void notify_touch_answer_async(const TouchAskState &snap) {
    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "request_id", snap.request_id);
    cJSON_AddStringToObject(ev, "status", snap.status);
    cJSON_AddStringToObject(ev, "title", snap.title);
    cJSON_AddStringToObject(ev, "prompt", snap.message);
    cJSON_AddStringToObject(ev, "selected", snap.selected);
    if (snap.session_key[0] != '\0') {
        cJSON_AddStringToObject(ev, "session_key", snap.session_key);
    }
    cJSON_AddNumberToObject(ev, "answered_at", (double)snap.answered_at);
    enqueue_outbound_ai_event("touch.answer", ev);
    cJSON_Delete(ev);
}

static void openclaw_event_cb(
    esp_openclaw_node_handle_t node,
    esp_openclaw_node_event_t event,
    const void *event_data,
    void *user_ctx) {
    (void)user_ctx;
    const char *dev_id = esp_openclaw_node_get_device_id(node);
    char *active_uri = (event == ESP_OPENCLAW_NODE_EVENT_CONNECTED)
        ? esp_openclaw_node_dup_gateway_uri(node)
        : nullptr;
    bool cfg_changed = false;

    lock_state();
    if (dev_id != nullptr) {
        snprintf(g_status.openclaw_device_id, sizeof(g_status.openclaw_device_id), "%s", dev_id);
    }
    if (event == ESP_OPENCLAW_NODE_EVENT_CONNECTED) {
        g_status.openclaw_connected = true;
        g_status.openclaw_connecting = false;
        snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "connected");
        g_oc_force_explicit_auth.store(false, std::memory_order_relaxed);
        // Clear single-use setup code once paired and persist active gateway URI so
        // future reconnects/reboots use the saved Ed25519 deviceToken session.
        if (g_cfg.openclaw_setup_code[0] != '\0') {
            g_cfg.openclaw_setup_code[0] = '\0';
            cfg_changed = true;
        }
        if (active_uri != nullptr && active_uri[0] != '\0' &&
            strcmp(g_cfg.openclaw_gw_uri, active_uri) != 0) {
            snprintf(g_cfg.openclaw_gw_uri, sizeof(g_cfg.openclaw_gw_uri), "%s", active_uri);
            cfg_changed = true;
        }
    } else if (event == ESP_OPENCLAW_NODE_EVENT_CONNECT_FAILED) {
        g_status.openclaw_connected = false;
        g_status.openclaw_connecting = false;
        const auto *fe = static_cast<const esp_openclaw_node_connect_failed_event_t *>(event_data);
        if (fe && fe->gateway_detail_code) {
            snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state),
                     "err:%s", fe->gateway_detail_code);
        } else {
            snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "connect_failed");
        }
        if (fe && fe->reason == ESP_OPENCLAW_NODE_CONNECT_FAILURE_AUTH_REJECTED &&
            g_cfg.openclaw_gw_token[0] != '\0' && g_cfg.openclaw_gw_uri[0] != '\0') {
            // Allow next retry to fall back to explicit gateway token if saved deviceToken was revoked.
            g_oc_force_explicit_auth.store(true, std::memory_order_relaxed);
        }
    } else if (event == ESP_OPENCLAW_NODE_EVENT_DISCONNECTED) {
        g_status.openclaw_connected = false;
        g_status.openclaw_connecting = false;
        snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "disconnected");
    }
    unlock_state();

    if (active_uri != nullptr) {
        free(active_uri);
    }
    if (cfg_changed) {
        g_nvs_save_pending.store(true, std::memory_order_relaxed);
        wake_supervisor();
    }
    enqueue_ui_visibility_sync();

    if (event == ESP_OPENCLAW_NODE_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "OpenClaw Node connected (device_id=%s)", dev_id ? dev_id : "?");
    }
}

static void rebuild_openclaw_node_if_needed() {
    Config cfg = get_config();
    bool ota = g_ota_active.load(std::memory_order_relaxed);

    lock_transport();
    esp_openclaw_node_handle_t old_node = g_oc_node;
    g_oc_node = nullptr;
    g_oc_lease = 0;
    unlock_transport();

    if (old_node != nullptr) {
        esp_openclaw_node_destroy(old_node);
    }

    lock_state();
    g_status.openclaw_connected = false;
    g_status.openclaw_connecting = false;
    unlock_state();

    if (!cfg.openclaw_enabled || ota) {
        lock_state();
        snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state),
                 ota ? "paused_ota" : "disabled");
        unlock_state();
        enqueue_ui_visibility_sync();
        return;
    }

    esp_openclaw_node_config_t oc_cfg = {};
    esp_openclaw_node_config_init_default(&oc_cfg);
    oc_cfg.display_name = Settings::get_device_name() ? Settings::get_device_name() : "WeatherXM WG1200";
    oc_cfg.platform = "esp32s3";
    oc_cfg.device_family = "weatherxm-wg1200";
    oc_cfg.client_id = "node-host";
    oc_cfg.client_mode = "node";
    oc_cfg.role = "node";
    oc_cfg.model_identifier = "wg1200";
    oc_cfg.use_cert_bundle = true;
    oc_cfg.compact_gateway_responses = true;
    oc_cfg.event_cb = openclaw_event_cb;

    esp_openclaw_node_handle_t new_node = nullptr;
    esp_err_t err = esp_openclaw_node_create(&oc_cfg, &new_node);
    if (err != ESP_OK || new_node == nullptr) {
        ESP_LOGE(TAG, "esp_openclaw_node_create failed: %s", esp_err_to_name(err));
        lock_state();
        snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "init_error");
        unlock_state();
        return;
    }

    static const char *kCaps[] = {"weather", "display", "buzzer", "lan", "camera", "system"};
    for (size_t i = 0; i < sizeof(kCaps) / sizeof(kCaps[0]); ++i) {
        esp_openclaw_node_register_capability(new_node, kCaps[i]);
    }

    static const char *kCmdNames[] = {
        "system.info",
        "weather.read",
        "weather.history",
        "buzzer.play",
        "display.draw_image",
        "display.show_card",
        "display.ask_touch",
        "display.ask_status",
        "display.clear",
        "lan.discover",
        "lan.fetch",
        "lan.camera_snapshot",
    };
    for (size_t i = 0; i < sizeof(kCmdNames) / sizeof(kCmdNames[0]); ++i) {
        esp_openclaw_node_command_v2_t c = {
            .name = kCmdNames[i],
            .handler = openclaw_cmd_handler_v2,
            .context = const_cast<char *>(kCmdNames[i]),
        };
        esp_openclaw_node_register_command_v2(new_node, &c);
    }

    const char *dev_id = esp_openclaw_node_get_device_id(new_node);
    lock_state();
    g_status.openclaw_connected = false;
    g_status.openclaw_connecting = false;
    if (dev_id != nullptr) {
        snprintf(g_status.openclaw_device_id, sizeof(g_status.openclaw_device_id), "%s", dev_id);
    }
    snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "ready_idle");
    unlock_state();

    lock_transport();
    g_oc_node = new_node;
    g_oc_last_connect_attempt_ms = 0;
    unlock_transport();
}


// ============================================================================
// 7. Layer 2 Cloud Bridge WebSocket & Async Command Worker
// ============================================================================

static void reset_cloud_rx_buffer() {
    if (g_cloud_rx_buf != nullptr) {
        free(g_cloud_rx_buf);
        g_cloud_rx_buf = nullptr;
    }
    g_cloud_rx_len = 0;
    g_cloud_rx_cap = 0;
    g_cloud_rx_in_text = false;
}

static void send_cloud_hello_locked() {
    if (g_cloud_ws == nullptr || !esp_websocket_client_is_connected(g_cloud_ws)) {
        return;
    }
    Config cfg = get_config();
    RuntimeStatus st = get_runtime_status();
    cJSON *hello = cJSON_CreateObject();
    cJSON_AddStringToObject(hello, "type", "bridge.hello");
    cJSON_AddStringToObject(hello, "device_id", MdnsDiscovery::get_stable_gateway_id());
    cJSON_AddStringToObject(hello, "gateway_id", MdnsDiscovery::get_stable_gateway_id());
    cJSON_AddStringToObject(hello, "device_name",
                            Settings::get_device_name() ? Settings::get_device_name() : "WeatherXM WG1200");
    cJSON_AddStringToObject(hello, "model", "WG1200");
    cJSON_AddStringToObject(hello, "firmware", APP_VERSION);
    cJSON_AddNumberToObject(hello, "proto", 2); cJSON_AddBoolToObject(hello, "paired", cfg.cloud_paired);
    if (st.cloud_pair_code[0] != '\0' && st.cloud_pair_expires_at > (uint32_t)time(NULL)) {
        cJSON_AddStringToObject(hello, "pair_code", st.cloud_pair_code);
    }
    static const char *kCloudCommands[] = {
        "system.info", "weather.read", "weather.history", "buzzer.play",
        "display.draw_image", "display.show_card", "display.ask_touch",
        "display.ask_status", "display.clear", "lan.discover",
        "lan.fetch", "lan.camera_snapshot",
    };
    cJSON *cmds = cJSON_CreateStringArray(kCloudCommands, sizeof(kCloudCommands) / sizeof(kCloudCommands[0]));
    if (cmds != nullptr) {
        cJSON_AddItemToObject(hello, "commands", cmds);
    }
    char *s = cJSON_PrintUnformatted(hello);
    cJSON_Delete(hello);
    if (s != nullptr) {
        esp_websocket_client_send_text(g_cloud_ws, s, (int)strlen(s), pdMS_TO_TICKS(3000));
        free(s);
    }
}

static void cloud_ws_event_handler(
    void *handler_args,
    esp_event_base_t base,
    int32_t event_id,
    void *event_data) {
    (void)handler_args;
    (void)base;
    const auto *data = static_cast<const esp_websocket_event_data_t *>(event_data);

    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        g_cloud_rx_len = 0;
        g_cloud_rx_in_text = false;
        lock_state();
        g_status.cloud_bridge_connected = true;
        g_cloud_disconnected.store(false);
        unlock_state();
        enqueue_ui_visibility_sync();
        ESP_LOGI(TAG, "Cloud AI Bridge WebSocket connected");

        WorkItem hello_item = {};
        hello_item.kind = WorkKind::OUTBOUND_EVENT;
        snprintf(hello_item.event_name, sizeof(hello_item.event_name), "__cloud_hello");
        enqueue_work_item(hello_item);
    } else if (event_id == WEBSOCKET_EVENT_DISCONNECTED ||
               event_id == WEBSOCKET_EVENT_CLOSED ||
               event_id == WEBSOCKET_EVENT_ERROR) {
        reset_cloud_rx_buffer();
        lock_state();
        g_status.cloud_bridge_connected = false;
        unlock_state();
        g_cloud_disconnected.store(true);
        wake_supervisor();
        enqueue_ui_visibility_sync();
    } else if (event_id == WEBSOCKET_EVENT_DATA && data != nullptr) {
        // Ignore RFC 6455 control frames (close 0x08, ping 0x09, pong 0x0A) and binary frames (0x02)
        if ((data->op_code & 0x08) != 0 || data->op_code == 0x02) {
            return;
        }
        if (data->op_code == 0x01 && data->payload_offset == 0) {
            g_cloud_rx_len = 0;
            g_cloud_rx_in_text = true;
        } else if (data->op_code == 0x00 || data->op_code == 0x01) {
            if (!g_cloud_rx_in_text) {
                return;
            }
        } else {
            return;
        }

        // Refuse an oversized message from the declared frame length, before buffering any
        // of it, as well as when fragments add up past the cap.
        if (data->data_len < 0 ||
            (data->payload_len > 0 && (size_t)data->payload_len > MAX_CLOUD_WS_MSG_BYTES) ||
            g_cloud_rx_len + (size_t)data->data_len > MAX_CLOUD_WS_MSG_BYTES) {
            ESP_LOGW(TAG, "Cloud WS message exceeded %u B limit, dropping",
                     (unsigned)MAX_CLOUD_WS_MSG_BYTES);
            reset_cloud_rx_buffer();
            return;
        }

        if (data->data_len > 0 && data->data_ptr != nullptr) {
            size_t needed = g_cloud_rx_len + (size_t)data->data_len + 1;
            if (needed > g_cloud_rx_cap) {
                size_t new_cap = g_cloud_rx_cap ? g_cloud_rx_cap * 2 : 4096;
                while (new_cap < needed) new_cap *= 2;
                if (new_cap > MAX_CLOUD_WS_MSG_BYTES + 1) {
                    new_cap = MAX_CLOUD_WS_MSG_BYTES + 1;
                }
                char *nb = static_cast<char *>(
                    heap_caps_realloc(g_cloud_rx_buf, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (nb == nullptr) {
                    nb = static_cast<char *>(realloc(g_cloud_rx_buf, new_cap));
                }
                if (nb == nullptr) {
                    reset_cloud_rx_buffer();
                    return;
                }
                g_cloud_rx_buf = nb;
                g_cloud_rx_cap = new_cap;
            }
            memcpy(g_cloud_rx_buf + g_cloud_rx_len, data->data_ptr, (size_t)data->data_len);
            g_cloud_rx_len += (size_t)data->data_len;
            g_cloud_rx_buf[g_cloud_rx_len] = '\0';
        }

        bool payload_complete =
            (data->payload_len <= 0) ||
            (data->payload_offset + data->data_len >= data->payload_len);
        if (payload_complete && data->fin && g_cloud_rx_buf != nullptr && g_cloud_rx_len > 0) {
            char *msg_copy = dup_to_psram_or_heap(g_cloud_rx_buf);
            g_cloud_rx_len = 0;
            g_cloud_rx_in_text = false;
            if (msg_copy != nullptr) {
                WorkItem item = {};
                item.kind = WorkKind::CLOUD_RX_MSG;
                item.json_str = msg_copy;
                // Classify without a cJSON tree: this runs on the 8 KB WebSocket task and a
                // tree would be allocated node by node in internal RAM. The worker does the
                // full parse.
                const CloudMsgSniff::Result sniffed = CloudMsgSniff::sniff(msg_copy);
                if (!sniffed.ok) {
                    ESP_LOGW(TAG, "Cloud WS message is not a JSON object the bridge accepts, dropping");
                    free(msg_copy);
                    return;
                }
                bool rpc = CloudMsgSniff::is_rpc(sniffed);
                bool reserved = rpc && !g_cloud_rpc_busy.exchange(true);
                bool accepted = (!rpc || reserved) && g_worker_queue && xQueueSend(g_worker_queue, &item, 0) == pdTRUE;
                if (!accepted) {
                    if (reserved) g_cloud_rpc_busy.store(false);
                    if (rpc) {
                        // sniffed.id is the raw JSON string body, so it is echoed as is.
                        char wire[256];
                        int n = snprintf(wire, sizeof(wire),
                                         "{\"type\":\"bridge.res\",\"id\":\"%s\",\"req_id\":\"%s\",\"ok\":false,"
                                         "\"error\":\"device_busy\",\"retry_after_ms\":2000}",
                                         sniffed.id, sniffed.id);
                        if (n > 0 && (size_t)n < sizeof(wire)) {
                            esp_websocket_client_send_text(data->client, wire, n, pdMS_TO_TICKS(100));
                        }
                    }
                    free(msg_copy);
                }
            }
        }
    }
}

static void pair_approval_complete(cJSON *status, void *ctx) {
    const cJSON *selected = cJSON_GetObjectItemCaseSensitive(status, "selected");
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(status, "status");
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(status, "error");
    bool approved = cJSON_IsString(state) && !strcmp(state->valuestring, "answered") &&
                    cJSON_IsString(selected) && !strcmp(selected->valuestring, "Approve");
    const char *reason = approved ? "approved" : "denied";
    if (cJSON_IsString(state) && (!strcmp(state->valuestring, "pending") || !strcmp(state->valuestring, "timeout"))) reason = "timeout";
    if (cJSON_IsString(error) && !strcmp(error->valuestring, "screenless_build")) reason = "screenless_build";
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "bridge.res");
    cJSON_AddStringToObject(reply, "id", ctx ? (char *)ctx : "");
    cJSON_AddStringToObject(reply, "req_id", ctx ? (char *)ctx : "");
    cJSON_AddBoolToObject(reply, "ok", true);
    cJSON *payload = cJSON_AddObjectToObject(reply, "payload");
    cJSON_AddBoolToObject(payload, "approved", approved);
    cJSON_AddStringToObject(payload, "reason", reason);
    char *wire = cJSON_PrintUnformatted(reply);
    if (wire) {
        lock_transport();
        if (g_cloud_ws && esp_websocket_client_is_connected(g_cloud_ws)) esp_websocket_client_send_text(g_cloud_ws, wire, strlen(wire), pdMS_TO_TICKS(2000));
        unlock_transport();
        free(wire);
    }
    cJSON_Delete(reply);
    cJSON_Delete(status);
    free(ctx);
    g_pair_approval_active.store(false);
    g_cloud_rpc_busy.store(false);
}

// Session ids are bridge-generated hex; accept only a conservative token so the id can be echoed
// into a JSON frame and an HTML attribute without further escaping.
static bool is_valid_cloud_client_id(const char *id) {
    if (id == nullptr) return false;
    size_t n = 0;
    for (; id[n] != '\0'; ++n) {
        if (n >= sizeof(CloudClientInfo::id) - 1) return false;
        char c = id[n];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return n > 0;
}

// Copies an untrusted label: control bytes become spaces and the copy never ends inside a UTF-8
// sequence. HTML escaping is the renderer's job.
static void copy_cloud_client_name(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    while (src[n] != '\0' && n < cap - 1) {
        unsigned char c = (unsigned char)src[n];
        dst[n] = (c < 0x20 || c == 0x7F) ? ' ' : (char)c;
        ++n;
    }
    if (src[n] != '\0') {
        // Truncated: drop a partial multi-byte sequence at the cut.
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) --n;
    }
    dst[n] = '\0';
}

// Replaces the RAM roster with a full "bridge.clients" snapshot. Zero NVS writes.
static void apply_cloud_clients_snapshot(const cJSON *msg) {
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(msg, "clients");
    if (!cJSON_IsArray(arr)) return;
    lock_state();
    memset(g_cloud_clients, 0, sizeof(g_cloud_clients));
    uint8_t count = 0;
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, arr) {
        if (count >= kMaxCloudClients) break;
        const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (!cJSON_IsString(j_id) || !is_valid_cloud_client_id(j_id->valuestring)) continue;
        CloudClientInfo &c = g_cloud_clients[count];
        snprintf(c.id, sizeof(c.id), "%s", j_id->valuestring);
        const cJSON *j_name = cJSON_GetObjectItemCaseSensitive(it, "name");
        copy_cloud_client_name(c.name, sizeof(c.name),
            (cJSON_IsString(j_name) && j_name->valuestring && j_name->valuestring[0]) ? j_name->valuestring : "AI Assistant");
        const cJSON *j_kind = cJSON_GetObjectItemCaseSensitive(it, "kind");
        snprintf(c.kind, sizeof(c.kind), "%s",
            (cJSON_IsString(j_kind) && !strcmp(j_kind->valuestring, "oauth")) ? "oauth" : "static");
        const cJSON *j_created = cJSON_GetObjectItemCaseSensitive(it, "created_at");
        const cJSON *j_used = cJSON_GetObjectItemCaseSensitive(it, "last_used_at");
        c.created_at = (cJSON_IsNumber(j_created) && j_created->valuedouble > 0) ? (uint32_t)j_created->valuedouble : 0;
        c.last_used_at = (cJSON_IsNumber(j_used) && j_used->valuedouble > 0) ? (uint32_t)j_used->valuedouble : 0;
        ++count;
    }
    g_cloud_client_count = count;
    g_cloud_clients_synced = true;
    unlock_state();
}

static void clear_cloud_clients_locked() {
    memset(g_cloud_clients, 0, sizeof(g_cloud_clients));
    g_cloud_client_count = 0;
    g_cloud_clients_synced = false;
}

static void handle_cloud_bridge_message_on_worker(const char *msg_str) {
    if (msg_str == nullptr || msg_str[0] == '\0') return;
    cJSON *msg = cJSON_Parse(msg_str);
    if (msg == nullptr) {
        g_cloud_rpc_busy.store(false);
        return;
    }

    const cJSON *j_type = cJSON_GetObjectItemCaseSensitive(msg, "type");
    const char *type_str = cJSON_IsString(j_type) ? j_type->valuestring : "";

    if (strcmp(type_str, "ping") == 0) {
        lock_transport();
        if (g_cloud_ws != nullptr && esp_websocket_client_is_connected(g_cloud_ws)) {
            static const char kPong[] = "{\"type\":\"pong\"}";
            esp_websocket_client_send_text(g_cloud_ws, kPong, (int)(sizeof(kPong) - 1), pdMS_TO_TICKS(2000));
        }
        unlock_transport();
        cJSON_Delete(msg);
        return;
    }

    if (strcmp(type_str, "bridge.clients") == 0) {
        apply_cloud_clients_snapshot(msg);
        cJSON_Delete(msg);
        return;
    }

    if (strcmp(type_str, "paired") == 0) {
        const cJSON *j_tok = cJSON_GetObjectItemCaseSensitive(msg, "device_token");
        if (cJSON_IsString(j_tok) && j_tok->valuestring && j_tok->valuestring[0] &&
            strlen(j_tok->valuestring) <= 64 && get_config().cloud_bridge_enabled && persist_cloud_credentials(j_tok->valuestring, true)) {
            lock_state();
            snprintf(g_cfg.cloud_device_token, sizeof(g_cfg.cloud_device_token),
                     "%s", j_tok->valuestring);
            g_cfg.cloud_paired = true; g_cloud_pending_token[0] = 0; g_status.cloud_pair_code[0] = 0;
            g_status.cloud_pair_expires_at = 0;
            refresh_active_flag_locked();
            unlock_state();
            g_cloud_needs_reconnect.store(true);
            wake_supervisor();
#ifndef CONFIG_SCREENLESS
            show_toast_banner("Cloud AI Bridge paired successfully!", 0x10B981, 5000);
#endif
        }
        cJSON_Delete(msg);
        return;
    }

    if (strcmp(type_str, "bridge.req") == 0 ||
        strcmp(type_str, "cmd") == 0 ||
        strcmp(type_str, "invoke") == 0) {
        const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(msg, "id");
        if (!cJSON_IsString(j_id)) {
            j_id = cJSON_GetObjectItemCaseSensitive(msg, "req_id");
        }
        const char *corr_id = (cJSON_IsString(j_id) && j_id->valuestring) ? j_id->valuestring : "";

        const cJSON *j_cmd = cJSON_GetObjectItemCaseSensitive(msg, "command");
        if (!cJSON_IsString(j_cmd)) j_cmd = cJSON_GetObjectItemCaseSensitive(msg, "cmd");
        if (!cJSON_IsString(j_cmd)) j_cmd = cJSON_GetObjectItemCaseSensitive(msg, "method");
        const char *cmd_name = (cJSON_IsString(j_cmd) && j_cmd->valuestring) ? j_cmd->valuestring : nullptr;

        const cJSON *j_params = cJSON_GetObjectItemCaseSensitive(msg, "params");
        cJSON *res_payload = nullptr;
        if (cmd_name && !strcmp(cmd_name, "pair.approve")) {
            if (g_pair_approval_active.exchange(true)) res_payload = busy_payload();
            else {
                cJSON *prompt = cJSON_CreateObject();
                char message[256];
                const cJSON *name = cJSON_GetObjectItemCaseSensitive(j_params, "client_name");
                const cJSON *origin = cJSON_GetObjectItemCaseSensitive(j_params, "origin");
                snprintf(message, sizeof(message), "Allow %.24s (%.128s) to control this station?",
                    cJSON_IsString(name) ? name->valuestring : "AI client", cJSON_IsString(origin) ? origin->valuestring : "unknown origin");
                // Strip control characters, never interpret remote text as LVGL markup.
                for (char *p = message; *p; ++p) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '?';
                cJSON_AddStringToObject(prompt, "title", "Pair AI Client");
                cJSON_AddStringToObject(prompt, "prompt", message);
                const char *options[] = {"Approve", "Deny"};
                cJSON_AddItemToObject(prompt, "options", cJSON_CreateStringArray(options, 2));
                const cJSON *t = cJSON_GetObjectItemCaseSensitive(j_params, "timeout_s");
                int seconds = cJSON_IsNumber(t) ? t->valueint : 45;
                if (seconds < 5) seconds = 5;
                if (seconds > 55) seconds = 55;
                cJSON_AddNumberToObject(prompt, "timeout_s", seconds);
                char *context = strdup(corr_id);
                bool started = false;
                cJSON *status = context ? action_display_ask_touch_async(prompt, seconds * 1000, pair_approval_complete, context, &started) : busy_payload();
                cJSON_Delete(prompt);
                if (!started) pair_approval_complete(status, context);
                cJSON_Delete(msg);
                return;
            }
        } else if (cmd_name && !strcmp(cmd_name, "display.ask_touch")) {
            res_payload = action_display_ask_touch_async(j_params, 0, nullptr, nullptr, nullptr);
        } else if (cmd_name && !strcmp(cmd_name, "display.draw_image")) {
            res_payload = action_display_draw_image_impl(j_params, true);
        } else res_payload = dispatch_ai_command(cmd_name, j_params);

        cJSON *reply = cJSON_CreateObject();
        cJSON_AddStringToObject(reply, "type", "bridge.res");
        cJSON_AddStringToObject(reply, "id", corr_id);
        cJSON_AddStringToObject(reply, "req_id", corr_id);
        if (res_payload != nullptr) {
            const cJSON *j_ok = cJSON_GetObjectItemCaseSensitive(res_payload, "ok");
            bool ok = !cJSON_IsBool(j_ok) || cJSON_IsTrue(j_ok);
            cJSON_AddBoolToObject(reply, "ok", ok);
            if (!ok) cJSON_AddNumberToObject(reply, "retry_after_ms", 2000);
            if (!ok) {
                const cJSON *j_err = cJSON_GetObjectItemCaseSensitive(res_payload, "error");
                if (cJSON_IsString(j_err) && j_err->valuestring) {
                    cJSON_AddStringToObject(reply, "error", j_err->valuestring);
                }
            }
            cJSON_AddItemToObject(reply, "payload", res_payload);
        } else {
            cJSON_AddBoolToObject(reply, "ok", false);
            cJSON_AddStringToObject(reply, "error", "unknown_command");
        }

        char *reply_str = cJSON_PrintUnformatted(reply);
        cJSON_Delete(reply);
        if (reply_str != nullptr) {
            lock_transport();
            if (g_cloud_ws != nullptr && esp_websocket_client_is_connected(g_cloud_ws)) {
                esp_websocket_client_send_text(
                    g_cloud_ws, reply_str, (int)strlen(reply_str), pdMS_TO_TICKS(5000));
            }
            unlock_transport();
            free(reply_str);
        }
    }

    if (!strcmp(type_str, "bridge.req") || !strcmp(type_str, "cmd") || !strcmp(type_str, "invoke")) g_cloud_rpc_busy.store(false);
    cJSON_Delete(msg);
}

static void stop_cloud_bridge_ws() {
    lock_transport();
    esp_websocket_client_handle_t old_ws = g_cloud_ws;
    g_cloud_ws = nullptr;
    g_cloud_ws_started = false;
    unlock_transport();

    if (old_ws != nullptr) {
        esp_websocket_client_stop(old_ws);
        esp_websocket_client_destroy(old_ws);
    }
    reset_cloud_rx_buffer();

    lock_state();
    g_status.cloud_bridge_connected = false;
    unlock_state();
}

static void start_cloud_bridge_ws_if_needed() {
    Config cfg = get_config();
    bool ota = g_ota_active.load(std::memory_order_relaxed);
    if (!cfg.cloud_bridge_enabled || ota || cfg.cloud_bridge_url[0] == '\0') {
        stop_cloud_bridge_ws();
        return;
    }

    lock_transport();
    bool already_running = (g_cloud_ws != nullptr && g_cloud_ws_started);
    unlock_transport();
    if (already_running) {
        return;
    }

    stop_cloud_bridge_ws();

    const char *gw_id = MdnsDiscovery::get_stable_gateway_id();
    char full_uri[448] = {};
    snprintf(full_uri, sizeof(full_uri), "%s", cfg.cloud_bridge_url);
    // Never transport credentials in query strings (including saved legacy URLs).
    if (char *q = strchr(full_uri, '?')) *q = '\0';
    lock_state();
    if (g_cloud_pending_token[0]) snprintf(cfg.cloud_device_token, sizeof(cfg.cloud_device_token), "%s", g_cloud_pending_token);
    unlock_state();
    if (!cfg.cloud_device_token[0]) return;

    char hdrs[256] = {};
    if (cfg.cloud_device_token[0] != '\0') {
        snprintf(hdrs, sizeof(hdrs),
                 "Authorization: Bearer %s\r\nX-Device-Id: %s\r\n",
                 cfg.cloud_device_token, gw_id);
    } else {
        snprintf(hdrs, sizeof(hdrs), "X-Device-Id: %s\r\n", gw_id);
    }

    esp_websocket_client_config_t ws_cfg = {};
    ws_cfg.uri = full_uri;
    ws_cfg.headers = hdrs;
    ws_cfg.buffer_size = 4096;
    ws_cfg.task_stack = 8192;
    ws_cfg.task_prio = 4;
    ws_cfg.disable_auto_reconnect = true;
    ws_cfg.network_timeout_ms = 10000;
    ws_cfg.ping_interval_sec = 25;
    ws_cfg.enable_close_reconnect = false;
    ws_cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_websocket_client_handle_t ws = esp_websocket_client_init(&ws_cfg);
    if (ws == nullptr) {
        ESP_LOGE(TAG, "Failed to init Cloud Bridge WebSocket client");
        return;
    }

    esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, cloud_ws_event_handler, nullptr);
    if (esp_websocket_client_start(ws) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Cloud Bridge WebSocket client");
        esp_websocket_client_destroy(ws);
        return;
    }

    lock_transport();
    g_cloud_ws = ws;
    g_cloud_ws_started = true;
    unlock_transport();
}

static void sanitize_inline_text(char *dst, size_t dst_cap, const char *src) {
    if (dst == nullptr || dst_cap == 0) return;
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    size_t w = 0;
    for (size_t r = 0; src[r] != '\0' && w + 1 < dst_cap; ++r) {
        char ch = src[r];
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
        else if (ch == '"') ch = '\'';
        dst[w++] = ch;
    }
    dst[w] = '\0';
}

static char *build_openclaw_agent_request_params(const char *event_name, const char *raw_json) {
    if (event_name == nullptr || raw_json == nullptr) return nullptr;
    cJSON *ev = cJSON_Parse(raw_json);
    if (ev == nullptr) return nullptr;

    Config cfg = get_config();
    RuntimeStatus st = get_runtime_status();
    const char *node_id = st.openclaw_device_id[0] ? st.openclaw_device_id : MdnsDiscovery::get_stable_gateway_id();
    const char *raw_dev = Settings::get_device_name() ? Settings::get_device_name() : "WeatherXM WG1200";
    char dev_clean[64] = {};
    sanitize_inline_text(dev_clean, sizeof(dev_clean), raw_dev);

    const char *session_key = cfg.openclaw_session_key[0] ? cfg.openclaw_session_key : "main";
    const cJSON *j_ev_sess = cJSON_GetObjectItemCaseSensitive(ev, "session_key");
    if (!cJSON_IsString(j_ev_sess)) j_ev_sess = cJSON_GetObjectItemCaseSensitive(ev, "sessionKey");
    if (cJSON_IsString(j_ev_sess) && j_ev_sess->valuestring && j_ev_sess->valuestring[0] != '\0') {
        session_key = j_ev_sess->valuestring;
    }

    // Sized for a full 1024-byte custom quick-action prompt plus the node/device/action/location header.
    static constexpr size_t MSG_CAP = 1536;
    char *msg = static_cast<char *>(heap_caps_malloc(MSG_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (msg == nullptr) {
        msg = static_cast<char *>(malloc(MSG_CAP));
    }
    if (msg == nullptr) {
        cJSON_Delete(ev);
        return nullptr;
    }
    msg[0] = '\0';

    bool should_emit = true;
    if (strcmp(event_name, "touch.answer") == 0) {
        const cJSON *j_status = cJSON_GetObjectItemCaseSensitive(ev, "status");
        const char *status_s = (cJSON_IsString(j_status) && j_status->valuestring) ? j_status->valuestring : "";
        if (strcmp(status_s, "answered") != 0) {
            should_emit = false;
        } else {
            const cJSON *j_req = cJSON_GetObjectItemCaseSensitive(ev, "request_id");
            const cJSON *j_sel = cJSON_GetObjectItemCaseSensitive(ev, "selected");
            const cJSON *j_prm = cJSON_GetObjectItemCaseSensitive(ev, "prompt");
            char sel_clean[64] = {};
            char prm_clean[192] = {};
            sanitize_inline_text(sel_clean, sizeof(sel_clean),
                                 (cJSON_IsString(j_sel) && j_sel->valuestring) ? j_sel->valuestring : "");
            sanitize_inline_text(prm_clean, sizeof(prm_clean),
                                 (cJSON_IsString(j_prm) && j_prm->valuestring) ? j_prm->valuestring : "");
            snprintf(msg, MSG_CAP,
                     "[WG1200 touch.answer] node=%s device=\"%s\" request_id=\"%s\" selected=\"%s\" prompt=\"%s\"",
                     node_id,
                     dev_clean,
                     (cJSON_IsString(j_req) && j_req->valuestring) ? j_req->valuestring : "",
                     sel_clean,
                     prm_clean);
        }
    } else if (strcmp(event_name, "weather.threshold") == 0) {
        const cJSON *j_kind = cJSON_GetObjectItemCaseSensitive(ev, "kind");
        const char *kind = (cJSON_IsString(j_kind) && j_kind->valuestring) ? j_kind->valuestring : "unknown";
        const char *metric = kind;
        double val = 0.0;
        double thr = 0.0;
        if (strcmp(kind, "wind_gust_high") == 0) {
            metric = "wind_gust_ms";
            const cJSON *jv = cJSON_GetObjectItemCaseSensitive(ev, "value_ms");
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(ev, "threshold_ms");
            if (cJSON_IsNumber(jv)) val = jv->valuedouble;
            if (cJSON_IsNumber(jt)) thr = jt->valuedouble;
        } else if (strcmp(kind, "rain_rate_high") == 0) {
            metric = "rain_rate_mmh";
            const cJSON *jv = cJSON_GetObjectItemCaseSensitive(ev, "value_mmh");
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(ev, "threshold_mmh");
            if (cJSON_IsNumber(jv)) val = jv->valuedouble;
            if (cJSON_IsNumber(jt)) thr = jt->valuedouble;
        } else if (strcmp(kind, "pressure_rapid_drop") == 0) {
            metric = "pressure_drop_hpa";
            const cJSON *jv = cJSON_GetObjectItemCaseSensitive(ev, "drop_hpa");
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(ev, "threshold_hpa");
            if (cJSON_IsNumber(jv)) val = jv->valuedouble;
            if (cJSON_IsNumber(jt)) thr = jt->valuedouble;
        }
        snprintf(msg, MSG_CAP,
                 "[WG1200 weather.threshold] node=%s device=\"%s\" metric=\"%s\" value=%.2f threshold=%.2f",
                 node_id, dev_clean, metric, val, thr);
    } else if (strcmp(event_name, "ui.quick_action") == 0) {
        const cJSON *j_act = cJSON_GetObjectItemCaseSensitive(ev, "action");
        const cJSON *j_prm = cJSON_GetObjectItemCaseSensitive(ev, "prompt");
        const char *act = (cJSON_IsString(j_act) && j_act->valuestring) ? j_act->valuestring : "unknown";
        const char *prompt_src = (cJSON_IsString(j_prm) && j_prm->valuestring && j_prm->valuestring[0] != '\0')
                                     ? j_prm->valuestring
                                     : nullptr;

        char loc_ctx[160] = {};
        if (strcmp(act, "weather_brief") == 0) {
            StationLocation loc = get_station_location();
            size_t pos = 0;
            if (loc.address[0] != '\0') {
                char addr_clean[64] = {};
                sanitize_inline_text(addr_clean, sizeof(addr_clean), loc.address);
                pos += snprintf(loc_ctx + pos, sizeof(loc_ctx) - pos, " location=\"%s\"", addr_clean);
            }
            if (loc.has_coords && pos + 32 < sizeof(loc_ctx)) {
                pos += snprintf(loc_ctx + pos, sizeof(loc_ctx) - pos, " lat=%.4f lon=%.4f", loc.lat, loc.lon);
            }
            if (loc.h3_cell[0] != '\0' && pos + 24 < sizeof(loc_ctx)) {
                pos += snprintf(loc_ctx + pos, sizeof(loc_ctx) - pos, " h3=\"%s\"", loc.h3_cell);
            }
            if (prompt_src == nullptr) {
                prompt_src =
                    "Query WeatherXM FACT MCP (weatherxm-fact get_best_forecast_model) for the top forecast model at this location, "
                    "fetch the next 24h forecast for that winning model from Open-Meteo or Meteoblue, compare briefly with live weather.read, "
                    "and render a concise forecast card on this WG1200 via display.show_card naming the winning FACT model.";
            }
        }

        // Heap (PSRAM-first) buffer: custom Web Console prompts may be up to 1024 bytes and must reach
        // the agent in full, not truncated at the old 383-char stack buffer.
        static constexpr size_t PRM_CAP = 1025;
        char *prm_clean = nullptr;
        if (prompt_src != nullptr) {
            prm_clean = static_cast<char *>(heap_caps_malloc(PRM_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (prm_clean == nullptr) prm_clean = static_cast<char *>(malloc(PRM_CAP));
        }
        if (prm_clean != nullptr) {
            sanitize_inline_text(prm_clean, PRM_CAP, prompt_src);
            snprintf(msg, MSG_CAP,
                     "[WG1200 ui.quick_action] node=%s device=\"%s\" action=\"%s\"%s prompt=\"%s\"",
                     node_id, dev_clean, act, loc_ctx, prm_clean);
            free(prm_clean);
        } else {
            snprintf(msg, MSG_CAP,
                     "[WG1200 ui.quick_action] node=%s device=\"%s\" action=\"%s\"%s",
                     node_id, dev_clean, act, loc_ctx);
        }
    } else {
        snprintf(msg, MSG_CAP, "[WG1200 %s] node=%s device=\"%s\"", event_name, node_id, dev_clean);
    }

    char *out_str = nullptr;
    if (should_emit && msg[0] != '\0') {
        cJSON *oc_params = cJSON_CreateObject();
        cJSON *payload = cJSON_CreateObject();
        if (oc_params != nullptr && payload != nullptr) {
            cJSON_AddStringToObject(oc_params, "event", "agent.request");
            cJSON_AddStringToObject(payload, "message", msg);
            cJSON_AddStringToObject(payload, "sessionKey", session_key);
            cJSON_AddBoolToObject(payload, "deliver", true);
            cJSON_AddItemToObject(oc_params, "payload", payload);
            out_str = cJSON_PrintUnformatted(oc_params);
            cJSON_Delete(oc_params);
        } else {
            if (oc_params) cJSON_Delete(oc_params);
            if (payload) cJSON_Delete(payload);
        }
    }

    free(msg);
    cJSON_Delete(ev);
    return out_str;
}

static void ai_cmd_worker_task(void *arg) {
    (void)arg;
    WorkItem item = {};
    for (;;) {
        if (xQueueReceive(g_worker_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (item.kind == WorkKind::CLOUD_RX_MSG) {
            if (item.json_str != nullptr) {
                handle_cloud_bridge_message_on_worker(item.json_str);
                free(item.json_str);
                item.json_str = nullptr;
            }
        } else if (item.kind == WorkKind::OUTBOUND_EVENT) {
            if (strcmp(item.event_name, "__cloud_hello") == 0) {
                lock_transport();
                send_cloud_hello_locked();
                unlock_transport();
            } else if (item.json_str != nullptr) {
                // Build OpenClaw node.event(agent.request) params so Gateway wakes an agent turn
                char *oc_params_str = build_openclaw_agent_request_params(item.event_name, item.json_str);

                // Build Cloud Bridge node.event envelope: {"type":"node.event","event":"<name>","payload":<raw>}
                cJSON *cld_env = cJSON_CreateObject();
                cJSON_AddStringToObject(cld_env, "type", "node.event");
                cJSON_AddStringToObject(cld_env, "event", item.event_name);
                cJSON_AddRawToObject(cld_env, "payload", item.json_str);
                char *cld_str = cJSON_PrintUnformatted(cld_env);
                cJSON_Delete(cld_env);

                lock_transport();
                if (oc_params_str != nullptr && g_oc_node != nullptr &&
                    esp_openclaw_node_get_connection_id(g_oc_node) != 0) {
                    esp_err_t qerr = esp_openclaw_node_gateway_request(
                        g_oc_node,
                        "node.event",
                        oc_params_str,
                        openclaw_agent_request_res_cb,
                        nullptr);
                    if (qerr != ESP_OK) {
                        ESP_LOGW(TAG, "Failed to queue OpenClaw agent.request (%s): %s",
                                 item.event_name, esp_err_to_name(qerr));
                    } else {
                        ESP_LOGI(TAG, "Sent OpenClaw agent.request for %s", item.event_name);
                    }
                }
                if (cld_str != nullptr && g_cloud_ws != nullptr &&
                    esp_websocket_client_is_connected(g_cloud_ws)) {
                    esp_websocket_client_send_text(
                        g_cloud_ws, cld_str, (int)strlen(cld_str), pdMS_TO_TICKS(3000));
                }
                unlock_transport();

                if (oc_params_str != nullptr) free(oc_params_str);
                if (cld_str != nullptr) free(cld_str);
                free(item.json_str);
                item.json_str = nullptr;
            }
        } else if (item.kind == WorkKind::ASK_ASYNC_COMPLETE) {
            if (item.ask_cb != nullptr) {
                item.ask_cb(item.ask_json, item.ask_ctx);
                item.ask_json = nullptr;
            } else if (item.ask_json != nullptr) {
                cJSON_Delete(item.ask_json);
                item.ask_json = nullptr;
            }
        } else if (item.kind == WorkKind::UI_VISIBILITY_SYNC) {
#ifndef CONFIG_SCREENLESS
            lv_port_sem_take();
            UiViewSniffer::sync_ai_button_visibility();
            lv_port_sem_give();
#endif
        } else if (item.kind == WorkKind::CLOUD_PAIR_REQUEST) {
            // Blocking HTTPS, so it runs here and never on the LVGL task. On success
            // initiate_cloud_pairing() has already drawn the code/QR/countdown overlay.
            const char *notice = nullptr;
            if (g_ota_active.load(std::memory_order_relaxed)) {
                notice = "Updating firmware. Try Connect AI again in a few minutes.";
            } else if (!Wifi::is_connected()) {
                notice = "No Wi-Fi. Connect the WG1200 to Wi-Fi, then tap Connect AI again.";
            } else {
                cJSON *res = initiate_cloud_pairing();
                const cJSON *ok = res ? cJSON_GetObjectItemCaseSensitive(res, "ok") : nullptr;
                if (!cJSON_IsTrue(ok)) {
                    const cJSON *err = res ? cJSON_GetObjectItemCaseSensitive(res, "error") : nullptr;
                    ESP_LOGW(TAG, "Touchscreen Connect AI failed: %s",
                             cJSON_IsString(err) ? err->valuestring : "unknown");
                    notice = "Couldn't get a code. Check the internet connection and try again.";
                }
                if (res != nullptr) cJSON_Delete(res);
            }
            g_cloud_pair_request_pending.store(false);
#ifndef CONFIG_SCREENLESS
            if (notice != nullptr) show_toast_banner(notice, 0xDC9A0E, 6000);
#else
            (void)notice;
#endif
        }
    }
}

// ============================================================================
// 8. Quick Action Drawer, Autonomous Weather Thresholds & DRAM Supervisor Task
// ============================================================================

#ifndef CONFIG_SCREENLESS
static lv_obj_t *g_drawer_modal = nullptr;

static void close_drawer_locked() {
    if (g_drawer_modal != nullptr) {
        lv_obj_del(g_drawer_modal);
        g_drawer_modal = nullptr;
    }
}

static void drawer_close_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    close_drawer_locked();
}

static void drawer_action_btn_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    const char *act = static_cast<const char *>(lv_event_get_user_data(e));
    enqueue_buzzer(40, 1, 40);
    close_drawer_locked();

    if (act != nullptr && strcmp(act, "clear") == 0) {
        destroy_overlay_locked();
        destroy_toast_locked();
        return;
    }

    if (act != nullptr) {
        cJSON *ev = cJSON_CreateObject();
        cJSON_AddStringToObject(ev, "action", act);
        cJSON_AddStringToObject(ev, "source", "lcd_drawer");
        cJSON_AddItemToObject(ev, "weather", action_weather_read());
        enqueue_outbound_ai_event("ui.quick_action", ev);
        cJSON_Delete(ev);
    }
}
#endif

void open_quick_action_drawer() {
#ifndef CONFIG_SCREENLESS
    if (!is_active()) return;

    Backlight::turn_screen_on(BACKLIGHT_WAKE_PROGRAMMATIC);
    lv_port_sem_take();
    close_drawer_locked();

    lv_obj_t *top = lv_layer_top();
    g_drawer_modal = lv_obj_create(top);
    lv_obj_set_size(g_drawer_modal, LCD_WIDTH, LCD_HEIGHT);
    lv_obj_center(g_drawer_modal);
    lv_obj_set_style_bg_color(g_drawer_modal, lv_color_hex(0x0B0F19), 0);
    lv_obj_set_style_bg_opa(g_drawer_modal, LV_OPA_90, 0);
    lv_obj_set_style_border_width(g_drawer_modal, 0, 0);
    lv_obj_set_style_radius(g_drawer_modal, 0, 0);
    lv_obj_set_style_pad_all(g_drawer_modal, 22, 0);
    lv_obj_clear_flag(g_drawer_modal, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(g_drawer_modal);
    lv_obj_align(hdr, LV_ALIGN_TOP_LEFT, 4, 4);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x00D5FF), 0);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_22, 0);
    lv_label_set_text(hdr, "AI Quick Actions");

    lv_obj_t *close_btn = lv_btn_create(g_drawer_modal);
    lv_obj_set_size(close_btn, 44, 44);
    lv_obj_align(close_btn, LV_ALIGN_TOP_RIGHT, 0, -4);
    lv_obj_set_style_bg_color(close_btn, lv_color_hex(0x16242F), 0);
    lv_obj_set_style_border_color(close_btn, lv_color_hex(0x243540), 0);
    lv_obj_set_style_border_width(close_btn, 1, 0);
    lv_obj_set_style_radius(close_btn, 22, 0);
    lv_obj_add_event_cb(close_btn, drawer_close_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *cl = lv_label_create(close_btn);
    lv_obj_set_style_text_color(cl, lv_color_hex(0xE6EDF3), 0);
    lv_label_set_text(cl, LV_SYMBOL_CLOSE);
    lv_obj_center(cl);

    struct ActionDef {
        const char *id;
        const char *label;
        uint32_t bg;
        uint32_t border;
        uint32_t fg;
    };
    static const ActionDef kActions[4] = {
        {"weather_brief", "AI Forecast", 0x2F74DC, 0x317AE8, 0xFFFFFF},
        {"yard_camera", "Show LAN Camera", 0x0D3A31, 0x1E8E5A, 0xFFFFFF},
        {"smart_home_check", "Smart-Home Check", 0x2A2440, 0x7B5AD1, 0xFFFFFF},
        {"clear", "Clear AI Overlay", 0x152236, 0x223B61, 0xFFFFFF},
    };

    lv_obj_t *grid = lv_obj_create(g_drawer_modal);
    lv_obj_set_size(grid, 436, 360);
    lv_obj_align(grid, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(grid, 0, 0);
    lv_obj_set_style_pad_all(grid, 0, 0);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(grid, 12, 0);
    lv_obj_clear_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < 4; ++i) {
        lv_obj_t *btn = lv_btn_create(grid);
        lv_obj_set_size(btn, 436, 78);
        lv_obj_set_style_bg_color(btn, lv_color_hex(kActions[i].bg), 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(kActions[i].border), 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_add_event_cb(btn, drawer_action_btn_cb, LV_EVENT_CLICKED,
                            const_cast<char *>(kActions[i].id));

        lv_obj_t *lbl = lv_label_create(btn);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(kActions[i].fg), 0);
        lv_label_set_text(lbl, kActions[i].label);
        lv_obj_center(lbl);
    }

    lv_port_sem_give();
#endif
}

cJSON *trigger_quick_action(const char *action_id, const char *custom_prompt) {
    if (action_id == nullptr || action_id[0] == '\0') {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "missing_action");
        return err;
    }

    if (strcmp(action_id, "clear") == 0) {
        return action_display_clear();
    }

    // Normalize legacy web UI button IDs to canonical AI action IDs
    const char *canonical = action_id;
    if (strcmp(action_id, "forecast") == 0) canonical = "weather_brief";
    else if (strcmp(action_id, "camera") == 0) canonical = "yard_camera";
    else if (strcmp(action_id, "radar") == 0) canonical = "smart_home_check";

    Config cfg = get_config();
    if (strcmp(canonical, "yard_camera") == 0 &&
        cfg.lan_bridge_enabled && cfg.default_camera_url[0] != '\0') {
        cJSON *snap_res = action_lan_camera_snapshot(nullptr);
        cJSON_Delete(snap_res);
    }

    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "action", canonical);
    if (custom_prompt != nullptr && custom_prompt[0] != '\0') {
        cJSON_AddStringToObject(ev, "prompt", custom_prompt);
    }
    cJSON_AddItemToObject(ev, "weather", action_weather_read());
    enqueue_outbound_ai_event("ui.quick_action", ev);
    cJSON_Delete(ev);

#ifndef CONFIG_SCREENLESS
    char toast_msg[96] = {};
    snprintf(toast_msg, sizeof(toast_msg), "Sent '%s' to AI Assistant", canonical);
    show_toast_banner(toast_msg, 0x38BDF8, 3500);
#endif

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "action", canonical);
    return res;
}

void on_weather_observation(float wind_gust_ms, float rain_rate_mmh, float pressure_hpa) {
    if (!is_active()) return;

    Config cfg = get_config();
    int64_t now_sec = (int64_t)Utils::get_tick_sec();

    // 1. High wind gust alert (15-min cooldown)
    if (cfg.wind_gust_ms_threshold > 0.0f &&
        std::isfinite(wind_gust_ms) &&
        wind_gust_ms >= cfg.wind_gust_ms_threshold &&
        (g_last_gust_alert_sec == 0 || (now_sec - g_last_gust_alert_sec) >= 900)) {
        g_last_gust_alert_sec = now_sec;
        cJSON *ev = cJSON_CreateObject();
        cJSON_AddStringToObject(ev, "kind", "wind_gust_high");
        cJSON_AddNumberToObject(ev, "value_ms", wind_gust_ms);
        cJSON_AddNumberToObject(ev, "threshold_ms", cfg.wind_gust_ms_threshold);
        enqueue_outbound_ai_event("weather.threshold", ev);
        cJSON_Delete(ev);
    }

    // 2. Heavy rain rate alert (15-min cooldown)
    if (cfg.rain_rate_mmh_threshold > 0.0f &&
        std::isfinite(rain_rate_mmh) &&
        rain_rate_mmh >= cfg.rain_rate_mmh_threshold &&
        (g_last_rain_alert_sec == 0 || (now_sec - g_last_rain_alert_sec) >= 900)) {
        g_last_rain_alert_sec = now_sec;
        cJSON *ev = cJSON_CreateObject();
        cJSON_AddStringToObject(ev, "kind", "rain_rate_high");
        cJSON_AddNumberToObject(ev, "value_mmh", rain_rate_mmh);
        cJSON_AddNumberToObject(ev, "threshold_mmh", cfg.rain_rate_mmh_threshold);
        enqueue_outbound_ai_event("weather.threshold", ev);
        cJSON_Delete(ev);
    }

    // 3. Rapid barometric pressure drop alert (rolling baseline, 30-min cooldown)
    if (std::isfinite(pressure_hpa) && pressure_hpa > 800.0f && pressure_hpa < 1100.0f) {
        if (std::isnan(g_baseline_pressure_hpa) || (now_sec - g_baseline_pressure_ts) > 10800) {
            g_baseline_pressure_hpa = pressure_hpa;
            g_baseline_pressure_ts = now_sec;
        } else if (pressure_hpa > g_baseline_pressure_hpa) {
            g_baseline_pressure_hpa = pressure_hpa;
            g_baseline_pressure_ts = now_sec;
        } else if (cfg.pressure_drop_hpa_threshold > 0.0f &&
                   (g_baseline_pressure_hpa - pressure_hpa) >= cfg.pressure_drop_hpa_threshold &&
                   (g_last_press_alert_sec == 0 || (now_sec - g_last_press_alert_sec) >= 1800)) {
            g_last_press_alert_sec = now_sec;
            cJSON *ev = cJSON_CreateObject();
            cJSON_AddStringToObject(ev, "kind", "pressure_rapid_drop");
            cJSON_AddNumberToObject(ev, "drop_hpa", g_baseline_pressure_hpa - pressure_hpa);
            cJSON_AddNumberToObject(ev, "threshold_hpa", cfg.pressure_drop_hpa_threshold);
            cJSON_AddNumberToObject(ev, "current_hpa", pressure_hpa);
            enqueue_outbound_ai_event("weather.threshold", ev);
            cJSON_Delete(ev);
            g_baseline_pressure_hpa = pressure_hpa;
            g_baseline_pressure_ts = now_sec;
        }
    }
}

// Internal DRAM static stack for ai_supervisor_task so NVS flash writes never execute on PSRAM stack
static StackType_t s_sup_stack[6144];
static StaticTask_t s_sup_tcb;

static bool persist_cloud_credentials(const char *token, bool paired) {
    if (!token || strlen(token) > 64 || strchr(token, '\r') || strchr(token, '\n') ||
        !g_cloud_commit_mutex || !g_cloud_commit_done || !g_sup_task_handle) return false;
    if (xSemaphoreTake(g_cloud_commit_mutex, CLOUD_COMMIT_TIMEOUT_TICKS) != pdTRUE) {
        ESP_LOGE(TAG, "Cloud credential commit: another commit is still in progress");
        return false;
    }
    // A request that timed out earlier may have been completed afterwards; discard its signal.
    xSemaphoreTake(g_cloud_commit_done, 0);
    portENTER_CRITICAL(&g_cloud_commit_slot_mux);
    snprintf(g_cloud_commit_token, sizeof(g_cloud_commit_token), "%s", token);
    g_cloud_commit_paired = paired;
    const uint32_t seq = ++g_cloud_commit_seq;
    portEXIT_CRITICAL(&g_cloud_commit_slot_mux);
    g_cloud_commit_pending.store(true);
    wake_supervisor();

    bool answered = false;
    esp_err_t result = ESP_ERR_TIMEOUT;
    TimeOut_t wait_state;
    TickType_t remaining = CLOUD_COMMIT_TIMEOUT_TICKS;
    vTaskSetTimeOutState(&wait_state);
    while (xSemaphoreTake(g_cloud_commit_done, remaining) == pdTRUE) {
        portENTER_CRITICAL(&g_cloud_commit_slot_mux);
        answered = (g_cloud_commit_done_seq == seq);
        result = g_cloud_commit_result;
        portEXIT_CRITICAL(&g_cloud_commit_slot_mux);
        if (answered || xTaskCheckForTimeOut(&wait_state, &remaining) == pdTRUE) {
            break;
        }
    }
    if (!answered) {
        // Withdraw the request if the supervisor has not picked it up. If it already has, the
        // write may still land; either way the caller is told it failed and must not assume
        // the new credentials are stored.
        bool withdrawn = g_cloud_commit_pending.exchange(false);
        ESP_LOGE(TAG, "Cloud credential commit timed out after %u ms (%s)",
                 (unsigned)pdTICKS_TO_MS(CLOUD_COMMIT_TIMEOUT_TICKS),
                 withdrawn ? "withdrawn" : "supervisor still writing");
    }
    xSemaphoreGive(g_cloud_commit_mutex);
    return answered && result == ESP_OK;
}

static void ai_supervisor_task(void *arg) {
    (void)arg;
    int64_t wifi_up_since_ms = 0;

    for (;;) {
        if (g_cloud_commit_pending.exchange(false)) {
            char token[sizeof(g_cloud_commit_token)];
            portENTER_CRITICAL(&g_cloud_commit_slot_mux);
            memcpy(token, g_cloud_commit_token, sizeof(token));
            const bool paired = g_cloud_commit_paired;
            const uint32_t seq = g_cloud_commit_seq;
            portEXIT_CRITICAL(&g_cloud_commit_slot_mux);
            nvs_handle_t h = 0;
            esp_err_t e = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
            if (e == ESP_OK) {
                e = nvs_set_str(h, "cld_tok", token);
                if (e == ESP_OK) e = nvs_set_u8(h, "cld_paired", paired ? 1 : 0);
                if (e == ESP_OK) e = nvs_commit(h);
                nvs_close(h);
            }
            portENTER_CRITICAL(&g_cloud_commit_slot_mux);
            g_cloud_commit_result = e;
            g_cloud_commit_done_seq = seq;
            portEXIT_CRITICAL(&g_cloud_commit_slot_mux);
            xSemaphoreGive(g_cloud_commit_done);
        }
        if (g_cloud_paired_migration_pending.exchange(false)) {
            // Persist the 0.9.1 -> 0.9.3 pairing carried over at boot. Only an absent key is
            // written, so a pair or unpair committed since boot is never overwritten. On
            // failure the key stays absent and the next boot migrates again.
            nvs_handle_t h = 0;
            esp_err_t e = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
            if (e == ESP_OK) {
                uint8_t existing = 0;
                e = nvs_get_u8(h, "cld_paired", &existing);
                if (e == ESP_ERR_NVS_NOT_FOUND) {
                    e = nvs_set_u8(h, "cld_paired", 1);
                    if (e == ESP_OK) e = nvs_commit(h);
                    if (e == ESP_OK) ESP_LOGI(TAG, "Cloud AI pairing migration persisted (cld_paired=1)");
                }
                nvs_close(h);
            }
            if (e != ESP_OK) {
                ESP_LOGW(TAG, "Cloud AI pairing migration not persisted (%s), will retry next boot",
                         esp_err_to_name(e));
            }
        }
        // 1. Always commit pending NVS configuration writes first on our internal DRAM stack
        if (g_nvs_save_pending.exchange(false, std::memory_order_relaxed)) {
            save_config_to_nvs_on_dram_stack();
        }

        bool ota = g_ota_active.load(std::memory_order_relaxed);
        bool need_oc_reconn = g_oc_needs_reconnect.exchange(false, std::memory_order_relaxed);
        bool need_cloud_reconn = g_cloud_needs_reconnect.exchange(false, std::memory_order_relaxed);

        if (ota) {
            rebuild_openclaw_node_if_needed();
            stop_cloud_bridge_ws();
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
            continue;
        }

        if (need_oc_reconn) {
            rebuild_openclaw_node_if_needed();
        }
        if (need_cloud_reconn) {
            stop_cloud_bridge_ws();
            g_cloud_last_reconnect_ms = 0;
            g_cloud_backoff_ms = 8000;
            g_cloud_disconnected.store(false);
        }

        // 2. Zero-overhead idle sleep when neither OpenClaw nor Cloud Bridge is enabled
        lock_transport();
        bool any_transport = (g_oc_node != nullptr || g_cloud_ws != nullptr);
        unlock_transport();

        if (!is_active() && !any_transport) {
            if (!g_cloud_commit_pending.load() && !g_nvs_save_pending.load(std::memory_order_relaxed) &&
                !g_oc_needs_reconnect.load(std::memory_order_relaxed) &&
                !g_cloud_needs_reconnect.load(std::memory_order_relaxed)) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
            continue;
        }

        // 3. Track Wi-Fi readiness & enforce 6s settle window so WeatherXM MQTT connects first
        int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (!Wifi::is_connected()) {
            wifi_up_since_ms = 0;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
            continue;
        }
        if (wifi_up_since_ms == 0) {
            wifi_up_since_ms = now_ms;
        }
        if ((now_ms - wifi_up_since_ms) < 6000LL) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }

        Config cfg = get_config();

        // 4. Manage OpenClaw Node connection
        if (cfg.openclaw_enabled) {
            lock_transport();
            bool need_create = (g_oc_node == nullptr);
            unlock_transport();
            if (need_create) {
                rebuild_openclaw_node_if_needed();
            }

            RuntimeStatus st = get_runtime_status();
            lock_transport();
            // Self-heal any stale connected flag if the underlying transport has no live connection
            if (g_oc_node != nullptr && st.openclaw_connected &&
                esp_openclaw_node_get_connection_id(g_oc_node) == 0) {
                lock_state();
                g_status.openclaw_connected = false;
                if (strcmp(g_status.openclaw_state, "connected") == 0) {
                    snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "ready_idle");
                }
                unlock_state();
                st.openclaw_connected = false;
            }
            if (g_oc_node != nullptr && !st.openclaw_connected && !st.openclaw_connecting &&
                (g_oc_last_connect_attempt_ms == 0 || (now_ms - g_oc_last_connect_attempt_ms) >= 10000LL)) {
                g_oc_last_connect_attempt_ms = now_ms;
                esp_openclaw_node_connect_request_t req = {};
                bool can_req = false;
                bool has_saved = esp_openclaw_node_has_saved_session(g_oc_node);
                bool saved_uri_matches = false;
                if (has_saved) {
                    if (cfg.openclaw_gw_uri[0] == '\0') {
                        saved_uri_matches = true;
                    } else {
                        char *saved_uri = esp_openclaw_node_dup_gateway_uri(g_oc_node);
                        if (saved_uri != nullptr) {
                            saved_uri_matches = (strcmp(saved_uri, cfg.openclaw_gw_uri) == 0);
                            free(saved_uri);
                        }
                    }
                }
                bool force_explicit = g_oc_force_explicit_auth.load(std::memory_order_relaxed);

                if (cfg.openclaw_setup_code[0] != '\0') {
                    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SETUP_CODE;
                    req.value = cfg.openclaw_setup_code;
                    can_req = true;
                } else if (has_saved && saved_uri_matches && !force_explicit) {
                    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SAVED_SESSION;
                    can_req = true;
                } else if (cfg.openclaw_gw_uri[0] != '\0') {
                    if (cfg.openclaw_gw_token[0] != '\0') {
                        req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_GATEWAY_TOKEN;
                        req.gateway_uri = cfg.openclaw_gw_uri;
                        req.value = cfg.openclaw_gw_token;
                    } else {
                        req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_NO_AUTH;
                        req.gateway_uri = cfg.openclaw_gw_uri;
                    }
                    can_req = true;
                } else if (has_saved) {
                    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SAVED_SESSION;
                    can_req = true;
                }

                if (can_req) {
                    if (esp_openclaw_node_request_connect(g_oc_node, &req) == ESP_OK) {
                        lock_state();
                        g_status.openclaw_connecting = true;
                        snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "connecting");
                        unlock_state();
                    }
                }
            }
            unlock_transport();
        } else {
            lock_transport();
            bool has_oc = (g_oc_node != nullptr);
            unlock_transport();
            if (has_oc) {
                rebuild_openclaw_node_if_needed();
            }
        }

        lock_state();
        bool pair_expired = g_status.cloud_pair_expires_at && g_status.cloud_pair_expires_at <= (uint32_t)time(NULL);
        bool ephemeral_expired = pair_expired && g_cloud_pending_token[0];
        if (pair_expired) {
            g_status.cloud_pair_code[0] = 0;
            g_status.cloud_pair_expires_at = 0;
            g_cloud_pending_token[0] = 0;
        }
        unlock_state();
        if (ephemeral_expired) {
            stop_cloud_bridge_ws();
            g_cloud_disconnected.store(false);
            g_cloud_last_reconnect_ms = 0;
        }
        // The supervisor owns retries; the WS library must not reconnect independently.
        if (g_cloud_disconnected.exchange(false) && !need_cloud_reconn) {
            stop_cloud_bridge_ws();
            g_cloud_disconnected.store(false);
            g_cloud_retry_ms = esp_random() % (g_cloud_backoff_ms + 1);
            g_cloud_backoff_ms = g_cloud_backoff_ms >= 30000 ? 60000 : g_cloud_backoff_ms * 2;
            g_cloud_last_reconnect_ms = now_ms;
        }
        if (get_runtime_status().cloud_bridge_connected) g_cloud_backoff_ms = 8000;
        // 5. Manage Layer 2 Cloud Bridge WebSocket
        if (cfg.cloud_bridge_enabled) {
            lock_transport();
            bool has_ws = (g_cloud_ws != nullptr && g_cloud_ws_started);
            unlock_transport();
            if (!has_ws && (g_cloud_last_reconnect_ms == 0 || (now_ms - g_cloud_last_reconnect_ms) >= g_cloud_retry_ms)) {
                g_cloud_last_reconnect_ms = now_ms;
                start_cloud_bridge_ws_if_needed();
                g_cloud_retry_ms = esp_random() % (g_cloud_backoff_ms + 1);
                lock_transport();
                bool started = g_cloud_ws != nullptr;
                unlock_transport();
                if (!started) g_cloud_backoff_ms = g_cloud_backoff_ms >= 30000 ? 60000 : g_cloud_backoff_ms * 2;
            }
        } else {
            lock_transport();
            bool has_ws = (g_cloud_ws != nullptr);
            unlock_transport();
            if (has_ws) {
                stop_cloud_bridge_ws();
            }
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
    }
}

// ============================================================================
// 9. Zero-CLI Web Console Configuration, Cloud Pairing & Module Init
// ============================================================================

cJSON *get_config_json() {
    Config cfg = get_config();
    RuntimeStatus st = get_runtime_status();
    const bool oc_connected = st.openclaw_connected && (strcmp(st.openclaw_state, "connected") == 0);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "gateway_id", MdnsDiscovery::get_stable_gateway_id());
    cJSON_AddStringToObject(root, "firmware", APP_VERSION);

    cJSON_AddBoolToObject(root, "openclaw_enabled", cfg.openclaw_enabled);
    cJSON_AddStringToObject(root, "openclaw_gw_uri", cfg.openclaw_gw_uri);
    cJSON_AddStringToObject(root, "openclaw_session_key", cfg.openclaw_session_key[0] ? cfg.openclaw_session_key : "main");
    cJSON_AddBoolToObject(root, "openclaw_has_setup_code", cfg.openclaw_setup_code[0] != '\0');
    cJSON_AddBoolToObject(root, "openclaw_has_token", cfg.openclaw_gw_token[0] != '\0');
    cJSON_AddBoolToObject(root, "openclaw_connected", oc_connected);
    cJSON_AddStringToObject(root, "openclaw_state", st.openclaw_state);
    cJSON_AddStringToObject(root, "openclaw_device_id", st.openclaw_device_id);

    cJSON_AddBoolToObject(root, "lan_bridge_enabled", cfg.lan_bridge_enabled);
    cJSON_AddStringToObject(root, "default_camera_url", cfg.default_camera_url);

    cJSON_AddBoolToObject(root, "cloud_bridge_enabled", cfg.cloud_bridge_enabled);
    cJSON_AddStringToObject(root, "cloud_bridge_url", cfg.cloud_bridge_url);
    cJSON_AddBoolToObject(root, "cloud_paired", cfg.cloud_paired);
    cJSON_AddBoolToObject(root, "cloud_bridge_connected", st.cloud_bridge_connected);
    cJSON_AddStringToObject(root, "cloud_pair_code", st.cloud_pair_code);
    cJSON_AddNumberToObject(root, "cloud_pair_expires_at", st.cloud_pair_expires_at);
    // Connected AI Assistants roster (last bridge snapshot). Names are untrusted: escape in the UI.
    cJSON *clients = cJSON_AddArrayToObject(root, "cloud_clients");
    lock_state();
    const bool clients_synced = g_cloud_clients_synced;
    for (uint8_t i = 0; clients != nullptr && i < g_cloud_client_count && i < kMaxCloudClients; ++i) {
        const CloudClientInfo &c = g_cloud_clients[i];
        cJSON *o = cJSON_CreateObject();
        if (o == nullptr) break;
        cJSON_AddStringToObject(o, "id", c.id);
        cJSON_AddStringToObject(o, "name", c.name);
        cJSON_AddStringToObject(o, "kind", c.kind);
        cJSON_AddNumberToObject(o, "created_at", c.created_at);
        cJSON_AddNumberToObject(o, "last_used_at", c.last_used_at);
        cJSON_AddItemToArray(clients, o);
    }
    unlock_state();
    cJSON_AddBoolToObject(root, "cloud_clients_synced", clients_synced);

    cJSON_AddNumberToObject(root, "wind_gust_ms_threshold", cfg.wind_gust_ms_threshold);
    cJSON_AddNumberToObject(root, "rain_rate_mmh_threshold", cfg.rain_rate_mmh_threshold);
    cJSON_AddNumberToObject(root, "pressure_drop_hpa_threshold", cfg.pressure_drop_hpa_threshold);

    cJSON_AddBoolToObject(root, "overlay_active", st.overlay_active);
    cJSON_AddStringToObject(root, "active_ask_request_id", st.active_ask_request_id);

    // Nested config + status view for Web Console UI compatibility
    cJSON *cfg_obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(cfg_obj, "openclaw_enabled", cfg.openclaw_enabled);
    cJSON_AddStringToObject(cfg_obj, "openclaw_uri", cfg.openclaw_gw_uri);
    cJSON_AddStringToObject(cfg_obj, "openclaw_gw_uri", cfg.openclaw_gw_uri);
    cJSON_AddStringToObject(cfg_obj, "openclaw_session_key", cfg.openclaw_session_key[0] ? cfg.openclaw_session_key : "main");
    cJSON_AddNumberToObject(cfg_obj, "gust_alert_threshold_ms", cfg.wind_gust_ms_threshold);
    cJSON_AddNumberToObject(cfg_obj, "rain_alert_threshold_mmh", cfg.rain_rate_mmh_threshold);
    cJSON_AddNumberToObject(cfg_obj, "pressure_drop_hpa_threshold", cfg.pressure_drop_hpa_threshold);
    cJSON_AddBoolToObject(cfg_obj, "cloud_bridge_enabled", cfg.cloud_bridge_enabled);
    cJSON_AddStringToObject(cfg_obj, "cloud_bridge_url", cfg.cloud_bridge_url);
    cJSON_AddBoolToObject(cfg_obj, "lan_bridge_enabled", cfg.lan_bridge_enabled);
    cJSON_AddStringToObject(cfg_obj, "default_camera_url", cfg.default_camera_url);
    cJSON_AddItemToObject(root, "config", cfg_obj);

    cJSON *st_obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(st_obj, "openclaw_paired", oc_connected);
    cJSON_AddBoolToObject(st_obj, "openclaw_connected", oc_connected);
    cJSON_AddStringToObject(st_obj, "openclaw_state_name", st.openclaw_state);
    cJSON_AddStringToObject(st_obj, "openclaw_device_id", st.openclaw_device_id);
    cJSON_AddBoolToObject(st_obj, "cloud_bridge_connected", st.cloud_bridge_connected);
    cJSON_AddStringToObject(st_obj, "cloud_pairing_code", st.cloud_pair_code);
    cJSON_AddBoolToObject(st_obj, "overlay_active", st.overlay_active);
    cJSON_AddItemToObject(root, "status", st_obj);
    return root;
}

cJSON *update_config_json(const cJSON *body, const char *query_str) {
    (void)query_str; // Never mutate credentials/toggles via URL query parameters

    if (!cJSON_IsObject(body)) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "invalid_json_body");
        return err;
    }

    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(body, "cloud_bridge_enabled");
    bool unpair = cJSON_IsFalse(enabled) || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "cloud_unpair"));
    if (unpair) {
        if (!persist_cloud_credentials("", false)) {
            cJSON *err = cJSON_CreateObject(); cJSON_AddBoolToObject(err, "ok", false);
            cJSON_AddStringToObject(err, "error", "nvs_commit_failed"); return err;
        }
        lock_transport();
        if (g_cloud_ws && esp_websocket_client_is_connected(g_cloud_ws)) {
            const char *wire = "{\"type\":\"device.unpair\"}";
            esp_websocket_client_send_text(g_cloud_ws, wire, strlen(wire), pdMS_TO_TICKS(2000));
        }
        unlock_transport();
        lock_state();
        g_cfg.cloud_device_token[0] = 0; g_cfg.cloud_paired = false;
        g_cfg.cloud_bridge_enabled = false; g_cloud_pending_token[0] = 0;
        g_status.cloud_pair_code[0] = 0; g_status.cloud_pair_expires_at = 0;
        clear_cloud_clients_locked();
        unlock_state();
        g_cloud_needs_reconnect.store(true);
    }
    lock_state();
    bool oc_conn_changed = false;
    bool oc_creds_updated = false;
    bool cloud_conn_changed = false;

    const cJSON *v = nullptr;
    v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_enabled");
    if (cJSON_IsBool(v)) {
        bool next_en = cJSON_IsTrue(v);
        if (next_en != g_cfg.openclaw_enabled) {
            oc_conn_changed = true;
        }
        g_cfg.openclaw_enabled = next_en;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_setup_code");
    if (!cJSON_IsString(v)) v = cJSON_GetObjectItemCaseSensitive(body, "setup_code");
    if (cJSON_IsString(v) && v->valuestring) {
        if (strcmp(v->valuestring, "__KEEP__") != 0) {
            if (strcmp(g_cfg.openclaw_setup_code, v->valuestring) != 0) {
                if (v->valuestring[0] != '\0') {
                    oc_creds_updated = true;
                    oc_conn_changed = true;
                }
            }
            snprintf(g_cfg.openclaw_setup_code, sizeof(g_cfg.openclaw_setup_code), "%s", v->valuestring);
        }
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_gw_uri");
    if (!cJSON_IsString(v)) v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_uri");
    if (cJSON_IsString(v) && v->valuestring) {
        const char *uri_str = v->valuestring;
        // Support pasting a Base64 OpenClaw setup code directly into the URI field
        if (uri_str[0] != '\0' &&
            strncmp(uri_str, "ws://", 5) != 0 &&
            strncmp(uri_str, "wss://", 6) != 0) {
            snprintf(g_cfg.openclaw_setup_code, sizeof(g_cfg.openclaw_setup_code), "%s", uri_str);
            g_cfg.openclaw_gw_uri[0] = '\0';
            oc_creds_updated = true;
            oc_conn_changed = true;
        } else {
            if (strcmp(g_cfg.openclaw_gw_uri, uri_str) != 0) {
                oc_creds_updated = true;
                oc_conn_changed = true;
            }
            snprintf(g_cfg.openclaw_gw_uri, sizeof(g_cfg.openclaw_gw_uri), "%s", uri_str);
        }
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_gw_token");
    if (!cJSON_IsString(v)) v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_token");
    if (cJSON_IsString(v) && v->valuestring) {
        if (strcmp(v->valuestring, "__KEEP__") != 0) {
            if (strcmp(g_cfg.openclaw_gw_token, v->valuestring) != 0) {
                oc_creds_updated = true;
                oc_conn_changed = true;
            }
            snprintf(g_cfg.openclaw_gw_token, sizeof(g_cfg.openclaw_gw_token), "%s", v->valuestring);
        }
    }
    if (oc_creds_updated) {
        g_oc_force_explicit_auth.store(true, std::memory_order_relaxed);
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_session_key");
    if (!cJSON_IsString(v)) v = cJSON_GetObjectItemCaseSensitive(body, "session_key");
    if (cJSON_IsString(v) && v->valuestring) {
        const char *sk = v->valuestring;
        while (*sk == ' ' || *sk == '\t') sk++;
        if (*sk == '\0') {
            snprintf(g_cfg.openclaw_session_key, sizeof(g_cfg.openclaw_session_key), "main");
        } else {
            snprintf(g_cfg.openclaw_session_key, sizeof(g_cfg.openclaw_session_key), "%s", sk);
        }
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "lan_bridge_enabled");
    if (cJSON_IsBool(v)) g_cfg.lan_bridge_enabled = cJSON_IsTrue(v);

    v = cJSON_GetObjectItemCaseSensitive(body, "default_camera_url");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_cfg.default_camera_url, sizeof(g_cfg.default_camera_url), "%s", v->valuestring);
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "cloud_bridge_enabled");
    if (cJSON_IsBool(v)) {
        bool next_cb = !unpair && cJSON_IsTrue(v);
        if (next_cb != g_cfg.cloud_bridge_enabled) {
            cloud_conn_changed = true;
        }
        g_cfg.cloud_bridge_enabled = next_cb;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "cloud_bridge_url");
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0] != '\0') {
        if (strcmp(g_cfg.cloud_bridge_url, v->valuestring) != 0) {
            cloud_conn_changed = true;
        }
        snprintf(g_cfg.cloud_bridge_url, sizeof(g_cfg.cloud_bridge_url), "%s", v->valuestring);
    }

    // Device credentials are bridge-owned, never imported from configuration JSON.

    v = cJSON_GetObjectItemCaseSensitive(body, "wind_gust_ms_threshold");
    if (!cJSON_IsNumber(v)) v = cJSON_GetObjectItemCaseSensitive(body, "gust_alert_threshold_ms");
    if (cJSON_IsNumber(v) && v->valuedouble >= 0.0) g_cfg.wind_gust_ms_threshold = (float)v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(body, "rain_rate_mmh_threshold");
    if (!cJSON_IsNumber(v)) v = cJSON_GetObjectItemCaseSensitive(body, "rain_alert_threshold_mmh");
    if (cJSON_IsNumber(v) && v->valuedouble >= 0.0) g_cfg.rain_rate_mmh_threshold = (float)v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(body, "pressure_drop_hpa_threshold");
    if (cJSON_IsNumber(v) && v->valuedouble >= 0.0) g_cfg.pressure_drop_hpa_threshold = (float)v->valuedouble;

    refresh_active_flag_locked();
    unlock_state();

    g_nvs_save_pending.store(true, std::memory_order_relaxed);
    if (oc_conn_changed) {
        g_oc_needs_reconnect.store(true, std::memory_order_relaxed);
    }
    if (cloud_conn_changed) {
        g_cloud_needs_reconnect.store(true, std::memory_order_relaxed);
    }
    wake_supervisor();
    enqueue_ui_visibility_sync();

    return get_config_json();
}

bool revoke_cloud_client(const char *session_id) {
    if (!is_valid_cloud_client_id(session_id)) return false;
    char wire[96];
    snprintf(wire, sizeof(wire), "{\"type\":\"bridge.revoke_client\",\"id\":\"%s\"}", session_id);
    bool sent = false;
    lock_transport();
    if (g_cloud_ws != nullptr && esp_websocket_client_is_connected(g_cloud_ws)) {
        sent = esp_websocket_client_send_text(g_cloud_ws, wire, (int)strlen(wire), pdMS_TO_TICKS(2000)) >= 0;
    }
    unlock_transport();
    return sent;
}

bool request_cloud_pairing_async() {
    bool expected = false;
    if (!g_cloud_pair_request_pending.compare_exchange_strong(expected, true)) return false;
    WorkItem item = {};
    item.kind = WorkKind::CLOUD_PAIR_REQUEST;
    if (!enqueue_work_item(item)) {
        g_cloud_pair_request_pending.store(false);
        return false;
    }
    return true;
}

bool is_cloud_pairing_request_pending() {
    return g_cloud_pair_request_pending.load();
}

cJSON *initiate_cloud_pairing() {
    Config cfg = get_config();
    cJSON *res = cJSON_CreateObject();

    // Derive HTTPS origin from wss://.../ws/device or https://...
    char https_url[256] = {};
    const char *src = cfg.cloud_bridge_url[0] ? cfg.cloud_bridge_url : "wss://esp.weatherxm.com/ws/device";
    const char *rest = nullptr;
    bool use_http = false;
    if (strncmp(src, "wss://", 6) == 0) {
        rest = src + 6;
    } else if (strncmp(src, "https://", 8) == 0) {
        rest = src + 8;
    } else {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "invalid_cloud_bridge_url");
        return res;
    }

    char host_port[160] = {};
    size_t i = 0;
    while (rest[i] != '\0' && rest[i] != '/' && rest[i] != '?' && i + 1 < sizeof(host_port)) {
        host_port[i] = rest[i];
        i++;
    }
    host_port[i] = '\0';
    snprintf(https_url, sizeof(https_url), "%s://%s/api/pair/init",
             use_http ? "http" : "https", host_port);

    cJSON *req_body = cJSON_CreateObject();
    cJSON_AddStringToObject(req_body, "device_id", MdnsDiscovery::get_stable_gateway_id());
    cJSON_AddStringToObject(req_body, "device_name",
                            Settings::get_device_name() ? Settings::get_device_name() : "WeatherXM WG1200");
    cJSON_AddStringToObject(req_body, "model", "WG1200");
    cJSON_AddStringToObject(req_body, "firmware", APP_VERSION);
    cJSON_AddNumberToObject(req_body, "proto", 2);
    char *post_str = cJSON_PrintUnformatted(req_body);
    cJSON_Delete(req_body);
    if (post_str == nullptr) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "oom");
        return res;
    }

    HttpDownloadState st = {
        .buf = nullptr,
        .len = 0,
        .cap = 0,
        .max_bytes = 8192,
        .overflow = false,
    };

    esp_http_client_config_t http_cfg = {};
    http_cfg.url = https_url;
    http_cfg.disable_auto_redirect = true;
    http_cfg.max_redirection_count = 0;
    http_cfg.timeout_ms = 10000;
    http_cfg.event_handler = http_download_event_cb;
    http_cfg.user_data = &st;
    http_cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client == nullptr) {
        free(post_str);
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "http_client_init_failed");
        return res;
    }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (cfg.cloud_paired && cfg.cloud_device_token[0]) {
        char bearer[80]; snprintf(bearer, sizeof(bearer), "Bearer %s", cfg.cloud_device_token);
        esp_http_client_set_header(client, "Authorization", bearer);
    }
    esp_http_client_set_post_field(client, post_str, (int)strlen(post_str));

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    free(post_str);

    if (err != ESP_OK || status_code < 200 || status_code >= 300 || st.buf == nullptr) {
        if (st.buf) free(st.buf);
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "pair_init_http_failed");
        cJSON_AddNumberToObject(res, "http_status", status_code);
        return res;
    }

    st.buf[st.len] = '\0';
    cJSON *parsed = cJSON_Parse(reinterpret_cast<const char *>(st.buf));
    free(st.buf);
    if (parsed == nullptr) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "invalid_pair_response_json");
        return res;
    }

    const cJSON *j_code = cJSON_GetObjectItemCaseSensitive(parsed, "pair_code");
    if (!cJSON_IsString(j_code)) j_code = cJSON_GetObjectItemCaseSensitive(parsed, "code");
    const cJSON *j_dev_tok = cJSON_GetObjectItemCaseSensitive(parsed, "device_token");
    const cJSON *j_pair_url = cJSON_GetObjectItemCaseSensitive(parsed, "pair_url");
    const cJSON *j_exp = cJSON_GetObjectItemCaseSensitive(parsed, "expires_in_sec");
    const cJSON *j_qr = cJSON_GetObjectItemCaseSensitive(parsed, "pair_qr_url");
    const char *qr = cJSON_IsString(j_qr) ? j_qr->valuestring : "";

    const char *code_str = (cJSON_IsString(j_code) && j_code->valuestring) ? j_code->valuestring : "";
    const char *dev_tok_str = (cJSON_IsString(j_dev_tok) && j_dev_tok->valuestring) ? j_dev_tok->valuestring : "";
    const char *pair_url_str = (cJSON_IsString(j_pair_url) && j_pair_url->valuestring) ? j_pair_url->valuestring : "";
    uint32_t exp_sec = cJSON_IsNumber(j_exp) ? (uint32_t)j_exp->valuedouble : 600;

    char origin[192]; snprintf(origin, sizeof(origin), "%s://%s/", use_http ? "http" : "https", host_port);
    bool valid_code = strlen(code_str) == 6 && strspn(code_str, "0123456789") == 6;
    if (!valid_code || strlen(dev_tok_str) > 64 || strpbrk(dev_tok_str, "\r\n") ||
        strncmp(qr, origin, strlen(origin)) || strlen(qr) > 512 ||
        strncmp(pair_url_str, origin, strlen(origin)) || exp_sec == 0 || exp_sec > 600 ||
        (!dev_tok_str[0] && !cfg.cloud_paired)) {
        cJSON_Delete(parsed);
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "missing_pair_code");
        return res;
    }

    uint32_t expires_at = (uint32_t)time(NULL) + exp_sec;
    lock_state();
    g_cfg.cloud_bridge_enabled = true;
    if (dev_tok_str[0] != '\0') {
        snprintf(g_cloud_pending_token, sizeof(g_cloud_pending_token), "%s", dev_tok_str);
    }
    snprintf(g_status.cloud_pair_code, sizeof(g_status.cloud_pair_code), "%s", code_str);
    g_status.cloud_pair_expires_at = expires_at;
    refresh_active_flag_locked();
    unlock_state();

    g_nvs_save_pending.store(true);
    if (dev_tok_str[0]) g_cloud_needs_reconnect.store(true);
    wake_supervisor();
    enqueue_ui_visibility_sync();
#ifndef CONFIG_SCREENLESS
    Backlight::turn_screen_on(BACKLIGHT_WAKE_PROGRAMMATIC);
    lv_port_sem_take();
    if (!g_pair_approval_active.load()) {
        destroy_overlay_locked();
        g_overlay_root = lv_obj_create(lv_layer_top());
        lv_obj_set_size(g_overlay_root, 480, 480);
        lv_obj_center(g_overlay_root);
        lv_obj_set_style_bg_color(g_overlay_root, lv_color_hex(0x0B0F19), 0);
        lv_obj_set_style_text_color(g_overlay_root, lv_color_white(), 0);
        lv_obj_clear_flag(g_overlay_root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_overlay_root, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(g_overlay_root, overlay_dismiss_btn_cb, LV_EVENT_CLICKED, nullptr);
        g_overlay_timer = lv_timer_create(overlay_ttl_timer_cb, (uint32_t)exp_sec * 1000U, nullptr);
        lv_obj_t *code = lv_label_create(g_overlay_root);
        lv_label_set_text_fmt(code, "Pair Cloud AI: %s", code_str);
        lv_obj_set_style_text_font(code, &lv_font_montserrat_24, 0);
        lv_obj_align(code, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_t *image = lv_qrcode_create(g_overlay_root, 240, lv_color_black(), lv_color_white());
        lv_qrcode_update(image, qr, strlen(qr));
        lv_obj_align(image, LV_ALIGN_TOP_MID, 0, 48);
        lv_obj_t *url_label = lv_label_create(g_overlay_root);
        lv_label_set_text(url_label, pair_url_str);
        lv_obj_set_width(url_label, 420);
        lv_label_set_long_mode(url_label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(url_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(url_label, LV_ALIGN_TOP_MID, 0, 305);
        g_pair_countdown_label = lv_label_create(g_overlay_root);
        lv_obj_align(g_pair_countdown_label, LV_ALIGN_BOTTOM_MID, 0, -12);
        g_pair_countdown_timer = lv_timer_create(pair_countdown_cb, 1000, nullptr);
        pair_countdown_cb(g_pair_countdown_timer);
        lock_state(); g_status.overlay_active = true; unlock_state();
    }
    lv_port_sem_give();
#endif

    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "pairing_code", code_str);
    cJSON_AddStringToObject(res, "pair_code", code_str);
    cJSON_AddStringToObject(res, "code", code_str);
    if (pair_url_str[0] != '\0') {
        cJSON_AddStringToObject(res, "pair_url", pair_url_str);
    }
    cJSON_AddNumberToObject(res, "expires_in_sec", exp_sec);
    cJSON_Delete(parsed);
    return res;
}

void init() {
    if (g_initialized) return;
    g_initialized = true;

    g_cloud_commit_mutex = xSemaphoreCreateMutex();
    g_cloud_commit_done = xSemaphoreCreateBinary();
    g_state_mutex = xSemaphoreCreateMutex();
    g_transport_mutex = xSemaphoreCreateMutex();
    g_ask_events = xEventGroupCreate();
    g_buzzer_queue = xQueueCreate(1, sizeof(BuzzerPattern));
    g_worker_queue = xQueueCreate(12, sizeof(WorkItem));

    esp_timer_create_args_t targs = {};
    targs.callback = ask_wait_timer_cb;
    targs.name = "ai_ask_wait";
    esp_timer_create(&targs, &g_ask_wait_timer);

    snprintf(g_ask_state.status, sizeof(g_ask_state.status), "idle");
    snprintf(g_status.openclaw_state, sizeof(g_status.openclaw_state), "disabled");
    load_config_from_nvs();

#if defined(CONFIG_SPIRAM_FETCH_INSTRUCTIONS) && defined(CONFIG_SPIRAM_RODATA)
    if (xTaskCreatePinnedToCoreWithCaps(
            buzzer_task,
            "ai_buzzer",
            3072,
            nullptr,
            2,
            nullptr,
            tskNO_AFFINITY,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
#endif
    {
        xTaskCreate(buzzer_task, "ai_buzzer", 3072, nullptr, 2, nullptr);
    }

#if defined(CONFIG_SPIRAM_FETCH_INSTRUCTIONS) && defined(CONFIG_SPIRAM_RODATA)
    if (xTaskCreatePinnedToCoreWithCaps(
            ai_cmd_worker_task,
            "ai_cmd_worker",
            20480,
            nullptr,
            4,
            nullptr,
            tskNO_AFFINITY,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
#endif
    {
        xTaskCreate(ai_cmd_worker_task, "ai_cmd_worker", 16384, nullptr, 4, nullptr);
    }

    g_sup_task_handle = xTaskCreateStaticPinnedToCore(
        ai_supervisor_task,
        "ai_sup",
        sizeof(s_sup_stack) / sizeof(StackType_t),
        nullptr,
        4,
        s_sup_stack,
        &s_sup_tcb,
        tskNO_AFFINITY);

    if (is_active()) {
        g_oc_needs_reconnect.store(true, std::memory_order_relaxed);
        g_cloud_needs_reconnect.store(true, std::memory_order_relaxed);
        wake_supervisor();
    }
    enqueue_ui_visibility_sync();

    ESP_LOGI(TAG, "AI Appliance initialized (active=%d, openclaw=%d, cloud=%d, lan=%d)",
             is_active() ? 1 : 0,
             g_cfg.openclaw_enabled ? 1 : 0,
             g_cfg.cloud_bridge_enabled ? 1 : 0,
             g_cfg.lan_bridge_enabled ? 1 : 0);
}

} // namespace AiAppliance
