/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY stand-ins for the non-UI / non-HTTP firmware subsystems that the
 * production UI (`main/ui`, compiled unmodified) and the production HTTP Web
 * Server Console (`main/ws/web_server.cpp`, compiled unmodified) link against.
 *
 * Every function here is DECLARED by the real firmware header it includes, so
 * any signature change in `main/` fails this build immediately rather than
 * drifting silently. All state lives in RAM / PSRAM and stays synchronized with
 * `QemuDirector` so both the 480x480 TFT LCD and `http://127.0.0.1:<port>/`
 * render live, coherent `v0.9.1` gateway state.
 */
#include "qemu_stubs.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sdkconfig.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "bsp_board.h"
#include "bsp_storage.h"
#include "mdns_discovery.h"
#if __has_include("open_edition.h")
#include "open_edition.h"
#else
static inline bool is_open_edition() { return false; }
#endif
#include "pressure.h"
#include "settings.h"
#include "state_sniffer.h"
#include "submit.h"
#include "tb.h"
#include "ui/include/ui_common.h"
#include "ui/views/include/ui_view_sniffer.h"
#include "units.h"
#include "utils.h"
#include "weather_logger.h"
#include "wifi.h"
#if __has_include("ws/include/ai_appliance.h")
#define WXM_HAS_AI_APPLIANCE 1
#include "ws/include/ai_appliance.h"
#else
#define WXM_HAS_AI_APPLIANCE 0
#endif
#include "ws/include/kiss_client.h"
#include "ws/include/mesh_telemetry.h"
#include "ws/include/ws_data.h"
#include "ws/include/ws_fields.h"
#include "ws/include/ws_handler.h"
#include "ws/supported/ws_1300/include/ws_1300.h"
#include "ws/supported/ws_1300/include/ws_1300_helpers.h"

#include "qemu_director.h"

#if !CONFIG_WXM_QEMU_TARGET
#error "qemu_stubs.cpp belongs to the QEMU-only wg1200_qemu target (CONFIG_WXM_QEMU_TARGET)."
#endif

namespace
{

static constexpr uint32_t MOCK_PAIRED_ID = 0x1A2B3C4Du;
static constexpr size_t MAX_RAW_HISTORY = 240;
static constexpr size_t MAX_AGG_HISTORY = 288;

static SemaphoreHandle_t s_stub_mutex = nullptr;
EXT_RAM_BSS_ATTR static Settings::Data s_settings;
static char s_ip_str[24] = "10.0.2.15";
static char s_ssid_str[33] = "WeatherXM-Lab";
static bool s_wifi_connected = true;
static Tb::MqttStatus s_mqtt_status = Tb::MqttStatus::CONNECTED;
static bool s_ota_locked = false;

static bool s_sd_mounted = true;
static bool s_sd_ejected = false;

static std::vector<WsFields::FieldPack> s_raw_packs;
static std::vector<WeatherAggregate> s_aggregates;

// Accumulator for 5-minute rollups (5 simulated 1-minute packets = 1 aggregate)
static uint32_t s_bucket_count = 0;
static uint32_t s_bucket_start_ts = 0;
static double s_sum_temp = 0.0;
static double s_sum_hum = 0.0;
static double s_sum_wind = 0.0;
static double s_sum_wind_sin = 0.0;
static double s_sum_wind_cos = 0.0;
static float s_max_gust = 0.0f;
static double s_sum_precip_rate = 0.0;
static float s_start_daily_precip = 0.0f;
static double s_sum_press = 0.0;
static double s_sum_solar = 0.0;
static uint8_t s_max_uv = 0;
static uint32_t s_first_pck = 0;

#if WXM_HAS_AI_APPLIANCE
EXT_RAM_BSS_ATTR static AiAppliance::Config s_ai_cfg = {};
EXT_RAM_BSS_ATTR static AiAppliance::RuntimeStatus s_ai_status = {};
#endif

static uint32_t s_mesh_sent_count = 4;
static uint32_t s_meshcore_sent_count = 2;
static char s_mesh_long_name[32] = "WeatherXM WG1200 0901";
static char s_mesh_short_name[8] = "G901";

static void lock_stubs()
{
	if (s_stub_mutex != nullptr) {
		xSemaphoreTake(s_stub_mutex, portMAX_DELAY);
	}
}

static void unlock_stubs()
{
	if (s_stub_mutex != nullptr) {
		xSemaphoreGive(s_stub_mutex);
	}
}

static void append_field_float(WsFields::FieldPack *pack, const WsFields::FieldDesc *desc, float v)
{
	WsFields::Field f;
	WsFields::field_init(&f, desc);
	f.value.val_float = v;
	f.decode_status = WsCommon::RetRes::OK;
	WsFields::add_field_to_pack(pack, &f);
}

static void append_field_u32(WsFields::FieldPack *pack, const WsFields::FieldDesc *desc, uint32_t v)
{
	WsFields::Field f;
	WsFields::field_init(&f, desc);
	f.value.val_u32 = v;
	f.decode_status = WsCommon::RetRes::OK;
	WsFields::add_field_to_pack(pack, &f);
}

static void append_field_u16(WsFields::FieldPack *pack, const WsFields::FieldDesc *desc, uint16_t v)
{
	WsFields::Field f;
	WsFields::field_init(&f, desc);
	f.value.val_u16 = v;
	f.decode_status = WsCommon::RetRes::OK;
	WsFields::add_field_to_pack(pack, &f);
}

static void append_field_u8(WsFields::FieldPack *pack, const WsFields::FieldDesc *desc, uint8_t v)
{
	WsFields::Field f;
	WsFields::field_init(&f, desc);
	f.value.val_u8 = v;
	f.decode_status = WsCommon::RetRes::OK;
	WsFields::add_field_to_pack(pack, &f);
}

static void append_field_int(WsFields::FieldPack *pack, const WsFields::FieldDesc *desc, int v)
{
	WsFields::Field f;
	WsFields::field_init(&f, desc);
	f.value.val_int = v;
	f.decode_status = WsCommon::RetRes::OK;
	WsFields::add_field_to_pack(pack, &f);
}

static void append_field_bool(WsFields::FieldPack *pack, const WsFields::FieldDesc *desc, bool v)
{
	WsFields::Field f;
	WsFields::field_init(&f, desc);
	f.value.val_bool = v;
	f.decode_status = WsCommon::RetRes::OK;
	WsFields::add_field_to_pack(pack, &f);
}

} // namespace

