#pragma once

#include <atomic>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

namespace AiAppliance {

struct Config {
    bool openclaw_enabled;
    char openclaw_setup_code[384];
    char openclaw_gw_uri[192];
    char openclaw_gw_token[160];
    char openclaw_session_key[128];
    bool lan_bridge_enabled;
    char default_camera_url[192];
    bool cloud_bridge_enabled;
    bool cloud_paired; // Set only after acknowledged permanent-token NVS commit.
    char cloud_bridge_url[192];
    char cloud_device_token[128];
    float wind_gust_ms_threshold;
    float rain_rate_mmh_threshold;
    float pressure_drop_hpa_threshold;
};

struct RuntimeStatus {
    bool openclaw_connected;
    bool openclaw_connecting;
    char openclaw_state[32];
    char openclaw_device_id[80];
    bool cloud_bridge_connected;
    char cloud_pair_code[12];
    uint32_t cloud_pair_expires_at;
    bool overlay_active;
    char active_ask_request_id[48];
};

// One Cloud MCP client (an OAuth connector or an API key) as reported by the bridge in a
// "bridge.clients" snapshot. RAM only: never persisted, fixed size, no per-item heap allocation.
struct CloudClientInfo {
    char id[40];            // bridge session id
    char name[33];          // untrusted display label: always HTML-escape before rendering
    char kind[12];          // "oauth" | "static"
    uint32_t created_at;    // Unix seconds
    uint32_t last_used_at;  // Unix seconds, 0 = never used
};
inline constexpr size_t kMaxCloudClients = 8;

extern std::atomic<bool> g_ai_active_atomic;

// Lock-free fast check for hot telemetry paths and UI visibility
inline bool is_active() {
    return g_ai_active_atomic.load(std::memory_order_relaxed);
}

void init();

// Quiesce outbound WSS/OpenClaw sessions during Cloud or Web OTA
void set_ota_active(bool active);

Config get_config();
RuntimeStatus get_runtime_status();

// Autonomous weather threshold check (called on new weather packet)
void on_weather_observation(float wind_gust_ms, float rain_rate_mmh, float pressure_hpa);

// LCD UI & Web Console Quick Action Drawer
void open_quick_action_drawer();
cJSON *trigger_quick_action(const char *action_id, const char *custom_prompt = nullptr);

// Shared Hardware Action Core (returns cJSON* owned by caller)
cJSON *action_weather_read();
cJSON *action_weather_history(const cJSON *params);
cJSON *action_buzzer_play(const cJSON *params);
cJSON *action_display_draw_image_bytes(
    const uint8_t *jpeg_buf,
    size_t jpeg_len,
    int row_offset,
    int ttl_s,
    const char *title = nullptr);
cJSON *action_display_draw_image(const cJSON *params);
cJSON *action_display_show_card(const cJSON *params);

using AskCompleteCb = void (*)(cJSON *status_json, void *user_ctx);
cJSON *action_display_ask_touch(const cJSON *params, uint32_t wait_ms = 0);
cJSON *action_display_ask_touch_async(
    const cJSON *params,
    uint32_t wait_ms,
    AskCompleteCb complete_cb,
    void *user_ctx,
    bool *out_async_started);
cJSON *action_display_ask_status(const char *request_id = nullptr);
cJSON *action_display_clear();
cJSON *action_lan_discover(const cJSON *params);
cJSON *action_lan_fetch(const cJSON *params);
cJSON *action_lan_camera_snapshot(const cJSON *params);

// Zero-CLI Web Console configuration & pairing helpers
cJSON *get_config_json();
cJSON *update_config_json(const cJSON *body, const char *query_str = nullptr);
cJSON *initiate_cloud_pairing();

// Touchscreen entry point (Settings -> Connect AI). Safe to call from the LVGL task: it only posts
// a work item to the AI worker, which runs the blocking HTTPS initiate_cloud_pairing() and then
// shows the code/QR/countdown overlay, or a short error notice if Wi-Fi or the cloud fails.
// Returns false when a request is already in flight or the worker queue is full.
bool request_cloud_pairing_async();
// True from an accepted request_cloud_pairing_async() until the worker has finished it.
bool is_cloud_pairing_request_pending();

// Asks the cloud bridge to revoke one paired assistant. Returns true once the request frame has
// been handed to the live bridge socket; the bridge answers with a fresh "bridge.clients" snapshot.
bool revoke_cloud_client(const char *session_id);

} // namespace AiAppliance