namespace QemuStubs
{

void init()
{
	if (s_stub_mutex == nullptr) {
		s_stub_mutex = xSemaphoreCreateMutex();
	}

	s_settings = DEFAULT_SETTINGS;
	s_settings.tz_offset = 2; // Athens winter time
	s_settings.last_tab = 1;  // Tiles
	strlcpy(s_settings.dev_name, "Brave Azure Sunflower", sizeof(s_settings.dev_name));
	s_settings.ws_id = MOCK_PAIRED_ID;
	s_settings.ws_type = WsType::WS_TYPE_1300;
	s_settings.cloud_ws_id = MOCK_PAIRED_ID;
	s_settings.cloud_ws_type = WsType::WS_TYPE_1300;
	s_settings.cloud_ws_valid = true;
	s_settings.pair_mode = PairMode::PAIR_MODE_CLOUD;
	s_settings.pair_source = PairSource::PAIR_SOURCE_CLOUD;
	s_settings.cloud_pairing_enabled = true;
	s_settings.station_ownership_confirmed = true;
	s_settings.station_ownership_id = MOCK_PAIRED_ID;
	s_settings.station_ownership_timestamp = 1795775400u;

	const uint8_t mock_sn[WS_SN_LEN] = {0x57, 0x58, 0x4D, 0x13, 0x00, 0x1A, 0x2B, 0x3C, 0x4D, 0x01};
	memcpy(s_settings.ws_sn, mock_sn, WS_SN_LEN);
	memcpy(s_settings.cloud_ws_sn, mock_sn, WS_SN_LEN);
	for (size_t i = 0; i < WS_PUB_KEY_LEN; ++i) {
		s_settings.ws_pubkey[i] = static_cast<uint8_t>(0x21u + (i * 5u));
		s_settings.cloud_ws_pubkey[i] = s_settings.ws_pubkey[i];
	}

#if WXM_HAS_AI_APPLIANCE
	// Default AI Appliance lab config so the AI & Agents tab shows clean realistic defaults
	s_ai_cfg.openclaw_enabled = true;
	strlcpy(s_ai_cfg.openclaw_gw_uri, "ws://openclaw-home.local:18789/ws/node", sizeof(s_ai_cfg.openclaw_gw_uri));
	s_ai_cfg.lan_bridge_enabled = true;
	strlcpy(s_ai_cfg.default_camera_url, "http://192.168.1.60/snapshot.jpg", sizeof(s_ai_cfg.default_camera_url));
	s_ai_cfg.cloud_bridge_enabled = false;
	strlcpy(s_ai_cfg.cloud_bridge_url, "wss://esp.weatherxm.com/ws/device", sizeof(s_ai_cfg.cloud_bridge_url));
	s_ai_cfg.wind_gust_ms_threshold = 15.0f;
	s_ai_cfg.rain_rate_mmh_threshold = 8.0f;
	s_ai_cfg.pressure_drop_hpa_threshold = 4.0f;

	s_ai_status.openclaw_connected = true;
	s_ai_status.openclaw_connecting = false;
	strlcpy(s_ai_status.openclaw_state, "connected", sizeof(s_ai_status.openclaw_state));
	strlcpy(s_ai_status.openclaw_device_id, "wg1200-qemu-0257584da1b2", sizeof(s_ai_status.openclaw_device_id));
	s_ai_status.cloud_bridge_connected = false;
	s_ai_status.overlay_active = false;
	AiAppliance::g_ai_active_atomic.store(true, std::memory_order_relaxed);
#endif

	s_raw_packs.reserve(MAX_RAW_HISTORY);
	s_aggregates.reserve(MAX_AGG_HISTORY);
}

void set_ip_str(const char *ip)
{
	if (ip != nullptr && ip[0] != '\0') {
		strlcpy(s_ip_str, ip, sizeof(s_ip_str));
	}
}

void record_mock_observation(
    uint32_t ts,
    float temp_c,
    float hum,
    float wind_speed,
    float wind_gust,
    uint16_t wind_dir,
    float solar_rad,
    uint8_t uv,
    bool low_bat,
    float precip_rate,
    float daily_precip,
    float pressure_hpa,
    uint32_t packet_counter)
{
	WsFields::FieldPack pack;
	WsFields::field_pack_init(&pack);
	pack.ts = ts;
	strlcpy(pack.packer_name, "WS1300", sizeof(pack.packer_name));

	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_TEMP, temp_c);
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_HUM, hum);
	append_field_u16(&pack, &WsFields::FIELD_INFO_WEATHER_WIND_DIR, wind_dir);
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_WIND_SPEED, wind_speed);
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_WIND_GUST, wind_gust);
	append_field_u32(&pack, &WsFields::FIELD_INFO_WEATHER_ILLUMINANCE, static_cast<uint32_t>(solar_rad * 126.0f * 10.0f));
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_SOLAR_RAD, solar_rad);
	append_field_u8(&pack, &WsFields::FIELD_INFO_WEATHER_UV_INDEX, uv);
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_PRECIP_CML, daily_precip);
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_PRECIP_RATE, precip_rate);
	append_field_float(&pack, &WsFields::FIELD_INFO_WEATHER_PRESSURE, pressure_hpa);
	append_field_u32(&pack, &WsFields::FIELD_INFO_WEATHER_TS, ts);

	append_field_u32(&pack, &WsFields::FIELD_INFO_META_ID, MOCK_PAIRED_ID);
	append_field_u32(&pack, &WsFields::FIELD_INFO_META_PCK_COUNT, packet_counter);
	append_field_u16(&pack, &WsFields::FIELD_INFO_META_TX_POWER, 14);
	append_field_u16(&pack, &WsFields::FIELD_INFO_META_BAT_MV, 3290);
	append_field_bool(&pack, &WsFields::FIELD_INFO_META_BAT_LOW, low_bat);
	append_field_int(&pack, &WsFields::FIELD_INFO_META_RSSI, -71);
	append_field_u8(&pack, &WsFields::FIELD_INFO_META_FW_VER, 21);
	append_field_u16(&pack, &WsFields::FIELD_INFO_META_TX_INTERVAL, 60);

	lock_stubs();
	if (s_raw_packs.size() >= MAX_RAW_HISTORY) {
		s_raw_packs.erase(s_raw_packs.begin());
	}
	s_raw_packs.push_back(pack);

	if (s_bucket_count == 0) {
		s_bucket_start_ts = ts;
		s_sum_temp = 0.0;
		s_sum_hum = 0.0;
		s_sum_wind = 0.0;
		s_sum_wind_sin = 0.0;
		s_sum_wind_cos = 0.0;
		s_max_gust = 0.0f;
		s_sum_precip_rate = 0.0;
		s_start_daily_precip = daily_precip;
		s_sum_press = 0.0;
		s_sum_solar = 0.0;
		s_max_uv = 0;
		s_first_pck = packet_counter;
	}

	s_bucket_count++;
	s_sum_temp += temp_c;
	s_sum_hum += hum;
	s_sum_wind += wind_speed;
	const double rad = static_cast<double>(wind_dir) * (3.14159265358979323846 / 180.0);
	s_sum_wind_sin += sin(rad) * fmax(0.1, static_cast<double>(wind_speed));
	s_sum_wind_cos += cos(rad) * fmax(0.1, static_cast<double>(wind_speed));
	if (wind_gust > s_max_gust) s_max_gust = wind_gust;
	s_sum_precip_rate += precip_rate;
	s_sum_press += pressure_hpa;
	s_sum_solar += solar_rad;
	if (uv > s_max_uv) s_max_uv = uv;

	if (s_bucket_count >= 5) {
		WeatherAggregate agg;
		agg.timestamp = static_cast<time_t>(ts);
		agg.temp_avg = static_cast<float>(s_sum_temp / s_bucket_count);
		agg.hum_avg = static_cast<float>(s_sum_hum / s_bucket_count);
		agg.wind_speed_avg = static_cast<float>(s_sum_wind / s_bucket_count);
		double deg = atan2(s_sum_wind_sin, s_sum_wind_cos) * (180.0 / 3.14159265358979323846);
		if (deg < 0.0) deg += 360.0;
		agg.wind_dir_prevailing = static_cast<float>(deg);
		agg.wind_gust_max = s_max_gust;
		agg.precip_avg = static_cast<float>(s_sum_precip_rate / s_bucket_count);
		float accum = daily_precip - s_start_daily_precip;
		agg.precip_accum = accum > 0.0f ? accum : 0.0f;
		agg.pressure_avg = static_cast<float>(s_sum_press / s_bucket_count);
		agg.solar_rad_avg = static_cast<float>(s_sum_solar / s_bucket_count);
		agg.station_id = MOCK_PAIRED_ID;
		agg.paired_station_id = MOCK_PAIRED_ID;
		agg.first_packet_counter = s_first_pck;
		agg.last_packet_counter = packet_counter;
		agg.packet_count = s_bucket_count;
		agg.expected_packet_count = s_bucket_count;
		agg.coverage_start_timestamp = static_cast<time_t>(s_bucket_start_ts);
		agg.coverage_end_timestamp = static_cast<time_t>(ts);
		agg.intervals_observed = static_cast<uint16_t>(s_bucket_count);
		agg.tx_interval_sec = 60;
		agg.battery_min_mv = 3290;
		agg.rssi_avg = -71;
		agg.station_fw_version = 21;
		agg.uv_max = s_max_uv;
		agg.timezone_offset_hours = static_cast<int8_t>(s_settings.tz_offset);
		agg.packet_counter_available = true;
		agg.battery_mv_available = true;
		agg.battery_low_available = true;
		agg.battery_low = low_bat;
		agg.rssi_available = true;
		agg.station_fw_available = true;
		agg.uv_available = true;
		agg.source_is_paired = true;
		strlcpy(agg.packer_name, "WS1300", sizeof(agg.packer_name));
		agg.valid = true;

		if (s_aggregates.size() >= MAX_AGG_HISTORY) {
			s_aggregates.erase(s_aggregates.begin());
		}
		s_aggregates.push_back(agg);
		s_bucket_count = 0;
	}
	unlock_stubs();
}

} // namespace QemuStubs

// ---------------------------------------------------------------------------
// Settings (RAM-backed)
// ---------------------------------------------------------------------------
namespace Settings
{

RetResult init() { return RET_OK; }
RetResult load() { return RET_OK; }

AdaptivePublish::WeatherChangePolicy get_weather_policy() { return s_settings.weather_policy; }
RetResult set_weather_policy(const AdaptivePublish::WeatherChangePolicy &p) { s_settings.weather_policy = p; return RET_OK; }

GatewayRadioMode get_gateway_radio_mode() { return s_settings.gateway_radio_mode; }
RetResult set_gateway_radio_mode(GatewayRadioMode m) { s_settings.gateway_radio_mode = m; return RET_OK; }

bool get_mesh_env_telemetry_enabled() { return s_settings.mesh_env_telemetry_enabled; }
RetResult set_mesh_env_telemetry_enabled(bool e) { s_settings.mesh_env_telemetry_enabled = e; return RET_OK; }

uint32_t get_mesh_env_telemetry_interval_sec() { return s_settings.mesh_env_telemetry_interval_sec; }
RetResult set_mesh_env_telemetry_interval_sec(uint32_t v) { s_settings.mesh_env_telemetry_interval_sec = v; return RET_OK; }

uint8_t get_mesh_env_telemetry_hop_limit() { return s_settings.mesh_env_telemetry_hop_limit; }
RetResult set_mesh_env_telemetry_hop_limit(uint8_t v) { s_settings.mesh_env_telemetry_hop_limit = v; return RET_OK; }

bool get_mesh_tx_power_high() { return s_settings.mesh_tx_power_high; }
RetResult set_mesh_tx_power_high(bool v) { s_settings.mesh_tx_power_high = v; return RET_OK; }

uint8_t get_mesh_modem_preset() { return s_settings.mesh_modem_preset; }
RetResult set_mesh_modem_preset(uint8_t v) { s_settings.mesh_modem_preset = v; return RET_OK; }

uint32_t get_mesh_freq_hz() { return s_settings.mesh_freq_hz; }
RetResult set_mesh_freq_hz(uint32_t v) { s_settings.mesh_freq_hz = v; return RET_OK; }

uint16_t get_mesh_bw_khz() { return s_settings.mesh_bw_khz; }
RetResult set_mesh_bw_khz(uint16_t v) { s_settings.mesh_bw_khz = v; return RET_OK; }

uint8_t get_mesh_sf() { return s_settings.mesh_sf; }
RetResult set_mesh_sf(uint8_t v) { s_settings.mesh_sf = v; return RET_OK; }

uint8_t get_mesh_cr() { return s_settings.mesh_cr; }
RetResult set_mesh_cr(uint8_t v) { s_settings.mesh_cr = v; return RET_OK; }

int8_t get_mesh_tx_power_dbm() { return s_settings.mesh_tx_power_dbm; }
RetResult set_mesh_tx_power_dbm(int8_t v) { s_settings.mesh_tx_power_dbm = v; return RET_OK; }

bool get_mesh_custom_name_enabled() { return s_settings.mesh_custom_name_enabled; }
RetResult set_mesh_custom_name_enabled(bool v) { s_settings.mesh_custom_name_enabled = v; return RET_OK; }

const char *get_mesh_custom_name() { return s_settings.mesh_custom_name; }
RetResult set_mesh_custom_name(const char *n)
{
	strlcpy(s_settings.mesh_custom_name, n ? n : "", sizeof(s_settings.mesh_custom_name));
	return RET_OK;
}

const char *get_mesh_custom_short_name() { return s_settings.mesh_custom_short_name; }
RetResult set_mesh_custom_short_name(const char *n)
{
	strlcpy(s_settings.mesh_custom_short_name, n ? n : "", sizeof(s_settings.mesh_custom_short_name));
	return RET_OK;
}

bool get_mesh_multi_station_forwarding_enabled() { return s_settings.mesh_multi_station_forwarding_enabled; }
RetResult set_mesh_multi_station_forwarding_enabled(bool v) { s_settings.mesh_multi_station_forwarding_enabled = v; return RET_OK; }

bool get_meshcore_gw_telemetry_enabled() { return s_settings.meshcore_gw_telemetry_enabled; }
RetResult set_meshcore_gw_telemetry_enabled(bool v) { s_settings.meshcore_gw_telemetry_enabled = v; return RET_OK; }

uint32_t get_meshcore_gw_telemetry_interval_sec() { return s_settings.meshcore_gw_telemetry_interval_sec; }
RetResult set_meshcore_gw_telemetry_interval_sec(uint32_t v) { s_settings.meshcore_gw_telemetry_interval_sec = v; return RET_OK; }

bool get_meshcore_gw_tx_power_high() { return s_settings.meshcore_gw_tx_power_high; }
RetResult set_meshcore_gw_tx_power_high(bool v) { s_settings.meshcore_gw_tx_power_high = v; return RET_OK; }

uint8_t get_meshcore_gw_profile_idx() { return s_settings.meshcore_gw_profile_idx; }
RetResult set_meshcore_gw_profile_idx(uint8_t v) { s_settings.meshcore_gw_profile_idx = v; return RET_OK; }

uint32_t get_meshcore_gw_freq_hz() { return s_settings.meshcore_gw_freq_hz; }
RetResult set_meshcore_gw_freq_hz(uint32_t v) { s_settings.meshcore_gw_freq_hz = v; return RET_OK; }

uint16_t get_meshcore_gw_bw_khz() { return s_settings.meshcore_gw_bw_khz; }
RetResult set_meshcore_gw_bw_khz(uint16_t v) { s_settings.meshcore_gw_bw_khz = v; return RET_OK; }

uint8_t get_meshcore_gw_sf() { return s_settings.meshcore_gw_sf; }
RetResult set_meshcore_gw_sf(uint8_t v) { s_settings.meshcore_gw_sf = v; return RET_OK; }

uint8_t get_meshcore_gw_cr() { return s_settings.meshcore_gw_cr; }
RetResult set_meshcore_gw_cr(uint8_t v) { s_settings.meshcore_gw_cr = v; return RET_OK; }

int8_t get_meshcore_gw_tx_power_dbm() { return s_settings.meshcore_gw_tx_power_dbm; }
RetResult set_meshcore_gw_tx_power_dbm(int8_t v) { s_settings.meshcore_gw_tx_power_dbm = v; return RET_OK; }

RetResult set_mqtt_broker_id(MqttBroker::Id id) { s_settings.mqtt_broker_id = id; return RET_OK; }
MqttBroker::Id get_mqtt_broker_id() { return s_settings.mqtt_broker_id; }

static bool s_tb_open_edition = false;
bool get_tb_open_edition() { return s_tb_open_edition; }
RetResult set_tb_open_edition(bool enabled)
{
	s_tb_open_edition = enabled;
	return RET_OK;
}

bool get_mqtt_disabled() { return is_open_edition() ? s_settings.mqtt_disabled : false; }
RetResult set_mqtt_disabled(bool disabled)
{
	if (!is_open_edition() && disabled) {
		return RET_ERROR;
	}
	s_settings.mqtt_disabled = disabled;
	return RET_OK;
}

bool get_cloud_pairing_enabled() { return s_settings.cloud_pairing_enabled; }
RetResult set_cloud_pairing_enabled(bool e) { s_settings.cloud_pairing_enabled = e; return RET_OK; }

PairMode get_pair_mode() { return s_settings.pair_mode; }
RetResult set_pair_mode(PairMode m)
{
	s_settings.pair_mode = m;
	s_settings.cloud_pairing_enabled = (m == PairMode::PAIR_MODE_CLOUD);
	return RET_OK;
}

PairSource get_pair_source() { return s_settings.pair_source; }
RetResult set_pair_source(PairSource s) { s_settings.pair_source = s; return RET_OK; }

bool get_local_pair_sync_pending() { return s_settings.local_pair_sync_pending; }
RetResult set_local_pair_sync_pending(bool p) { s_settings.local_pair_sync_pending = p; return RET_OK; }

bool local_ws_profile_ready() { return s_settings.ws_id > 0; }
bool cloud_ws_profile_ready() { return s_settings.cloud_ws_valid && s_settings.cloud_ws_id > 0; }

int64_t get_cloud_ws_id() { return s_settings.cloud_ws_id; }
RetResult set_cloud_ws_id(int64_t id) { s_settings.cloud_ws_id = id; return RET_OK; }

bool get_cloud_ws_valid() { return s_settings.cloud_ws_valid; }
RetResult set_cloud_ws_valid(bool v) { s_settings.cloud_ws_valid = v; return RET_OK; }

WsType get_cloud_ws_type() { return s_settings.cloud_ws_type; }
RetResult set_cloud_ws_type(WsType t) { s_settings.cloud_ws_type = t; return RET_OK; }

RetResult get_cloud_ws_sn(u8 *buff, size_t len)
{
	if (!buff || len < WS_SN_LEN) return RET_ERROR;
	memcpy(buff, s_settings.cloud_ws_sn, WS_SN_LEN);
	return RET_OK;
}
RetResult set_cloud_ws_sn(const u8 *buff, size_t len)
{
	if (!buff || len < WS_SN_LEN) return RET_ERROR;
	memcpy(s_settings.cloud_ws_sn, buff, WS_SN_LEN);
	return RET_OK;
}

RetResult get_cloud_ws_pubkey(u8 *buff, size_t len)
{
	if (!buff || len < WS_PUB_KEY_LEN) return RET_ERROR;
	memcpy(buff, s_settings.cloud_ws_pubkey, WS_PUB_KEY_LEN);
	return RET_OK;
}
RetResult set_cloud_ws_pubkey(const u8 *buff, size_t len)
{
	if (!buff || len < WS_PUB_KEY_LEN) return RET_ERROR;
	memcpy(s_settings.cloud_ws_pubkey, buff, WS_PUB_KEY_LEN);
	return RET_OK;
}

WsFreqRegion get_freq_region() { return s_settings.freq_region; }
RetResult set_freq_region(WsFreqRegion r) { s_settings.freq_region = r; return RET_OK; }

WsType get_ws_type() { return s_settings.ws_type; }
RetResult set_ws_type(WsType t) { s_settings.ws_type = t; return RET_OK; }

RetResult get_ws_pubkey(u8 *buff, size_t len)
{
	if (!buff || len < WS_PUB_KEY_LEN) return RET_ERROR;
	memcpy(buff, s_settings.ws_pubkey, WS_PUB_KEY_LEN);
	return RET_OK;
}
RetResult set_ws_pubkey(u8 *buff, size_t len)
{
	if (!buff || len < WS_PUB_KEY_LEN) return RET_ERROR;
	memcpy(s_settings.ws_pubkey, buff, WS_PUB_KEY_LEN);
	return RET_OK;
}

RetResult get_ws_sn(u8 *buff, size_t len)
{
	if (!buff || len < WS_SN_LEN) return RET_ERROR;
	memcpy(buff, s_settings.ws_sn, WS_SN_LEN);
	return RET_OK;
}
RetResult set_ws_sn(u8 *buff, size_t len)
{
	if (!buff || len < WS_SN_LEN) return RET_ERROR;
	memcpy(s_settings.ws_sn, buff, WS_SN_LEN);
	return RET_OK;
}

TempUnit get_temp_unit() { return s_settings.temp_unit; }
RetResult set_temp_unit(TempUnit unit) { s_settings.temp_unit = unit; return RET_OK; }

char *get_device_name() { return s_settings.dev_name; }
RetResult set_device_name(const char *dev_name_str)
{
	strlcpy(s_settings.dev_name, dev_name_str != nullptr ? dev_name_str : "", sizeof(s_settings.dev_name));
	return RET_OK;
}

RetResult set_last_tab(uint32_t last_tab) { s_settings.last_tab = last_tab; return RET_OK; }
uint32_t get_last_tab() { return s_settings.last_tab; }

RetResult set_ws_id(int64_t ws_id) { s_settings.ws_id = ws_id; return RET_OK; }
int64_t get_ws_id() { return s_settings.ws_id; }

WindSpeedUnit get_wind_speed_unit() { return s_settings.wind_speed_unit; }
RetResult set_wind_speed_unit(WindSpeedUnit unit) { s_settings.wind_speed_unit = unit; return RET_OK; }

PrecipUnit get_precip_unit() { return s_settings.precip_unit; }
RetResult set_precip_unit(PrecipUnit unit) { s_settings.precip_unit = unit; return RET_OK; }

PressureUnit get_press_unit() { return s_settings.pressure_unit; }
RetResult set_press_unit(PressureUnit unit) { s_settings.pressure_unit = unit; return RET_OK; }

int get_tz_offset() { return s_settings.tz_offset; }
RetResult set_tz_offset(int tz_offset) { s_settings.tz_offset = tz_offset; return RET_OK; }

BacklightLevel get_idle_backlight_level() { return s_settings.idle_backlight_level; }
RetResult set_idle_backlight_level(BacklightLevel level) { s_settings.idle_backlight_level = level; return RET_OK; }

ScreenRotation get_scr_rot() { return s_settings.scr_rot; }
RetResult set_scr_rot(ScreenRotation r) { s_settings.scr_rot = r; return RET_OK; }

Log::Level get_debug_mode_verbosity() { return s_settings.debug_verbosity; }
RetResult set_debug_mode_verbosity(Log::Level val) { s_settings.debug_verbosity = val; return RET_OK; }

uint64_t get_last_reboot_id() { return s_settings.last_reboot_id; }
RetResult set_last_reboot_id(uint64_t id) { s_settings.last_reboot_id = id; return RET_OK; }

uint64_t get_last_scan_id() { return s_settings.last_scan_id; }
RetResult set_last_scan_id(uint64_t id) { s_settings.last_scan_id = id; return RET_OK; }

bool is_station_ownership_confirmed() { return s_settings.station_ownership_confirmed; }
uint32_t get_station_ownership_id() { return s_settings.station_ownership_id; }
uint32_t get_station_ownership_timestamp() { return s_settings.station_ownership_timestamp; }
RetResult set_station_ownership_confirmed(bool confirmed, uint32_t station_id, uint32_t timestamp)
{
	s_settings.station_ownership_confirmed = confirmed;
	s_settings.station_ownership_id = station_id;
	s_settings.station_ownership_timestamp = timestamp;
	return RET_OK;
}

RetResult copy_cloud_profile_to_local()
{
	s_settings.ws_id = s_settings.cloud_ws_id;
	s_settings.ws_type = s_settings.cloud_ws_type;
	memcpy(s_settings.ws_sn, s_settings.cloud_ws_sn, WS_SN_LEN);
	memcpy(s_settings.ws_pubkey, s_settings.cloud_ws_pubkey, WS_PUB_KEY_LEN);
	return RET_OK;
}

RetResult clear_local_ws_profile()
{
	s_settings.ws_id = -1;
	memset(s_settings.ws_sn, 0, WS_SN_LEN);
	memset(s_settings.ws_pubkey, 0, WS_PUB_KEY_LEN);
	return RET_OK;
}

RetResult commit() { return RET_OK; }
RetResult commit_blocking() { return RET_OK; }

} // namespace Settings

// ---------------------------------------------------------------------------
// Network / Cloud / System Helpers
// ---------------------------------------------------------------------------
namespace Wifi
{
RetResult connect(char *ssid, char *pass, bool autoreconnect)
{
	(void)pass;
	(void)autoreconnect;
	if (ssid && ssid[0]) strlcpy(s_ssid_str, ssid, sizeof(s_ssid_str));
	s_wifi_connected = true;
	return RET_OK;
}
RetResult disconnect() { s_wifi_connected = false; return RET_OK; }
WifiStatus get_status() { return s_wifi_connected ? WifiStatus::CONNECTED : WifiStatus::DISCONNECTED; }
int get_rssi() { return -58; }
char *get_ssid() { return s_ssid_str; }
char *get_ip_str() { return s_ip_str; }
bool is_connected() { return s_wifi_connected; }
bool has_ip() { return s_wifi_connected; }
} // namespace Wifi

namespace Tb
{
MqttStatus get_status() { return s_mqtt_status; }
RetResult start() { s_mqtt_status = MqttStatus::CONNECTED; return RET_OK; }
RetResult stop() { s_mqtt_status = MqttStatus::DISCONNECTED; return RET_OK; }
bool is_connected() { return s_mqtt_status == MqttStatus::CONNECTED; }
} // namespace Tb

namespace Submit
{
bool try_lock_ota()
{
	if (s_ota_locked) return false;
	s_ota_locked = true;
	return true;
}
void unlock_ota() { s_ota_locked = false; }
} // namespace Submit

namespace Pressure
{
void init() {}
float get_latest_val() { return QemuDirector::get_current_pressure_hpa(); }
} // namespace Pressure

namespace MdnsDiscovery
{
esp_err_t start() { return ESP_OK; }
void stop() {}
const char *get_stable_gateway_id() { return "02:57:58:4D:A1:B2:00:00:00:01"; }
} // namespace MdnsDiscovery

namespace KissClient
{
bool g_nrf52_uart_ok = true;
} // namespace KissClient

namespace StateSniffer
{
bool get_latest_weather_pack(WsFields::FieldPack *field_pack)
{
	return QemuDirector::get_latest_field_pack(field_pack);
}
void publish_ws_content_update()
{
	QemuDirector::sync_from_settings();
}
} // namespace StateSniffer

namespace Utils
{

RetResult buff_to_hex_str(uint8_t *buff, int buff_len, char *out, int out_size)
{
	if (!buff || !out || buff_len < 0 || out_size < (buff_len * 2 + 1)) {
		return RET_ERROR;
	}
	for (int i = 0; i < buff_len; ++i) {
		snprintf(out + i * 2, 3, "%02X", buff[i]);
	}
	out[buff_len * 2] = '\0';
	return RET_OK;
}

RetResult hex_str_to_byte_array(const char *hex_str, u8 *byte_array, int byte_array_len)
{
	if (!hex_str || !byte_array || byte_array_len <= 0) {
		return RET_ERROR;
	}
	int written = 0;
	for (const char *p = hex_str; *p != '\0' && written < byte_array_len;) {
		if (*p == ':' || *p == '-' || *p == ' ') {
			++p;
			continue;
		}
		if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1])) {
			return RET_ERROR;
		}
		char byte_str[3] = {p[0], p[1], '\0'};
		byte_array[written++] = static_cast<u8>(strtoul(byte_str, nullptr, 16));
		p += 2;
	}
	return (written == byte_array_len) ? RET_OK : RET_ERROR;
}

void reverse_bytes(uint8_t *buff, size_t length)
{
	if (!buff || length < 2) return;
	for (size_t i = 0; i < length / 2; ++i) {
		uint8_t tmp = buff[i];
		buff[i] = buff[length - 1 - i];
		buff[length - 1 - i] = tmp;
	}
}

const char *pair_mode_to_str(PairMode mode)
{
	switch (mode) {
		case PairMode::PAIR_MODE_OFF: return "off";
		case PairMode::PAIR_MODE_CLOUD: return "cloud";
		case PairMode::PAIR_MODE_LOCAL: return "local";
		case PairMode::PAIR_MODE_SCAN: return "scan";
		default: return "cloud";
	}
}

PairMode pair_mode_from_str(const char *str)
{
	if (!str) return PairMode::PAIR_MODE_NONE;
	if (strcasecmp(str, "off") == 0) return PairMode::PAIR_MODE_OFF;
	if (strcasecmp(str, "cloud") == 0) return PairMode::PAIR_MODE_CLOUD;
	if (strcasecmp(str, "local") == 0) return PairMode::PAIR_MODE_LOCAL;
	if (strcasecmp(str, "scan") == 0) return PairMode::PAIR_MODE_SCAN;
	return PairMode::PAIR_MODE_NONE;
}

RetResult get_mac_addr_str(char *buff, int buff_size)
{
	if (!buff || buff_size < 18) return RET_ERROR;
	strlcpy(buff, "02:57:58:4D:09:01", buff_size);
	return RET_OK;
}

u32 get_tick_sec()
{
	return static_cast<u32>(esp_timer_get_time() / 1000000ULL);
}

int64_t get_tick_ms()
{
	return esp_timer_get_time() / 1000LL;
}

RetResult restart(RestartReason reason)
{
	ESP_LOGW("QemuUtils", "Utils::restart(%d) suppressed under QEMU", static_cast<int>(reason));
	return RET_OK;
}

const char *restart_reason_to_str(RestartReason reason)
{
	switch (reason) {
		case RestartReason::GENERAL: return "general";
		case RestartReason::OTA_UPDATE: return "ota_update";
		case RestartReason::WEB_OTA_UPDATE: return "web_ota_update";
		case RestartReason::REMOTE_REBOOT: return "remote_reboot";
		case RestartReason::UNKNOWN:
		default: return "none";
	}
}

const BootDiagnostics &get_boot_diagnostics()
{
	static BootDiagnostics diag = {
		.reset_reason = ESP_RST_POWERON,
		.raw_reset_reason_cpu0 = 1,
		.raw_reset_reason_cpu1 = 1,
		.controlled_restart_reason = RestartReason::UNKNOWN,
		.bootloader_factory_reset = false,
		.gpio10_level_at_app_entry = 1,
		.gpio38_level_at_app_entry = 1,
		.running_partition = "factory",
		.nvs_initial_result = ESP_OK,
		.nvs_final_result = ESP_OK,
		.nvs_used_entries = 42,
		.nvs_free_entries = 210,
		.nvs_total_entries = 252,
		.nvs_namespace_count = 4,
	};
	return diag;
}

void prepare_safe_restart_gpios() {}

[[noreturn]] void safe_restart(RestartReason reason)
{
	(void)reason;
	esp_restart();
}

} // namespace Utils

// ---------------------------------------------------------------------------
// WeatherLogger + BSP SD Card
// ---------------------------------------------------------------------------
namespace WeatherLogger
{

void init() {}

std::vector<WsFields::FieldPack> get_raw_buffer()
{
	lock_stubs();
	std::vector<WsFields::FieldPack> copy = s_raw_packs;
	unlock_stubs();
	return copy;
}

std::vector<WeatherAggregate> get_aggregates()
{
	lock_stubs();
	std::vector<WeatherAggregate> copy = s_aggregates;
	unlock_stubs();
	return copy;
}

bool is_sd_mounted() { return s_sd_mounted && !s_sd_ejected; }

bool eject_sd()
{
	s_sd_ejected = true;
	s_sd_mounted = false;
	return true;
}

bool mount_sd()
{
	s_sd_ejected = false;
	s_sd_mounted = true;
	return true;
}

bool start_format_sd_async()
{
	s_sd_ejected = false;
	s_sd_mounted = true;
	return true;
}

std::vector<std::pair<std::string, size_t>> list_sd_files()
{
	return {
		{"history_v1_2026_11_27.csv", 18432},
		{"history_v1_2026_11_26.csv", 49152},
	};
}

bool delete_sd_file(const std::string &filename)
{
	(void)filename;
	return true;
}

SdLoggerStatus get_sd_status()
{
	SdLoggerStatus st;
	st.writer_running = true;
	st.pending_records = 0;
	lock_stubs();
	st.weather_rows_written = static_cast<uint32_t>(s_aggregates.size());
	unlock_stubs();
	st.metadata_rows_written = 1;
	st.last_success_timestamp = time(nullptr);
	st.card_present = true;
	st.card_unusable = false;
	st.ejected = s_sd_ejected;
	st.formatting = false;
	st.format_progress = 100;
	st.card_capacity_gb = 31.91;
	st.card_fs_type = "FAT32";
	st.card_status_reason = s_sd_ejected ? "Ejected (safe to remove)" : "Mounted (QEMU virtual FAT32)";
	return st;
}

} // namespace WeatherLogger

extern "C"
{

void bsp_spi_lock(void) {}
void bsp_spi_unlock(void) {}
void bsp_sdcard_invalidate_cs_cache(void) {}

bool bsp_sdcard_is_inserted(void)
{
	return true;
}

void bsp_sdcard_get_status_info(bsp_sdcard_status_info_t *out_info)
{
	if (!out_info) return;
	memset(out_info, 0, sizeof(*out_info));
	out_info->mounted = WeatherLogger::is_sd_mounted();
	out_info->present = true;
	out_info->unusable = false;
	out_info->formatting = false;
	out_info->format_progress = 100;
	out_info->capacity_gb = 31.91;
	strlcpy(out_info->fs_type, "FAT32", sizeof(out_info->fs_type));
	strlcpy(out_info->reason, out_info->mounted ? "Mounted (QEMU virtual SD)" : "Ejected", sizeof(out_info->reason));
}

esp_err_t bsp_sdcard_diagnose(char *out_buf, size_t max_len)
{
	if (!out_buf || max_len == 0) return ESP_ERR_INVALID_ARG;
	snprintf(out_buf, max_len,
			 "{\"ok\":true,\"emulated\":true,\"present\":true,\"mounted\":%s,"
			 "\"fs_type\":\"FAT32\",\"capacity_gb\":31.91}",
			 WeatherLogger::is_sd_mounted() ? "true" : "false");
	return ESP_OK;
}

} // extern "C"

// ---------------------------------------------------------------------------
// WsData / WsHandler / Ws1300 / MeshTelemetry
// ---------------------------------------------------------------------------
namespace WsData
{

WsCommon::RetRes get_last_packet(WsFields::FieldPack *field_pack)
{
	return QemuDirector::get_latest_field_pack(field_pack) ? WsCommon::RetRes::OK : WsCommon::RetRes::ERROR;
}

float get_precip_rate()
{
	return QemuDirector::get_precip_rate_mmh();
}

float get_daily_precip()
{
	return QemuDirector::get_daily_precip_mm();
}

} // namespace WsData

namespace Ws1300Helpers
{

Ws1300::StaPacketType get_packet_type(WsCommon::Packet *pkt)
{
	if (!pkt || !pkt->pl || pkt->pl_len < sizeof(Ws1300::ByteBuffer::StaHeader)) {
		return Ws1300::StaPacketType::NONE;
	}
	const auto *hdr = reinterpret_cast<const Ws1300::ByteBuffer::StaHeader *>(pkt->pl);
	return hdr->packet_type;
}

} // namespace Ws1300Helpers

namespace Ws1300
{

WsCommon::RetRes packet_decoder(WsCommon::Packet *pkt_received, WsFields::FieldPack *field_pack, WsGps::GpsData *gps_pack)
{
	(void)pkt_received;
	(void)gps_pack;
	return QemuDirector::get_latest_field_pack(field_pack) ? WsCommon::RetRes::OK : WsCommon::RetRes::ERROR;
}

} // namespace Ws1300

namespace WsHandler
{

bool g_sniff_mode_enabled = false;
bool g_auto_pair_enabled = true;
uint8_t g_sniff_channel = 0;
uint8_t g_sniff_slot = 0;
int8_t g_manual_listen_slot = -1;
WsType g_receiver_profile = WsType::WS_TYPE_1300;
WsType g_scan_profile = WsType::WS_TYPE_NONE;

bool g_ws1300_reboot_requested = false;
bool g_ws1300_gps_req_forced = false;
bool g_ownership_challenge_armed = false;
bool g_ownership_challenge_pending = false;
bool g_ownership_confirmed = true;
uint32_t g_ownership_challenge_station_id = MOCK_PAIRED_ID;
uint32_t g_ownership_challenge_started_sec = 0;
uint8_t g_ownership_challenge_packets_seen = 12;
bool g_ws1300_kick_armed = false;
uint32_t g_ws1300_kick_target_id = 0;
uint32_t g_scan_target_id = 0;
int8_t g_scan_target_slot = -1;
int16_t g_ws1300_tx_power_override = -1;
int16_t g_ws1300_tx_interval_override_sec = -1;
uint8_t g_ws1300_meshtastic_interval_min = 0;
uint8_t g_ws1300_meshtastic_preset = 0;
uint8_t g_ws1300_meshtastic_hop_limit = 3;
uint32_t g_ws1300_meshtastic_custom_freq_hz = 0;
uint16_t g_ws1300_meshtastic_custom_bw_khz = 0;
uint8_t g_ws1300_meshtastic_custom_sf = 0;
uint8_t g_ws1300_meshtastic_custom_cr = 0;
int8_t g_ws1300_meshtastic_custom_tx_power_dbm = 0;
bool g_ws1300_meshtastic_changed = false;

uint8_t g_ws1300_meshcore_interval_min = 0;
uint8_t g_ws1300_meshcore_profile_idx = 0;
uint32_t g_ws1300_meshcore_custom_freq_hz = 0;
uint16_t g_ws1300_meshcore_custom_bw_khz = 0;
uint8_t g_ws1300_meshcore_custom_sf = 0;
uint8_t g_ws1300_meshcore_custom_cr = 0;
int8_t g_ws1300_meshcore_custom_tx_power_dbm = 0;
bool g_ws1300_meshcore_changed = false;
bool g_ws1300_weather_policy_changed = false;
uint8_t g_ws1300_station_fw_ver = 21;

static AutoFallbackPhase s_fallback_phase = AutoFallbackPhase::PHASE_CLOUD_NVS;

static WsBase::MultiStation s_mock_station_1300 = {
	.NAME = Ws1300::NAME,
	.TYPE = Ws1300::TYPE,
	.RF_CONFIG = Ws1300::RF_CONFIG,
	.CONFIG = Ws1300::CONFIG,
	.FIELDS = Ws1300::FIELDS,
	.FIELDS_COUNT = Ws1300::FIELDS_COUNT,
	.packet_handler = nullptr,
	.packet_decoder = &Ws1300::packet_decoder,
	.freq_resolver = nullptr,
	.BROADCAST_INTERVAL_SEC = Ws1300::BROADCAST_INTERVAL_SEC,
	.BUSY_DURATION_SEC = Ws1300::BUSY_DURATION_SEC,
	.ADAPTER_TB = Ws1300::ADAPTER_TB,
	.ADAPTER_TB_VALUES_COUNT = Ws1300::ADAPTER_TB_VALUES_COUNT,
};

static WsBase::MultiStation s_mock_station_1001 = {
	.NAME = "WS1001",
	.TYPE = WsType::WS_TYPE_1001,
	.RF_CONFIG = Ws1300::RF_CONFIG,
	.CONFIG = Ws1300::CONFIG,
	.FIELDS = Ws1300::FIELDS,
	.FIELDS_COUNT = Ws1300::FIELDS_COUNT,
	.packet_handler = nullptr,
	.packet_decoder = &Ws1300::packet_decoder,
	.freq_resolver = nullptr,
	.BROADCAST_INTERVAL_SEC = 16,
	.BUSY_DURATION_SEC = 120,
	.ADAPTER_TB = Ws1300::ADAPTER_TB,
	.ADAPTER_TB_VALUES_COUNT = Ws1300::ADAPTER_TB_VALUES_COUNT,
};

WsBase::MultiStation *get_cur_station()
{
	return (Settings::get_ws_type() == WsType::WS_TYPE_1001) ? &s_mock_station_1001 : &s_mock_station_1300;
}
void unpair(bool wipe_nvs) { (void)wipe_nvs; }
void sx126x_rx_cont() {}
void retune_for_current_state() {}

RetResult apply_pair_mode(PairMode mode, uint32_t scan_target_id, int8_t requested_target_slot, WsType scan_profile)
{
	Settings::set_pair_mode(mode);
	g_scan_target_id = scan_target_id;
	g_scan_target_slot = requested_target_slot;
	g_scan_profile = scan_profile;
	return RET_OK;
}

WsCommon::RetRes apply_station_change(WsType station_type)
{
	Settings::set_ws_type(station_type);
	return WsCommon::RetRes::OK;
}

ActivityStatus get_activity_status() { return ActivityStatus::ACTIVE_OK; }

const char *get_activity_status_title(ActivityStatus status)
{
	for (size_t i = 0; i < ARRAY_LENGTH(ACTIVITY_STATUS_TITLES); ++i) {
		if (ACTIVITY_STATUS_TITLES[i].status == status) {
			return ACTIVITY_STATUS_TITLES[i].title;
		}
	}
	return "ACTIVE_OK";
}

uint32_t get_activity_status_duration_sec() { return Utils::get_tick_sec(); }
PairState get_pair_state() { return PairState::PAIRED; }
PairSource get_active_pair_source() { return Settings::get_pair_source(); }
uint8_t get_packet_reception() { return 97; }
u32 get_paired_id() { return MOCK_PAIRED_ID; }

const WsFreqDesc *get_freq_desc(char *name, WsFreqRegion freq_region)
{
	if (name != nullptr) {
		return Utils::lookup_desc_array(SNIFFER_FREQUENCIES, ARRAY_LENGTH(SNIFFER_FREQUENCIES),
										&WsFreqDesc::title, static_cast<const char *>(name));
	}
	return Utils::lookup_desc_array(SNIFFER_FREQUENCIES, ARRAY_LENGTH(SNIFFER_FREQUENCIES),
									&WsFreqDesc::freq_region, freq_region);
}

RetResult set_manual_listen_slot(int8_t slot) { g_manual_listen_slot = slot; return RET_OK; }
void notify_sniff_mode_toggled() {}

RetResult get_listen_info(uint32_t *freq_hz, char *desc, size_t desc_len)
{
	if (freq_hz) *freq_hz = 868100000u;
	if (desc && desc_len > 0) strlcpy(desc, "EU868 LoRa CH0 (868.10 MHz, SF7 BW125)", desc_len);
	return RET_OK;
}

bool try_sniff_decode(WsCommon::Packet *pkt, WsBase::MultiStation **matched_station,
					  WsFields::FieldPack *field_pack, WsGps::GpsData *gps_data)
{
	(void)pkt;
	(void)gps_data;
	if (matched_station) *matched_station = get_cur_station();
	return QemuDirector::get_latest_field_pack(field_pack);
}

uint8_t get_sniff_slot() { return g_sniff_slot; }
ScanPhase get_scan_phase() { return ScanPhase::WS1300; }
WsType get_scan_profile() { return g_scan_profile; }
uint32_t get_scan_cycle_count() { return 0; }
uint32_t get_scan_eta_sec() { return 0; }
uint32_t get_scan_total_cycle_sec() { return 360; }
bool is_scan_active() { return Settings::get_pair_mode() == PairMode::PAIR_MODE_SCAN; }
bool is_scan_completed() { return false; }

size_t get_recent_stations(RecentStation *stations, size_t max_count)
{
	if (!stations || max_count == 0) return 0;
	memset(&stations[0], 0, sizeof(RecentStation));
	stations[0].valid = true;
	stations[0].type = WsType::WS_TYPE_1300;
	stations[0].id = MOCK_PAIRED_ID;
	stations[0].has_sn = true;
	Settings::get_ws_sn(stations[0].sn, WS_SN_LEN);
	stations[0].has_pubkey = true;
	Settings::get_ws_pubkey(stations[0].pubkey, WS_PUB_KEY_LEN);
	stations[0].pairable = true;
	stations[0].packet_type = static_cast<uint8_t>(Ws1300::StaPacketType::SENSORS);
	stations[0].last_seen_tick_sec = Utils::get_tick_sec();
	stations[0].rssi = -71;
	stations[0].snr = 9;
	stations[0].channel_slot = 0;
	return 1;
}

void clear_recent_stations() {}

AutoFallbackPhase get_fallback_phase() { return s_fallback_phase; }
uint32_t get_fallback_seconds_remaining() { return 0; }
const char *get_fallback_phase_name() { return "cloud_nvs_latched"; }
void set_fallback_phase(AutoFallbackPhase phase) { s_fallback_phase = phase; }
const char *get_pairing_state_name() { return "cloud_verified"; }

RetResult trigger_gps_request() { g_ws1300_gps_req_forced = true; return RET_OK; }
RetResult set_ws1300_kick_armed(bool armed, uint32_t target_id)
{
	g_ws1300_kick_armed = armed;
	g_ws1300_kick_target_id = target_id;
	return RET_OK;
}
RetResult set_ws1300_tx_power_override(int16_t dbm) { g_ws1300_tx_power_override = dbm; return RET_OK; }
RetResult set_ws1300_tx_interval_override(int16_t sec) { g_ws1300_tx_interval_override_sec = sec; return RET_OK; }
RetResult set_ws1300_station_meshtastic_interval(uint8_t interval_min)
{
	g_ws1300_meshtastic_interval_min = interval_min;
	return RET_OK;
}
RetResult set_ws1300_station_meshcore_interval(uint8_t interval_min)
{
	g_ws1300_meshcore_interval_min = interval_min;
	return RET_OK;
}
// No radio in QEMU: only the stored pairing mode changes.
RetResult apply_pair_mode(PairMode mode, uint32_t, int8_t, WsType, bool)
{
	return Settings::set_pair_mode(mode);
}

} // namespace WsHandler

namespace MeshTelemetry
{

esp_err_t init() { return ESP_OK; }
bool request_send(uint32_t wait_ms) { (void)wait_ms; s_mesh_sent_count++; return true; }
bool request_meshcore_send(uint32_t wait_ms) { (void)wait_ms; s_meshcore_sent_count++; return true; }
uint32_t get_seconds_since_last_send() { return 42; }
uint32_t get_sent_count() { return s_mesh_sent_count; }
uint32_t get_node_num() { return 0x584D0901u; }
const char *get_node_id_str() { return "!584d0901"; }
uint32_t get_mesh_freq_hz() { return 869525000u; }
uint32_t get_meshcore_freq_hz() { return 869525000u; }

const char *get_long_name()
{
	if (Settings::get_mesh_custom_name_enabled() && Settings::get_mesh_custom_name()[0] != '\0') {
		return Settings::get_mesh_custom_name();
	}
	return s_mesh_long_name;
}

const char *get_short_name()
{
	if (Settings::get_mesh_custom_name_enabled() && Settings::get_mesh_custom_short_name()[0] != '\0') {
		return Settings::get_mesh_custom_short_name();
	}
	return s_mesh_short_name;
}

void get_default_long_name(char *out, size_t max_len)
{
	if (out && max_len > 0) strlcpy(out, s_mesh_long_name, max_len);
}

void get_default_short_name(char *out, size_t max_len)
{
	if (out && max_len > 0) strlcpy(out, s_mesh_short_name, max_len);
}

bool update_names() { return true; }
uint8_t get_hop_limit() { return Settings::get_mesh_env_telemetry_hop_limit(); }
uint32_t get_meshcore_seconds_since_last_send() { return 115; }
uint32_t get_meshcore_sent_count() { return s_meshcore_sent_count; }

EvaluatorStatus get_evaluator_status(MeshProtocol proto)
{
	(void)proto;
	EvaluatorStatus st = {};
	st.events_this_hour = 2;
	st.cooldown_level = 0;
	st.last_reasons = 1;
	strlcpy(st.last_reasons_str, "periodic_heartbeat", sizeof(st.last_reasons_str));
	return st;
}

void reset_baseline() {}

} // namespace MeshTelemetry

// ---------------------------------------------------------------------------
// AiAppliance (QEMU RAM + live LCD card overlay integration)
// ---------------------------------------------------------------------------
#if WXM_HAS_AI_APPLIANCE
namespace AiAppliance
{

std::atomic<bool> g_ai_active_atomic{true};

void init() {}
void set_ota_active(bool active) { (void)active; }

Config get_config()
{
	lock_stubs();
	Config copy = s_ai_cfg;
	unlock_stubs();
	return copy;
}

RuntimeStatus get_runtime_status()
{
	lock_stubs();
	RuntimeStatus copy = s_ai_status;
	unlock_stubs();
	return copy;
}

void on_weather_observation(float, float, float) {}

void open_quick_action_drawer()
{
	QemuDirector::show_ai_card(
		"OpenClaw Quick Actions",
		"WG1200 AI Appliance (QEMU)",
		"Live rooftop weather, 24h rollups, Home Assistant LAN bridge, and 480x480 display overlays are ready.",
		"#00F5A0");
}

cJSON *action_weather_read()
{
	WsFields::FieldPack pack;
	cJSON *root = cJSON_CreateObject();
	cJSON_AddBoolToObject(root, "ok", true);
	cJSON_AddStringToObject(root, "gateway_id", MdnsDiscovery::get_stable_gateway_id());
	cJSON_AddStringToObject(root, "firmware", APP_VERSION);
	if (QemuDirector::get_latest_field_pack(&pack)) {
		float v = NAN;
		uint16_t u16 = 0;
		uint8_t u8 = 0;
		if (WsFields::get_field_val_from_pack<float>(&pack, WsFields::FieldType::WEATHER_TEMP, nullptr, &v) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "temperature_c", v);
		if (WsFields::get_field_val_from_pack<float>(&pack, WsFields::FieldType::WEATHER_HUM, nullptr, &v) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "humidity_pct", v);
		if (WsFields::get_field_val_from_pack<float>(&pack, WsFields::FieldType::WEATHER_WIND_SPEED, nullptr, &v) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "wind_speed_ms", v);
		if (WsFields::get_field_val_from_pack<float>(&pack, WsFields::FieldType::WEATHER_WIND_GUST, nullptr, &v) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "wind_gust_ms", v);
		if (WsFields::get_field_val_from_pack<uint16_t>(&pack, WsFields::FieldType::WEATHER_WIND_DIR, nullptr, &u16) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "wind_dir_deg", u16);
		if (WsFields::get_field_val_from_pack<float>(&pack, WsFields::FieldType::WEATHER_PRESSURE, nullptr, &v) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "pressure_hpa", v);
		if (WsFields::get_field_val_from_pack<uint8_t>(&pack, WsFields::FieldType::WEATHER_UV_INDEX, nullptr, &u8) == WsCommon::RetRes::OK)
			cJSON_AddNumberToObject(root, "uv_index", u8);
		cJSON_AddNumberToObject(root, "precip_daily_mm", QemuDirector::get_daily_precip_mm());
		cJSON_AddNumberToObject(root, "precip_rate_mmh", QemuDirector::get_precip_rate_mmh());
	}
	return root;
}

cJSON *action_weather_history(const cJSON *params)
{
	(void)params;
	std::vector<WeatherAggregate> aggs = WeatherLogger::get_aggregates();
	cJSON *root = cJSON_CreateObject();
	cJSON_AddBoolToObject(root, "ok", true);
	cJSON_AddNumberToObject(root, "samples", static_cast<double>(aggs.size()));
	return root;
}

cJSON *action_buzzer_play(const cJSON *params)
{
	(void)params;
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddBoolToObject(res, "emulated", true);
	return res;
}

cJSON *action_display_draw_image_bytes(const uint8_t *, size_t len, int, int, const char *title)
{
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddNumberToObject(res, "bytes", static_cast<double>(len));
	if (title) cJSON_AddStringToObject(res, "title", title);
	return res;
}

cJSON *action_display_draw_image(const cJSON *params)
{
	(void)params;
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	return res;
}

cJSON *action_display_show_card(const cJSON *params)
{
	const char *title = "AI Display Card";
	const char *subtitle = "WG1200 v0.9.1";
	const char *body = "";
	const char *accent = "#38BDF8";
	if (cJSON_IsObject(params)) {
		const cJSON *jt = cJSON_GetObjectItemCaseSensitive(params, "title");
		const cJSON *js = cJSON_GetObjectItemCaseSensitive(params, "subtitle");
		const cJSON *jb = cJSON_GetObjectItemCaseSensitive(params, "body");
		const cJSON *ja = cJSON_GetObjectItemCaseSensitive(params, "accent");
		if (cJSON_IsString(jt) && jt->valuestring) title = jt->valuestring;
		if (cJSON_IsString(js) && js->valuestring) subtitle = js->valuestring;
		if (cJSON_IsString(jb) && jb->valuestring) body = jb->valuestring;
		if (cJSON_IsString(ja) && ja->valuestring) accent = ja->valuestring;
	}
	QemuDirector::show_ai_card(title, subtitle, body, accent);
	lock_stubs();
	s_ai_status.overlay_active = true;
	unlock_stubs();

	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddBoolToObject(res, "overlay_active", true);
	return res;
}

cJSON *action_display_ask_touch(const cJSON *params, uint32_t wait_ms)
{
	(void)params;
	(void)wait_ms;
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddStringToObject(res, "status", "pending");
	cJSON_AddStringToObject(res, "request_id", "qemu-ask-1");
	return res;
}

cJSON *action_display_ask_touch_async(
    const cJSON *params,
    uint32_t wait_ms,
    AskCompleteCb complete_cb,
    void *user_ctx,
    bool *out_async_started)
{
	(void)complete_cb;
	(void)user_ctx;
	if (out_async_started) *out_async_started = false;
	return action_display_ask_touch(params, wait_ms);
}

cJSON *action_display_ask_status(const char *request_id)
{
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddStringToObject(res, "status", "idle");
	cJSON_AddStringToObject(res, "request_id", request_id ? request_id : "");
	return res;
}

cJSON *action_display_clear()
{
	QemuDirector::clear_ai_card();
	lock_stubs();
	s_ai_status.overlay_active = false;
	unlock_stubs();
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddBoolToObject(res, "overlay_active", false);
	return res;
}

cJSON *action_lan_discover(const cJSON *params)
{
	(void)params;
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON *arr = cJSON_CreateArray();
	cJSON *ha = cJSON_CreateObject();
	cJSON_AddStringToObject(ha, "service", "_home-assistant._tcp");
	cJSON_AddStringToObject(ha, "host", "homeassistant.local");
	cJSON_AddStringToObject(ha, "ip", "10.0.2.2");
	cJSON_AddNumberToObject(ha, "port", 8123);
	cJSON_AddItemToArray(arr, ha);
	cJSON_AddItemToObject(res, "devices", arr);
	return res;
}

cJSON *action_lan_fetch(const cJSON *params)
{
	(void)params;
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddNumberToObject(res, "status", 200);
	return res;
}

cJSON *action_lan_camera_snapshot(const cJSON *params)
{
	(void)params;
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	return res;
}

cJSON *trigger_quick_action(const char *action_id, const char *custom_prompt)
{
	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddStringToObject(res, "action_id", action_id ? action_id : "weather_brief");
	if (custom_prompt) cJSON_AddStringToObject(res, "prompt", custom_prompt);
	return res;
}

cJSON *get_config_json()
{
	Config cfg = get_config();
	RuntimeStatus st = get_runtime_status();

	cJSON *root = cJSON_CreateObject();
	cJSON_AddBoolToObject(root, "ok", true);
	cJSON_AddStringToObject(root, "gateway_id", MdnsDiscovery::get_stable_gateway_id());
	cJSON_AddStringToObject(root, "firmware", APP_VERSION);

	cJSON_AddBoolToObject(root, "openclaw_enabled", cfg.openclaw_enabled);
	cJSON_AddStringToObject(root, "openclaw_gw_uri", cfg.openclaw_gw_uri);
	cJSON_AddBoolToObject(root, "openclaw_has_setup_code", cfg.openclaw_setup_code[0] != '\0');
	cJSON_AddBoolToObject(root, "openclaw_has_token", true);
	cJSON_AddBoolToObject(root, "openclaw_connected", st.openclaw_connected);
	cJSON_AddStringToObject(root, "openclaw_state", st.openclaw_state);
	cJSON_AddStringToObject(root, "openclaw_device_id", st.openclaw_device_id);

	cJSON_AddBoolToObject(root, "lan_bridge_enabled", cfg.lan_bridge_enabled);
	cJSON_AddStringToObject(root, "default_camera_url", cfg.default_camera_url);

	cJSON_AddBoolToObject(root, "cloud_bridge_enabled", cfg.cloud_bridge_enabled);
	cJSON_AddStringToObject(root, "cloud_bridge_url", cfg.cloud_bridge_url);
	cJSON_AddBoolToObject(root, "cloud_paired", cfg.cloud_device_token[0] != '\0');
	cJSON_AddBoolToObject(root, "cloud_bridge_connected", st.cloud_bridge_connected);
	cJSON_AddStringToObject(root, "cloud_pair_code", st.cloud_pair_code);
	cJSON_AddNumberToObject(root, "cloud_pair_expires_at", st.cloud_pair_expires_at);

	cJSON_AddNumberToObject(root, "wind_gust_ms_threshold", cfg.wind_gust_ms_threshold);
	cJSON_AddNumberToObject(root, "rain_rate_mmh_threshold", cfg.rain_rate_mmh_threshold);
	cJSON_AddNumberToObject(root, "pressure_drop_hpa_threshold", cfg.pressure_drop_hpa_threshold);

	cJSON_AddBoolToObject(root, "overlay_active", st.overlay_active);
	cJSON_AddStringToObject(root, "active_ask_request_id", st.active_ask_request_id);

	cJSON *cfg_obj = cJSON_CreateObject();
	cJSON_AddBoolToObject(cfg_obj, "openclaw_enabled", cfg.openclaw_enabled);
	cJSON_AddStringToObject(cfg_obj, "openclaw_uri", cfg.openclaw_gw_uri);
	cJSON_AddStringToObject(cfg_obj, "openclaw_gw_uri", cfg.openclaw_gw_uri);
	cJSON_AddNumberToObject(cfg_obj, "gust_alert_threshold_ms", cfg.wind_gust_ms_threshold);
	cJSON_AddNumberToObject(cfg_obj, "rain_alert_threshold_mmh", cfg.rain_rate_mmh_threshold);
	cJSON_AddNumberToObject(cfg_obj, "pressure_drop_hpa_threshold", cfg.pressure_drop_hpa_threshold);
	cJSON_AddBoolToObject(cfg_obj, "cloud_bridge_enabled", cfg.cloud_bridge_enabled);
	cJSON_AddStringToObject(cfg_obj, "cloud_bridge_url", cfg.cloud_bridge_url);
	cJSON_AddBoolToObject(cfg_obj, "lan_bridge_enabled", cfg.lan_bridge_enabled);
	cJSON_AddStringToObject(cfg_obj, "default_camera_url", cfg.default_camera_url);
	cJSON_AddItemToObject(root, "config", cfg_obj);

	cJSON *st_obj = cJSON_CreateObject();
	cJSON_AddBoolToObject(st_obj, "openclaw_paired", st.openclaw_connected);
	cJSON_AddBoolToObject(st_obj, "openclaw_connected", st.openclaw_connected);
	cJSON_AddStringToObject(st_obj, "openclaw_state_name", st.openclaw_state);
	cJSON_AddStringToObject(st_obj, "openclaw_device_id", st.openclaw_device_id);
	cJSON_AddBoolToObject(st_obj, "cloud_bridge_connected", st.cloud_bridge_connected);
	cJSON_AddStringToObject(st_obj, "cloud_pairing_code", st.cloud_pair_code);
	cJSON_AddBoolToObject(st_obj, "overlay_active", st.overlay_active);
	cJSON_AddItemToObject(root, "status", st_obj);
	return root;
}

cJSON *update_config_json(const cJSON *body, const char *query_str)
{
	(void)query_str;
	if (!cJSON_IsObject(body)) {
		cJSON *err = cJSON_CreateObject();
		cJSON_AddBoolToObject(err, "ok", false);
		cJSON_AddStringToObject(err, "error", "invalid_json_body");
		return err;
	}

	lock_stubs();
	const cJSON *v = nullptr;
	v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_enabled");
	if (cJSON_IsBool(v)) {
		s_ai_cfg.openclaw_enabled = cJSON_IsTrue(v);
		s_ai_status.openclaw_connected = s_ai_cfg.openclaw_enabled;
		strlcpy(s_ai_status.openclaw_state, s_ai_cfg.openclaw_enabled ? "connected" : "disabled", sizeof(s_ai_status.openclaw_state));
	}
	v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_gw_uri");
	if (!cJSON_IsString(v)) v = cJSON_GetObjectItemCaseSensitive(body, "openclaw_uri");
	if (cJSON_IsString(v) && v->valuestring) strlcpy(s_ai_cfg.openclaw_gw_uri, v->valuestring, sizeof(s_ai_cfg.openclaw_gw_uri));

	v = cJSON_GetObjectItemCaseSensitive(body, "lan_bridge_enabled");
	if (cJSON_IsBool(v)) s_ai_cfg.lan_bridge_enabled = cJSON_IsTrue(v);

	v = cJSON_GetObjectItemCaseSensitive(body, "default_camera_url");
	if (cJSON_IsString(v) && v->valuestring) strlcpy(s_ai_cfg.default_camera_url, v->valuestring, sizeof(s_ai_cfg.default_camera_url));

	v = cJSON_GetObjectItemCaseSensitive(body, "cloud_bridge_enabled");
	if (cJSON_IsBool(v)) s_ai_cfg.cloud_bridge_enabled = cJSON_IsTrue(v);

	v = cJSON_GetObjectItemCaseSensitive(body, "cloud_bridge_url");
	if (cJSON_IsString(v) && v->valuestring) strlcpy(s_ai_cfg.cloud_bridge_url, v->valuestring, sizeof(s_ai_cfg.cloud_bridge_url));

	v = cJSON_GetObjectItemCaseSensitive(body, "wind_gust_ms_threshold");
	if (!cJSON_IsNumber(v)) v = cJSON_GetObjectItemCaseSensitive(body, "gust_alert_threshold_ms");
	if (cJSON_IsNumber(v)) s_ai_cfg.wind_gust_ms_threshold = static_cast<float>(v->valuedouble);

	v = cJSON_GetObjectItemCaseSensitive(body, "rain_rate_mmh_threshold");
	if (!cJSON_IsNumber(v)) v = cJSON_GetObjectItemCaseSensitive(body, "rain_alert_threshold_mmh");
	if (cJSON_IsNumber(v)) s_ai_cfg.rain_rate_mmh_threshold = static_cast<float>(v->valuedouble);

	v = cJSON_GetObjectItemCaseSensitive(body, "pressure_drop_hpa_threshold");
	if (cJSON_IsNumber(v)) s_ai_cfg.pressure_drop_hpa_threshold = static_cast<float>(v->valuedouble);

	const bool active = s_ai_cfg.openclaw_enabled || s_ai_cfg.cloud_bridge_enabled || s_ai_cfg.lan_bridge_enabled;
	g_ai_active_atomic.store(active, std::memory_order_relaxed);
	unlock_stubs();

	if (QemuDirector::is_ready()) {
		UiCommon::lock();
		UiViewSniffer::sync_ai_button_visibility();
		UiCommon::unlock();
	}
	return get_config_json();
}

cJSON *initiate_cloud_pairing()
{
	lock_stubs();
	s_ai_cfg.cloud_bridge_enabled = true;
	strlcpy(s_ai_status.cloud_pair_code, "482913", sizeof(s_ai_status.cloud_pair_code));
	s_ai_status.cloud_pair_expires_at = static_cast<uint32_t>(time(nullptr) + 600);
	s_ai_status.overlay_active = true;
	g_ai_active_atomic.store(true, std::memory_order_relaxed);
	unlock_stubs();

	QemuDirector::show_ai_card(
		"Pair Cloud AI & MCP",
		"Claude / ChatGPT / Gemini / Home Assistant",
		"Pairing Code:  482913\n\nOpen esp.weatherxm.com/pair\nand enter this 6-digit code within 10 minutes.",
		"#38BDF8");

	cJSON *res = cJSON_CreateObject();
	cJSON_AddBoolToObject(res, "ok", true);
	cJSON_AddStringToObject(res, "pairing_code", "482913");
	cJSON_AddStringToObject(res, "pair_code", "482913");
	cJSON_AddStringToObject(res, "code", "482913");
	cJSON_AddStringToObject(res, "pair_url", "https://esp.weatherxm.com/pair");
	cJSON_AddNumberToObject(res, "expires_in_sec", 600);
	return res;
}

// No cloud bridge socket in QEMU, so there is never a client to revoke.
bool revoke_cloud_client(const char *)
{
	return false;
}

// Settings -> Connect AI. Like the firmware, the request leaves the LVGL task at once and the
// pairing card is drawn from another task; here a short-lived task stands in for ai_cmd_worker.
static std::atomic<bool> s_cloud_pair_request_pending{false};

bool request_cloud_pairing_async()
{
	bool expected = false;
	if(!s_cloud_pair_request_pending.compare_exchange_strong(expected, true))
	{
		return false;
	}
	BaseType_t ok = xTaskCreate([](void *) {
		vTaskDelay(pdMS_TO_TICKS(600)); // stand-in for the HTTPS round trip
		cJSON *res = initiate_cloud_pairing();
		if(res != nullptr)
		{
			cJSON_Delete(res);
		}
		s_cloud_pair_request_pending.store(false);
		vTaskDelete(nullptr);
	}, "qemu_ai_pair", 6144, nullptr, 4, nullptr);
	if(ok != pdPASS)
	{
		s_cloud_pair_request_pending.store(false);
		return false;
	}
	return true;
}

bool is_cloud_pairing_request_pending()
{
	return s_cloud_pair_request_pending.load();
}

} // namespace AiAppliance
#endif
