/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY "director" for the WG1200 virtual LCD firmware.
 *
 * On the device, main/state_sniffer.cpp owns the views and fills them from the
 * LoRa station handler, Wi-Fi, ThingsBoard, GPS and the public API. None of
 * that exists under QEMU (and state_sniffer.cpp cannot be built here: it pulls
 * in every one of those subsystems plus the git-ignored env.*.h), so this file
 * drives the SAME view objects through the SAME calls:
 *
 *   setup_ui()            <- StateSniffer::setup_ui()
 *   update_ws_content()   <- StateSniffer::update_ws_content()
 *   update_gps_content(), update_datetime_content(), update_wifi_content()
 *   boot splash           <- Utils::normal_boot()
 *   claim / alerts        <- claim_btn_cb(), alert_handler(), event_handler()
 *
 * with the data sources replaced by a deterministic mock weather station. Keep
 * the mirrored functions in step with state_sniffer.cpp when it changes; every
 * pixel still comes from the production views in main/ui.
 */
#include <math.h>
#include <new>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"

#include "lv_port.h"
#include "app_config.h"
#include "const.h"
#include "settings.h"
#include "units.h"
#include "utils.h"
#include "backlight_bridge.h"
#include "ui/include/ui_common.h"
#include "ui/resources/ui_resources.h"
#include "ui/views/include/ui_view_alert.h"
#include "ui/views/include/ui_view_claiming.h"
#include "ui/views/include/ui_view_recovery.h"
#include "ui/views/include/ui_view_sniffer.h"
#include "ui/views/include/ui_view_splash.h"
#include "ui/views/include/ui_view_wifi_config.h"
#include "ws/include/ws_data.h"
#include "ws/include/ws_fields.h"

#include "qemu_board.h"
#include "qemu_director.h"
#include "qemu_stubs.h"

#if !CONFIG_WXM_QEMU_TARGET
#error "qemu_director.cpp belongs to the QEMU-only wg1200_qemu target (CONFIG_WXM_QEMU_TARGET)."
#endif

namespace QemuDirector
{
static const char TAG[] = "QemuDirector";

// ---------------------------------------------------------------------------
// View objects - same types, same storage class as in state_sniffer.cpp
// ---------------------------------------------------------------------------
EXT_RAM_BSS_ATTR UiViewSniffer::View _view_sniffer;
EXT_RAM_BSS_ATTR UiViewClaiming::View _view_claiming;
EXT_RAM_BSS_ATTR UiViewAlert::View _view_alert_ws_low_bat;
EXT_RAM_BSS_ATTR UiViewAlert::View _view_alert_ws_inactive;
EXT_RAM_BSS_ATTR UiViewAlert::View _view_alert_ws_abnormal_values;
EXT_RAM_BSS_ATTR UiViewAlert::View _view_alert_ws_low_reception;
EXT_RAM_BSS_ATTR UiViewAlert::View _view_alert_net_con;
EXT_RAM_BSS_ATTR UiViewAlert::View _view_alert_sd_op;
EXT_RAM_BSS_ATTR UiViewSplash::View _view_splash;
EXT_RAM_BSS_ATTR UiViewWifiConfig::View _view_wifi_config;
EXT_RAM_BSS_ATTR UiViewRecovery::View _view_recovery;

/** Same intervals as state_sniffer.cpp */
const int ALERT_WS_LOW_BAT_SHOW_EVERY = 86400;
const int ALERT_WS_INACTIVE_SHOW_EVERY = 3600;
const int ALERT_WS_BAD_VALUES_SHOW_EVERY = 86400;
const int ALERT_WS_RECEPTION_SHOW_EVERY = 3600;
const int ALERT_NET_CON_SHOW_EVERY = 300;

enum class Scene
{
	BOOT,
	SPLASH,
	SNIFFER,
	WIFI_CONFIG,
	RECOVERY
};

static volatile bool _ready = false;
static volatile bool _frozen = false;
static volatile bool _data_live = true;
static Scene _scene = Scene::BOOT;
static lv_obj_t *_sniffer_scr = NULL;
static lv_obj_t *_ai_card_overlay = NULL;

// ---------------------------------------------------------------------------
// Mock weather station
//
// Every value is a pure function of the simulated clock, so the same command
// sequence always produces the same screen. One packet = one simulated minute.
// ---------------------------------------------------------------------------
static const time_t MOCK_EPOCH_START = 1795775400; // 2026-11-27 10:30:00 UTC
static const uint32_t MOCK_STEP_SEC = 60;
static const uint32_t MOCK_LIVE_PERIOD_MS = 2000;

static const uint32_t MOCK_WS_ID = 0x1A2B3C4D;
static char MOCK_SERIAL_STR[] = "02:57:58:4D:A1:B2:00:00:00:01";   /* synthetic, not a real unit */
static char MOCK_WIFI_SSID[] = "WeatherXM-Lab";
static const int MOCK_WIFI_RSSI = -58;
static const float MOCK_LAT = 37.9838f;
static const float MOCK_LON = 23.7275f;
static const uint8_t MOCK_PACKET_RECEPTION = 97;
static const int16_t MOCK_STATION_RSSI = -71;
static const int8_t MOCK_STATION_SNR = 9;

struct MockPacket
{
	float temp_c;
	float hum;
	float wind_speed;
	float wind_gust;
	uint16_t wind_dir;
	float solar_rad;
	uint8_t uv;
	bool low_bat;
	float precip_rate;
	float pressure;
};

static uint32_t _mock_packets = 0;
static time_t _mock_now = MOCK_EPOCH_START;
static float _mock_daily_precip = 0.0f;
static MockPacket _last_valid_ws_pack = {};
static bool _ws_content_presentable = false;
static WsData::DailyExtremes _mock_extremes = {};

static MockPacket mock_packet_at(time_t now)
{
	const float two_pi = 6.2831853f;
	const float t = (float)(now - MOCK_EPOCH_START);
	const float local_hour = fmodf((float)((now + Settings::get_tz_offset() * 3600) % 86400) / 3600.0f, 24.0f);
	const float day = sinf(two_pi * (local_hour - 9.0f) / 24.0f); // -1 at 03:00, +1 at 15:00

	MockPacket p = {};
	p.temp_c = 14.2f + 6.5f * day + 0.4f * sinf(two_pi * t / 1800.0f);
	p.hum = 62.0f - 18.0f * day + 2.0f * sinf(two_pi * t / 2400.0f);
	p.wind_speed = 3.4f + 1.6f * sinf(two_pi * t / 3600.0f) + 0.5f * sinf(two_pi * t / 420.0f);
	if(p.wind_speed < 0.0f)
	{
		p.wind_speed = 0.0f;
	}
	p.wind_gust = p.wind_speed * 1.45f + 0.8f;
	p.wind_dir = (uint16_t)(225.0f + 40.0f * sinf(two_pi * t / 5400.0f));

	// Late-November sun: up 07:00-17:00 local, thin passing cloud.
	float sun = 0.0f;
	if(local_hour > 7.0f && local_hour < 17.0f)
	{
		sun = sinf(3.14159265f * (local_hour - 7.0f) / 10.0f);
	}
	p.solar_rad = 620.0f * sun * (0.88f + 0.12f * sinf(two_pi * t / 900.0f));
	p.uv = (uint8_t)(p.solar_rad / 130.0f + 0.5f);
	p.low_bat = false;

	// One passing shower: starts 25 min into the run, peaks at 3.6 mm/h, 40 min long.
	const float shower_min = t / 60.0f - 25.0f;
	p.precip_rate = 0.0f;
	if(shower_min > 0.0f && shower_min < 40.0f)
	{
		p.precip_rate = 3.6f * sinf(3.14159265f * shower_min / 40.0f);
	}
	p.pressure = 1014.6f + 1.8f * sinf(two_pi * t / 43200.0f);
	return p;
}

/** Same bookkeeping WsData::update_daily_extremes() does on the device. */
static void mock_update_extremes(const MockPacket &p)
{
	WsData::DailyExtremes &e = _mock_extremes;
	if(isnan(e.temp_min) || p.temp_c < e.temp_min) e.temp_min = p.temp_c;
	if(isnan(e.temp_max) || p.temp_c > e.temp_max) e.temp_max = p.temp_c;
	if(isnan(e.pressure_min) || p.pressure < e.pressure_min) e.pressure_min = p.pressure;
	if(isnan(e.pressure_max) || p.pressure > e.pressure_max) e.pressure_max = p.pressure;
	if(isnan(e.hum_min) || p.hum < e.hum_min) e.hum_min = p.hum;
	if(isnan(e.hum_max) || p.hum > e.hum_max) e.hum_max = p.hum;
	if(isnan(e.wind_gust_max) || p.wind_gust > e.wind_gust_max) e.wind_gust_max = p.wind_gust;
	if(isnan(e.precip_rate_max) || p.precip_rate > e.precip_rate_max) e.precip_rate_max = p.precip_rate;
	if(isnan(e.solar_rad_max) || p.solar_rad > e.solar_rad_max) e.solar_rad_max = p.solar_rad;
	if(p.uv > e.uv_max) e.uv_max = p.uv;
	e.has_data = true;
}

// ---------------------------------------------------------------------------
// Mirrors of state_sniffer.cpp. Need UI locking to call them.
// ---------------------------------------------------------------------------

/** Mirror of StateSniffer::update_ws_content(). */
static void update_ws_content()
{
	_view_sniffer._view_settings._dd_units_temperature.set_selected(Settings::get_temp_unit());
	_view_sniffer._view_settings._dd_units_wind_speed.set_selected(Settings::get_wind_speed_unit());
	_view_sniffer._view_settings._dd_units_precipitation.set_selected(Settings::get_precip_unit());
	_view_sniffer._view_settings._dd_units_pressure.set_selected(Settings::get_press_unit());

	const WindSpeedUnitDesc *wind_descr = Units::get_wind_speed_unit_desc(nullptr, Settings::get_wind_speed_unit());
	if(NULL != wind_descr)
	{
		_view_sniffer.update_wind_units((char *)wind_descr->symbol);
	}

	const PrecipUnitDesc *precip_descr = Units::get_precip_unit_desc(nullptr, Settings::get_precip_unit());
	if(NULL != precip_descr)
	{
		_view_sniffer.update_precip_units((char *)precip_descr->symbol);
	}

	const PressureUnitDesc *press_descr = Units::get_press_unit_desc(nullptr, Settings::get_press_unit());
	if(NULL != press_descr)
	{
		_view_sniffer.update_pressure_units((char *)press_descr->symbol);
	}

	const TempUnitDesc *temp_descr = Units::get_temp_unit_desc(nullptr, Settings::get_temp_unit());
	if(NULL != temp_descr)
	{
		_view_sniffer.update_dew_units((char *)temp_descr->symbol);
	}

	if(_ws_content_presentable)
	{
		const MockPacket &ws = _last_valid_ws_pack;

		if(NULL != temp_descr)
		{
			_view_sniffer.update_temp(Units::convert_temp(ws.temp_c, Settings::get_temp_unit()),
				(char *)temp_descr->symbol);
			_view_sniffer.update_humidity(ws.hum);
			_view_sniffer.update_dew(Units::convert_temp(Units::calculate_dew(ws.hum, ws.temp_c),
							Settings::get_temp_unit()));
			_view_sniffer.update_feels_like(
				Units::convert_temp(Units::calculate_feels_like(ws.temp_c, ws.wind_speed, ws.hum),
				Settings::get_temp_unit()),
				(char *)temp_descr->symbol);
		}
		_view_sniffer.update_wind_speed_and_gust(Units::convert_wind_speed(ws.wind_speed, Settings::get_wind_speed_unit()),
											Units::convert_wind_speed(ws.wind_gust, Settings::get_wind_speed_unit()));
		_view_sniffer.update_wind_dir(ws.wind_dir);
		_view_sniffer.update_uv(ws.uv);
		_view_sniffer.update_irradiance(ws.solar_rad);
		_view_sniffer.set_ws_status(ws.low_bat, MOCK_PACKET_RECEPTION);

		const WsFreqDesc *freq_desc = Utils::lookup_desc_array(SNIFFER_FREQUENCIES, ARRAY_LENGTH(SNIFFER_FREQUENCIES),
			&WsFreqDesc::freq_region, Settings::get_freq_region());
		_view_sniffer.set_station_radio_info(freq_desc != nullptr ? freq_desc->title : "--",
			"Mid", MOCK_STATION_RSSI, MOCK_STATION_SNR, true);

		_view_sniffer.update_precip(Units::convert_precip(_mock_daily_precip, Settings::get_precip_unit()),
									Units::convert_precip(ws.precip_rate, Settings::get_precip_unit()));
		_view_sniffer.update_pressure(Units::convert_press(ws.pressure, Settings::get_press_unit()));
		_view_sniffer.update_daily_extremes(_mock_extremes);
	}
	else
	{
		_view_sniffer.empty_weather_content();
		// On the device this is the gateway's own barometer (Pressure::get_latest_val()).
		_view_sniffer.update_pressure(Units::convert_press(mock_packet_at(_mock_now).pressure, Settings::get_press_unit()));
	}
}

/** Mirror of StateSniffer::update_gps_content() with a valid fix. */
static void update_gps_content()
{
	time_t local_gps_ts = _mock_now + Settings::get_tz_offset() * 3600;
	char time_fmt_str[30];
	strftime(time_fmt_str, sizeof(time_fmt_str), "%F %H:%M", gmtime(&local_gps_ts));
	_view_sniffer.set_gps_info(MOCK_LAT, MOCK_LON, time_fmt_str);
}

/** Mirror of StateSniffer::update_datetime_content() ("%d %b %H:%M", local time). */
static void update_datetime_content()
{
	_view_sniffer._view_settings._dd_timezone.set_selected(Settings::get_tz_offset() + 12);

	static char buff_time[20] = "";
	time_t local_ts = _mock_now + Settings::get_tz_offset() * 3600;
	strftime(buff_time, sizeof(buff_time), "%d %b %H:%M", gmtime(&local_ts));
	_view_sniffer._view_statusbar.update_datetime(buff_time);
}

/** Mirror of StateSniffer::update_wifi_content() in the CONNECTED state. */
static void update_wifi_content()
{
	_view_sniffer.set_wifi_info(MOCK_WIFI_SSID, MOCK_WIFI_RSSI);
}

/** The once-a-second part of StateSniffer::ui_update_task(). */
static void periodic_update()
{
	update_gps_content();
	update_datetime_content();
	update_wifi_content();
}

/**
 * The history charts of the Detailed tab (UiTypes::TempDualTile / WindDualTile)
 * sample the latest value from a private 20 s lv_timer, i.e. on WALL time. The
 * mock station runs on SIMULATED time (one packet = one minute, fed every 2 s or
 * all at once by `prefill`), so here those timers are paused once and their own
 * callbacks are run once per mock packet instead: one chart point per packet.
 * The timers are found by owner (user_data inside the Detailed view object).
 */
static void for_each_chart_timer(void (*fn)(lv_timer_t *))
{
	const uintptr_t first = (uintptr_t)&_view_sniffer._view_detailed;
	const uintptr_t last = first + sizeof(_view_sniffer._view_detailed);
	for(lv_timer_t *timer = lv_timer_get_next(NULL); timer != NULL; timer = lv_timer_get_next(timer))
	{
		const uintptr_t owner = (uintptr_t)timer->user_data;
		if(timer->timer_cb != NULL && owner >= first && owner < last)
		{
			fn(timer);
		}
	}
}

/** One mock packet == GlobalEvents::EventId::WS_DATA_RECEIVED on the device. */
static void feed_packet()
{
	_mock_now += MOCK_STEP_SEC;
	_mock_packets++;
	struct timeval tv = {.tv_sec = _mock_now, .tv_usec = 0};
	settimeofday(&tv, nullptr);

	MockPacket p = mock_packet_at(_mock_now);
	_mock_daily_precip += p.precip_rate * ((float)MOCK_STEP_SEC / 3600.0f);
	mock_update_extremes(p);

	_last_valid_ws_pack = p;
	_ws_content_presentable = true;
	QemuStubs::record_mock_observation(
		(uint32_t)_mock_now, p.temp_c, p.hum, p.wind_speed, p.wind_gust,
		p.wind_dir, p.solar_rad, p.uv, p.low_bat, p.precip_rate,
		_mock_daily_precip, p.pressure, _mock_packets);
	update_ws_content();
	for_each_chart_timer([](lv_timer_t *timer) { timer->timer_cb(timer); });
}

// ---------------------------------------------------------------------------
// Scene handling
//
// Splash / WiFi-config / Recovery create their own screen and delete the one
// that was active (they are boot-time, one-way views on the device). The main
// (sniffer) view can only be created once, so its screen is parked behind a
// throw-away screen before a full-screen view is opened.
// ---------------------------------------------------------------------------
static void enter_sniffer()
{
	lv_obj_t *cur = lv_scr_act();
	if(cur != _sniffer_scr)
	{
		lv_scr_load(_sniffer_scr);
		lv_obj_del_async(cur);
	}
	_scene = Scene::SNIFFER;
}

static void park_sniffer()
{
	if(lv_scr_act() == _sniffer_scr)
	{
		lv_scr_load(lv_obj_create(NULL));
	}
}

/**
 * Start a view that is about to be created AGAIN from a pristine object.
 *
 * On the device the splash / WiFi-config / recovery views are created once per
 * boot. Their UiTypes components remember the lv_obj they were aligned to
 * (ComponentBase::_align_to_lv_obj) and LabelComponent::text() re-aligns
 * against it, so a second create() dereferences the deleted objects of the
 * first one (LoadProhibited under QEMU). Re-constructing the C++ object in
 * place clears that state; the LVGL objects themselves are owned and freed by
 * their screen / parent.
 */
template <class T> static void fresh_view(T &view)
{
	view.~T();
	new (&view) T();
}

static void back_to_sniffer_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) == LV_EVENT_CLICKED)
	{
		enter_sniffer();
	}
}

// ---------------------------------------------------------------------------
// Settings callbacks - same logic as the *_dd_cb() functions of
// state_sniffer.cpp, minus NVS persistence (Settings is RAM-only here).
// ---------------------------------------------------------------------------
static void temp_units_dd_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
	char item[30] = "";
	lv_dropdown_get_selected_str(lv_event_get_current_target(event), item, sizeof(item));
	const TempUnitDesc *unit_desc = Units::get_temp_unit_desc(item, TEMP_UNIT_NONE);
	if(unit_desc == nullptr) return;
	Settings::set_temp_unit(unit_desc->unit);
	update_ws_content();
}

static void wind_units_dd_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
	char item[40] = "";
	lv_dropdown_get_selected_str(lv_event_get_current_target(event), item, sizeof(item));
	const WindSpeedUnitDesc *unit_desc = Units::get_wind_speed_unit_desc(item, WIND_SPEED_UNIT_NONE);
	if(unit_desc == nullptr) return;
	Settings::set_wind_speed_unit(unit_desc->unit);
	update_ws_content();
}

static void precip_units_dd_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
	char item[40] = "";
	lv_dropdown_get_selected_str(lv_event_get_current_target(event), item, sizeof(item));
	const PrecipUnitDesc *unit_desc = Units::get_precip_unit_desc(item, PRECIP_UNIT_NONE);
	if(unit_desc == nullptr) return;
	Settings::set_precip_unit(unit_desc->unit);
	update_ws_content();
}

static void press_units_dd_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
	char item[40] = "";
	lv_dropdown_get_selected_str(lv_event_get_current_target(event), item, sizeof(item));
	const PressureUnitDesc *unit_desc = Units::get_press_unit_desc(item, PRESSURE_UNIT_NONE);
	if(unit_desc == nullptr) return;
	Settings::set_press_unit(unit_desc->unit);
	update_ws_content();
}

static void timezone_dd_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
	char item[5] = "";
	lv_dropdown_get_selected_str(lv_event_get_current_target(event), item, sizeof(item));
	int tz_offset = 0;
	sscanf(item, "%d", &tz_offset);
	Settings::set_tz_offset(tz_offset);
	periodic_update();
}

static void screen_dim_dd_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
	char item[10] = "";
	lv_dropdown_get_selected_str(lv_event_get_current_target(event), item, sizeof(item));
	const BacklightLevelDesc *desc = Utils::lookup_desc_array(IDLE_BACKLIGHT_LEVELS, ARRAY_LENGTH(IDLE_BACKLIGHT_LEVELS),
		&BacklightLevelDesc::title, (const char *)item);
	if(desc == nullptr) return;
	Settings::set_idle_backlight_level(desc->level);
	backlight_set_level_percent_c((uint8_t)desc->level, BACKLIGHT_WAKE_SETTING_CHANGE);
}

static void not_emulated_cb(lv_event_t *event)
{
	lv_event_code_t code = lv_event_get_code(event);
	if(code == LV_EVENT_CLICKED || code == LV_EVENT_VALUE_CHANGED)
	{
		ESP_LOGW(TAG, "%s: radio action, not emulated in the QEMU target", (const char *)lv_event_get_user_data(event));
	}
}

static void claim_open();

static void claim_btn_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) == LV_EVENT_CLICKED && !_view_claiming.is_open())
	{
		claim_open();
	}
}

/** Mirror of StateSniffer::wifi_config_btn_cb(); "Continue" opens the WiFi view instead of rebooting into it. */
static void wifi_config_btn_cb(lv_event_t *event)
{
	if(lv_event_get_code(event) != LV_EVENT_CLICKED)
	{
		return;
	}
	static const char *btns[] = {"Cancel", "Continue", ""};
	lv_obj_t *msgbox = lv_msgbox_create(NULL,
							"WARNING!",
							"This action will configure WiFi on this device. \n\nContinue to this action?"
							, btns, false);
	lv_obj_set_width(msgbox, UI_DEFAULT_MSGBOX_W);
	lv_obj_add_event_cb(msgbox, [](lv_event_t *event) {
		lv_obj_t *obj = lv_event_get_current_target(event);
		auto active_btn = lv_msgbox_get_active_btn(obj);
		lv_msgbox_close_async(obj);
		if(active_btn != 0)
		{
			park_sniffer();
			fresh_view(_view_wifi_config);
			_view_wifi_config.create(NULL);
			_view_wifi_config._btn_exit.set_cb(back_to_sniffer_cb, NULL);
			_scene = Scene::WIFI_CONFIG;
		}
	}, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_align(msgbox, LV_ALIGN_CENTER, 0, 0);
}

/** Mirror of the Tb::is_connected() branch of StateSniffer::claim_btn_cb(). */
static void claim_open()
{
	// The device re-creates this popup on every press of "Claim" without
	// resetting it; see fresh_view() for why that is not repeated here.
	fresh_view(_view_claiming);
	_view_claiming.create(_view_sniffer.get_popups_layer())
		.size(392, 379)
		.align(LV_ALIGN_CENTER, 0, 0)
		.set_max_fail_streak(TB_CLAIM_ENABLE_MAX_FAILS);
	_view_sniffer.set_background_touch(false);
	_view_claiming._btn_close.set_cb([](lv_event_t *event){
		if(lv_event_get_code(event) != LV_EVENT_CLICKED)
		{
			return;
		}
		UiViewClaiming::View *claiming_view = (UiViewClaiming::View*) lv_event_get_user_data(event);
		if(claiming_view->is_open())
		{
			_view_sniffer.set_background_touch(true);
			claiming_view->del_self();
		}
	}, &_view_claiming);
}

/** Mirror of StateSniffer::setup_ui() for a paired, connected, claimed-ready gateway. */
static void setup_ui()
{
	UiCommon::lock();

	ESP_LOGI(TAG, "Setting up UI");

	_view_sniffer.create(NULL);
	_sniffer_scr = _view_sniffer.self_lv_obj();
	_scene = Scene::SNIFFER;
	// Chart sampling follows the simulated clock, see for_each_chart_timer().
	for_each_chart_timer([](lv_timer_t *timer) { lv_timer_pause(timer); });

	_view_sniffer._view_settings._button_unpair.set_cb(not_emulated_cb, (void *)"Unpair station");
	_view_sniffer._view_settings._button_wifi_config.set_cb(wifi_config_btn_cb, NULL);
	_view_sniffer._view_settings._button_claim.set_cb(claim_btn_cb, NULL);
	_view_sniffer._view_settings._dd_ws_freq.set_cb(not_emulated_cb, (void *)"Station frequency");
	_view_sniffer._view_settings._dd_units_precipitation.set_cb(precip_units_dd_cb, NULL);
	_view_sniffer._view_settings._dd_units_pressure.set_cb(press_units_dd_cb, NULL);
	_view_sniffer._view_settings._dd_screen_dim.set_cb(screen_dim_dd_cb, NULL);
	_view_sniffer._view_settings._dd_units_temperature.set_cb(temp_units_dd_cb, NULL);
	_view_sniffer._view_settings._dd_timezone.set_cb(timezone_dd_cb, NULL);
	_view_sniffer._view_settings._dd_units_wind_speed.set_cb(wind_units_dd_cb, NULL);
	_view_sniffer._view_settings._dd_ws_type.set_cb(not_emulated_cb, (void *)"Station type");

	_view_sniffer.set_act_tab(Settings::get_last_tab());
	const BacklightLevelDesc *bkl_desc = Utils::lookup_desc_array(IDLE_BACKLIGHT_LEVELS, ARRAY_LENGTH(IDLE_BACKLIGHT_LEVELS),
		&BacklightLevelDesc::level, Settings::get_idle_backlight_level());
	if(bkl_desc != nullptr)
	{
		_view_sniffer._view_settings._dd_screen_dim.set_selected_text(bkl_desc->title);
	}
	_view_sniffer._view_settings._dd_timezone.set_selected(Settings::get_tz_offset() + 12);
	_view_sniffer._view_settings._dd_units_temperature.set_selected(Settings::get_temp_unit());
	_view_sniffer._view_settings._dd_units_wind_speed.set_selected(Settings::get_wind_speed_unit());
	_view_sniffer._view_settings._dd_units_precipitation.set_selected(Settings::get_precip_unit());
	_view_sniffer._view_settings._dd_units_pressure.set_selected(Settings::get_press_unit());

	// Mock station: a paired WS1300 on the cloud target.
	const WsType ws_type = WsType::WS_TYPE_1300;
	_view_sniffer._view_settings._dd_ws_type.set_selected(ws_type);

	_view_sniffer.set_fw_ver_info((char *)APP_VERSION);
	_view_sniffer.set_serial_info(MOCK_SERIAL_STR);
	_view_sniffer.set_device_name_info(Settings::get_device_name());

	const WsTypeDesc *ws_type_desc = Utils::lookup_desc_array(WEATHER_STATION_TYPES, ARRAY_LENGTH(WEATHER_STATION_TYPES),
		&WsTypeDesc::type, ws_type);
	if(ws_type_desc != NULL)
	{
		_view_sniffer._view_settings._dd_ws_type.set_selected_text(ws_type_desc->title);
	}
	_view_sniffer.enable_ws_info(false);

	const WsFreqDesc *freq_desc = Utils::lookup_desc_array(SNIFFER_FREQUENCIES, ARRAY_LENGTH(SNIFFER_FREQUENCIES),
		&WsFreqDesc::freq_region, Settings::get_freq_region());
	if(freq_desc != nullptr)
	{
		_view_sniffer._view_settings._dd_ws_freq.set_selected_text(freq_desc->title);
		_view_sniffer._view_settings._dd_ws_freq.clickable(false);
	}
	_view_sniffer.set_ws_pair_info(true, MOCK_WS_ID);

	_view_alert_ws_low_bat.create(_view_sniffer.get_popups_layer())
		.type(UiViewAlert::View::AlertType::WARNING)
		.icon(&UiResources::icon_alert_ws_low_bat)
		.title("Station Battery\nLevel is Low")
		.msg("Please replace the AA batteries in your\nstation to ensure proper operation.")
		.show_every_s(ALERT_WS_LOW_BAT_SHOW_EVERY);

	_view_alert_net_con.create(_view_sniffer.get_popups_layer())
		.type(UiViewAlert::View::AlertType::ERROR)
		.icon(&UiResources::icon_alert_net_con)
		.title("No Internet\nConnection")
		.msg("Check your WiFi connection.\nThis will affect your rewards.")
		.show_every_s(ALERT_NET_CON_SHOW_EVERY);

	_view_alert_ws_inactive.create(_view_sniffer.get_popups_layer())
		.type(UiViewAlert::View::AlertType::ERROR)
		.icon(&UiResources::icon_alert_ws_error)
		.title("No Weather\nStation Signal")
		.msg("No stations found. Will continue scanning.\nCheck your station is powered and within range.")
		.show_every_s(ALERT_WS_INACTIVE_SHOW_EVERY);

	_view_alert_ws_abnormal_values.create(_view_sniffer.get_popups_layer())
		.type(UiViewAlert::View::AlertType::WARNING)
		.icon(&UiResources::icon_alert_ws_warning)
		.title("Station Reported\nAbnormal Values")
		.msg("Check the sensors on your station.\nThis may affect your rewards.")
		.show_every_s(ALERT_WS_BAD_VALUES_SHOW_EVERY);

	_view_alert_ws_low_reception.create(_view_sniffer.get_popups_layer())
		.type(UiViewAlert::View::AlertType::WARNING)
		.icon(&UiResources::icon_alert_ws_signal)
		.title("Station Signal\nReception is Low")
		.msg("Station power is already at maximum.\nCheck its distance and obstructions.")
		.show_every_s(ALERT_WS_RECEPTION_SHOW_EVERY);

	_view_alert_sd_op.create(_view_sniffer.get_popups_layer())
		.type(UiViewAlert::View::AlertType::INFO)
		.icon(&UiResources::icon_alert_ws_warning)
		.title("SD Card Operation")
		.msg("Please wait...")
		.show_every_s(0);

	update_ws_content();

	// What event_handler() does on the device once WiFi, MQTT, the station and
	// the public API report in.
	_view_sniffer._view_statusbar.update_icon_status_wifi(UiTypes::StatusIconComponent::StatusType::POS,
														  UiViewStatusBar::WiFiSignalType::GOOD);
	_view_sniffer._view_statusbar.update_icon_status_tb(UiTypes::StatusIconComponent::StatusType::POS);
	_view_sniffer._view_statusbar.update_icon_status_ws(UiTypes::StatusIconComponent::StatusType::POS);
	_view_sniffer._view_statusbar.update_icon_status_gps(UiTypes::StatusIconComponent::StatusType::POS);

	_view_sniffer._view_crypto.update_device_name(Settings::get_device_name());
	_view_sniffer._view_crypto.set_pending_state(false);
	_view_sniffer._view_crypto.update_qod(92);
	static char mock_address[] = "Marousi, Attica, GR";
	_view_sniffer._view_crypto.update_pol(UI_POL_TILE_TITLE_TEXT_OK, mock_address);
	_view_sniffer._view_crypto.update_rewards(1284.37f, 3.12f);
	static char mock_rewards_date[] = "26 Nov";
	_view_sniffer._view_crypto.set_last_update(mock_rewards_date);

	periodic_update();
	UiCommon::unlock();
}

// ---------------------------------------------------------------------------
// Task: boot like the device (splash -> main UI), then update once a second
// ---------------------------------------------------------------------------
static void director_task(void *)
{
	struct timeval tv_init = {.tv_sec = _mock_now, .tv_usec = 0};
	settimeofday(&tv_init, nullptr);

	// Utils::normal_boot(): splash for BOOT_LOGO_DISPLAY_TIME_MS, then go on.
	UiCommon::lock();
	_view_splash.create(NULL);
	_scene = Scene::SPLASH;
	UiCommon::unlock();
	printf("QEMU_UI: SPLASH\n");
	vTaskDelay(pdMS_TO_TICKS(BOOT_LOGO_DISPLAY_TIME_MS));
	UiCommon::lock();
	_view_splash.disable_click();
	UiCommon::unlock();
	vTaskDelay(pdMS_TO_TICKS(500));

	setup_ui();
	// Seed 30 simulated minutes immediately so live interactive sessions and
	// HTTP Web Console charts are populated as soon as `QEMU_UI: READY` fires.
	UiCommon::lock();
	for(int i = 0; i < 30; i++)
	{
		feed_packet();
	}
	periodic_update();
	UiCommon::unlock();
	_ready = true;
	printf("QEMU_UI: READY\n");

	TickType_t last_feed = xTaskGetTickCount() - pdMS_TO_TICKS(MOCK_LIVE_PERIOD_MS);
	while(1)
	{
		if(!_frozen)
		{
			UiCommon::lock();
			if(_data_live && (xTaskGetTickCount() - last_feed) >= pdMS_TO_TICKS(MOCK_LIVE_PERIOD_MS))
			{
				last_feed = xTaskGetTickCount();
				feed_packet();
			}
			periodic_update();
			UiCommon::unlock();
		}
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}

void start()
{
	xTaskCreatePinnedToCore(director_task, "qemu_director", UI_UPDATE_TASK_STACK_SIZE, NULL,
							UI_UPDATE_TASK_PRIORITY, NULL, 1);
}

bool is_ready()
{
	return _ready;
}

// ---------------------------------------------------------------------------
// Commands (called from the CLI task)
// ---------------------------------------------------------------------------
bool show_view(const char *name)
{
	static const char *const TABS[] = {"settings", "tiles", "detailed", "crypto"};
	if(!_ready)
	{
		return false;
	}
	bool ok = true;
	UiCommon::lock();
	if(strcmp(name, "splash") == 0)
	{
		park_sniffer();
		fresh_view(_view_splash);
		_view_splash.create(NULL);
		_view_splash.disable_click();
		_scene = Scene::SPLASH;
	}
	else if(strcmp(name, "wifi") == 0)
	{
		park_sniffer();
		fresh_view(_view_wifi_config);
		_view_wifi_config.create(NULL);
		_view_wifi_config._btn_exit.set_cb(back_to_sniffer_cb, NULL);
		_scene = Scene::WIFI_CONFIG;
	}
	else if(strcmp(name, "recovery") == 0)
	{
		park_sniffer();
		fresh_view(_view_recovery);
		_view_recovery.create(NULL);
		_view_recovery._btn_exit.set_cb(back_to_sniffer_cb, NULL);
		_scene = Scene::RECOVERY;
	}
	else
	{
		int tab = -1;
		for(int i = 0; i < (int)ARRAY_LENGTH(TABS); i++)
		{
			if(strcmp(name, TABS[i]) == 0)
			{
				tab = i;
			}
		}
		if(tab < 0)
		{
			ok = false;
		}
		else
		{
			enter_sniffer();
			_view_sniffer.set_act_tab(tab);
		}
	}
	UiCommon::unlock();
	return ok;
}

bool tab_step(int dir)
{
	if(!_ready)
	{
		return false;
	}
	UiCommon::lock();
	enter_sniffer();
	int tab = _view_sniffer._tabview_main.get_active_tab_index() + dir;
	if(tab < 0) tab = 0;
	if(tab > 3) tab = 3;
	_view_sniffer.set_act_tab(tab);
	UiCommon::unlock();
	return true;
}

bool settings_scroll(int y)
{
	if(!_ready)
	{
		return false;
	}
	UiCommon::lock();
	enter_sniffer();
	_view_sniffer.set_act_tab(0);
	// Two nested scrollers, as on the device: the tab page scrolls the 1426 px
	// settings view, and that view scrolls its own content, which is taller
	// than it (a drag on the device moves the inner one first). `y` is spent
	// on the page, the remainder on the view; LVGL clamps both.
	lv_obj_t *view = _view_sniffer._view_settings.self_lv_obj();
	lv_obj_t *page = lv_obj_get_parent(view);
	lv_obj_scroll_to_y(view, 0, LV_ANIM_OFF);
	lv_obj_scroll_to_y(page, y, LV_ANIM_OFF);
	const int rest = y - lv_obj_get_scroll_y(page);
	if(rest > 0)
	{
		lv_obj_scroll_to_y(view, rest, LV_ANIM_OFF);
	}
	UiCommon::unlock();
	return true;
}

bool alert(const char *name)
{
	static const struct
	{
		const char *name;
		UiViewAlert::View *view;
	} ALERTS[] = {
		{"lowbat", &_view_alert_ws_low_bat},
		{"net", &_view_alert_net_con},
		{"inactive", &_view_alert_ws_inactive},
		{"abnormal", &_view_alert_ws_abnormal_values},
		{"reception", &_view_alert_ws_low_reception},
		{"sd", &_view_alert_sd_op},
	};
	if(!_ready)
	{
		return false;
	}
	bool ok = false;
	UiCommon::lock();
	enter_sniffer();
	for(size_t i = 0; i < ARRAY_LENGTH(ALERTS); i++)
	{
		if(strcmp(name, "off") == 0)
		{
			ALERTS[i].view->hide();
			ok = true;
		}
		else if(strcmp(name, ALERTS[i].name) == 0)
		{
			if(ALERTS[i].view == &_view_alert_sd_op)
			{
				// The "ejected, card removed" state of update_warning_content().
				_view_alert_sd_op
					.type(UiViewAlert::View::AlertType::WARNING)
					.icon(&UiResources::icon_alert_ws_warning)
					.title("SD Card Ejected")
					.msg("Card removed. Re-insert card or\ntap Mount SD to resume logging.")
					.action_btn("Mount SD", []() {});
			}
			ALERTS[i].view->set_last_shown_ts(0);
			ALERTS[i].view->show();
			ok = true;
		}
	}
	UiCommon::unlock();
	return ok;
}

bool claim(const char *action)
{
	if(!_ready)
	{
		return false;
	}
	bool ok = true;
	UiCommon::lock();
	enter_sniffer();
	if(strcmp(action, "open") == 0)
	{
		if(!_view_claiming.is_open())
		{
			claim_open();
		}
	}
	else if(strcmp(action, "success") == 0)
	{
		if(!_view_claiming.is_open())
		{
			claim_open();
		}
		_view_claiming.claim_enable_success(MOCK_SERIAL_STR, strlen(MOCK_SERIAL_STR), 482913);
	}
	else if(strcmp(action, "fail") == 0)
	{
		if(!_view_claiming.is_open())
		{
			claim_open();
		}
		_view_claiming.claim_enable_failed();
	}
	else if(strcmp(action, "close") == 0)
	{
		if(_view_claiming.is_open())
		{
			_view_sniffer.set_background_touch(true);
			_view_claiming.del_self();
		}
	}
	else
	{
		ok = false;
	}
	UiCommon::unlock();
	return ok;
}

bool set_units(const char *name)
{
	const bool metric = strcmp(name, "metric") == 0;
	if(!_ready || (!metric && strcmp(name, "imperial") != 0))
	{
		return false;
	}
	UiCommon::lock();
	Settings::set_temp_unit(metric ? TEMP_UNIT_C : TEMP_UNIT_F);
	Settings::set_wind_speed_unit(metric ? WIND_SPEED_UNIT_M_S : WIND_SPEED_UNIT_MI_H);
	Settings::set_precip_unit(metric ? PRECIP_UNIT_MM : PRECIP_UNIT_IN);
	Settings::set_press_unit(metric ? PRESSURE_UNIT_HPA : PRESSURE_UNIT_IN_HG);
	update_ws_content();
	UiCommon::unlock();
	return true;
}

bool set_status(const char *icon, const char *state)
{
	typedef UiTypes::StatusIconComponent::StatusType StatusType;
	StatusType st;
	if(strcmp(state, "ok") == 0) st = StatusType::POS;
	else if(strcmp(state, "warn") == 0) st = StatusType::WARN;
	else if(strcmp(state, "err") == 0) st = StatusType::NEG;
	else if(strcmp(state, "none") == 0) st = StatusType::NONE;
	else return false;
	if(!_ready)
	{
		return false;
	}

	bool ok = true;
	UiCommon::lock();
	UiViewStatusBar::View &bar = _view_sniffer._view_statusbar;
	if(strcmp(icon, "ws") == 0) bar.update_icon_status_ws(st);
	else if(strcmp(icon, "tb") == 0) bar.update_icon_status_tb(st);
	else if(strcmp(icon, "gps") == 0) bar.update_icon_status_gps(st);
	else if(strcmp(icon, "wifi") == 0) bar.update_icon_status_wifi(st, UiViewStatusBar::WiFiSignalType::GOOD);
	else ok = false;
	UiCommon::unlock();
	return ok;
}

bool set_data(const char *mode)
{
	typedef UiTypes::StatusIconComponent::StatusType StatusType;
	if(!_ready)
	{
		return false;
	}
	if(strcmp(mode, "live") == 0)
	{
		// WS_STATUS_CHANGED -> ACTIVE_OK. On the device the values come back with
		// the next packet; here the last mock packet is shown again right away so
		// the screen does not depend on the feed (which `freeze on` stops).
		UiCommon::lock();
		_data_live = true;
		_view_sniffer._view_statusbar.update_icon_status_ws(StatusType::POS);
		if(_mock_packets > 0)
		{
			_ws_content_presentable = true;
			update_ws_content();
		}
		UiCommon::unlock();
		return true;
	}
	if(strcmp(mode, "off") == 0)
	{
		// WS_STATUS_CHANGED -> INACTIVE
		UiCommon::lock();
		_data_live = false;
		_ws_content_presentable = false;
		_view_sniffer._view_statusbar.update_icon_status_ws(StatusType::NEG);
		update_ws_content();
		UiCommon::unlock();
		return true;
	}
	return false;
}

void set_frozen(bool frozen)
{
	_frozen = frozen;
}

bool prefill(int samples)
{
	if(!_ready || samples < 1 || samples > 1440)
	{
		return false;
	}
	UiCommon::lock();
	_data_live = true;
	_view_sniffer._view_statusbar.update_icon_status_ws(UiTypes::StatusIconComponent::StatusType::POS);
	for(int i = 0; i < samples; i++)
	{
		feed_packet();
	}
	periodic_update();
	UiCommon::unlock();
	return true;
}

/**
 * Block until LVGL has sampled the virtual touch panel `reads` more times (or
 * `timeout_ms` passed). Gestures are paced by LVGL's input reads instead of by
 * wall time, so every sample is seen whatever the emulation speed is.
 */
static void wait_touch_reads(uint32_t reads, uint32_t timeout_ms)
{
	const uint32_t first = qemu_board_touch_reads();
	const TickType_t start = xTaskGetTickCount();
	while((qemu_board_touch_reads() - first) < reads && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms))
	{
		vTaskDelay(pdMS_TO_TICKS(5));
	}
}

void tap(int x, int y)
{
	qemu_board_touch(true, x, y);
	wait_touch_reads(3, 2000);
	qemu_board_touch(false, x, y);
	wait_touch_reads(3, 2000);
}

void drag(int x0, int y0, int x1, int y1)
{
	const int steps = 10;
	for(int i = 0; i <= steps; i++)
	{
		qemu_board_touch(true, x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps);
		wait_touch_reads(i == 0 ? 2 : 1, 2000); // every sample is seen by LVGL
	}
	qemu_board_touch(false, x1, y1);
	wait_touch_reads(2, 2000);
	// The scroll throw / tab snap may still be running: settle() waits for it.
}

bool swipe(const char *dir)
{
	int x0 = UI_SCREEN_WIDTH / 2, y0 = UI_SCREEN_HEIGHT / 2, x1 = x0, y1 = y0;
	if(strcmp(dir, "left") == 0) { x0 = 400; x1 = 80; }
	else if(strcmp(dir, "right") == 0) { x0 = 80; x1 = 400; }
	else if(strcmp(dir, "up") == 0) { y0 = 400; y1 = 120; }
	else if(strcmp(dir, "down") == 0) { y0 = 120; y1 = 400; }
	else return false;
	drag(x0, y0, x1, y1);
	return true;
}

void refresh_now()
{
	UiCommon::lock();
	lv_refr_now(NULL);
	UiCommon::unlock();
}

int settle(int timeout_ms)
{
	const TickType_t poll = pdMS_TO_TICKS(20);
	const TickType_t start = xTaskGetTickCount();
	int running = 0;
	int quiet_polls = 0;
	while(1)
	{
		bool scrolling = false;
		UiCommon::lock();
		running = lv_anim_count_running();
		// A scroll "throw" after a drag is driven by the input device, not by an lv_anim.
		for(lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL; indev = lv_indev_get_next(indev))
		{
			scrolling = scrolling || lv_indev_get_scroll_obj(indev) != NULL;
		}
		UiCommon::unlock();
		// Two quiet polls in a row: a finished animation may start the next one
		// (tab snap -> scrollbar fade) from its ready callback.
		quiet_polls = (running == 0 && !scrolling) ? quiet_polls + 1 : 0;
		if(quiet_polls >= 2 || (xTaskGetTickCount() - start) >= pdMS_TO_TICKS(timeout_ms))
		{
			break;
		}
		vTaskDelay(poll);
	}
	refresh_now();
	return running;
}

void print_info()
{
	static const char *const SCENES[] = {"boot", "splash", "main", "wifi", "recovery"};
	int tab = -1;
	int settings_y = 0;
	if(_ready)
	{
		UiCommon::lock();
		tab = _view_sniffer._tabview_main.get_active_tab_index();
		// tab page offset + the settings view's own offset, see settings_scroll()
		lv_obj_t *settings = _view_sniffer._view_settings.self_lv_obj();
		settings_y = lv_obj_get_scroll_y(lv_obj_get_parent(settings)) + lv_obj_get_scroll_y(settings);
		UiCommon::unlock();
	}
	printf("QEMU_UI: INFO scene=%s tab=%d settings_y=%d frames=%u uptime_ms=%u packets=%u frozen=%d data=%s "
		   "backlight=%u heap=%u psram=%u\n",
		   SCENES[(int)_scene], tab, settings_y, (unsigned)qemu_board_frame_count(),
		   (unsigned)pdTICKS_TO_MS(xTaskGetTickCount()), (unsigned)_mock_packets, (int)_frozen,
		   _data_live ? "live" : "off", (unsigned)qemu_board_backlight_percent(),
		   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

bool get_latest_field_pack(WsFields::FieldPack *out)
{
	if(out == nullptr || !_ws_content_presentable)
	{
		return false;
	}
	const MockPacket ws = _last_valid_ws_pack;
	const uint32_t ts = (uint32_t)_mock_now;
	const float daily_precip = _mock_daily_precip;
	const uint32_t pkt_cnt = _mock_packets;

	WsFields::field_pack_init(out);
	out->ts = ts;
	strlcpy(out->packer_name, "WS1300", sizeof(out->packer_name));

	auto add_f = [&](const WsFields::FieldDesc *desc, float v) {
		WsFields::Field f;
		WsFields::field_init(&f, desc);
		f.value.val_float = v;
		f.decode_status = WsCommon::RetRes::OK;
		WsFields::add_field_to_pack(out, &f);
	};
	auto add_u16 = [&](const WsFields::FieldDesc *desc, uint16_t v) {
		WsFields::Field f;
		WsFields::field_init(&f, desc);
		f.value.val_u16 = v;
		f.decode_status = WsCommon::RetRes::OK;
		WsFields::add_field_to_pack(out, &f);
	};
	auto add_u32 = [&](const WsFields::FieldDesc *desc, uint32_t v) {
		WsFields::Field f;
		WsFields::field_init(&f, desc);
		f.value.val_u32 = v;
		f.decode_status = WsCommon::RetRes::OK;
		WsFields::add_field_to_pack(out, &f);
	};
	auto add_u8 = [&](const WsFields::FieldDesc *desc, uint8_t v) {
		WsFields::Field f;
		WsFields::field_init(&f, desc);
		f.value.val_u8 = v;
		f.decode_status = WsCommon::RetRes::OK;
		WsFields::add_field_to_pack(out, &f);
	};
	auto add_int = [&](const WsFields::FieldDesc *desc, int v) {
		WsFields::Field f;
		WsFields::field_init(&f, desc);
		f.value.val_int = v;
		f.decode_status = WsCommon::RetRes::OK;
		WsFields::add_field_to_pack(out, &f);
	};
	auto add_bool = [&](const WsFields::FieldDesc *desc, bool v) {
		WsFields::Field f;
		WsFields::field_init(&f, desc);
		f.value.val_bool = v;
		f.decode_status = WsCommon::RetRes::OK;
		WsFields::add_field_to_pack(out, &f);
	};

	add_f(&WsFields::FIELD_INFO_WEATHER_TEMP, ws.temp_c);
	add_f(&WsFields::FIELD_INFO_WEATHER_HUM, ws.hum);
	add_u16(&WsFields::FIELD_INFO_WEATHER_WIND_DIR, ws.wind_dir);
	add_f(&WsFields::FIELD_INFO_WEATHER_WIND_SPEED, ws.wind_speed);
	add_f(&WsFields::FIELD_INFO_WEATHER_WIND_GUST, ws.wind_gust);
	add_u32(&WsFields::FIELD_INFO_WEATHER_ILLUMINANCE, (uint32_t)(ws.solar_rad * 1260.0f));
	add_f(&WsFields::FIELD_INFO_WEATHER_SOLAR_RAD, ws.solar_rad);
	add_u8(&WsFields::FIELD_INFO_WEATHER_UV_INDEX, ws.uv);
	add_f(&WsFields::FIELD_INFO_WEATHER_PRECIP_CML, daily_precip);
	add_f(&WsFields::FIELD_INFO_WEATHER_PRECIP_RATE, ws.precip_rate);
	add_f(&WsFields::FIELD_INFO_WEATHER_PRESSURE, ws.pressure);
	add_u32(&WsFields::FIELD_INFO_WEATHER_TS, ts);

	add_u32(&WsFields::FIELD_INFO_META_ID, MOCK_WS_ID);
	add_u32(&WsFields::FIELD_INFO_META_PCK_COUNT, pkt_cnt);
	add_u16(&WsFields::FIELD_INFO_META_TX_POWER, 14);
	add_u16(&WsFields::FIELD_INFO_META_BAT_MV, 3290);
	add_bool(&WsFields::FIELD_INFO_META_BAT_LOW, ws.low_bat);
	add_int(&WsFields::FIELD_INFO_META_RSSI, MOCK_STATION_RSSI);
	add_u8(&WsFields::FIELD_INFO_META_FW_VER, 21);
	add_u16(&WsFields::FIELD_INFO_META_TX_INTERVAL, 60);
	return true;
}

float get_current_pressure_hpa()
{
	return _ws_content_presentable ? _last_valid_ws_pack.pressure : mock_packet_at(_mock_now).pressure;
}

float get_daily_precip_mm()
{
	return _mock_daily_precip;
}

float get_precip_rate_mmh()
{
	return _ws_content_presentable ? _last_valid_ws_pack.precip_rate : 0.0f;
}

void sync_from_settings()
{
	if(!_ready)
	{
		return;
	}
	UiCommon::lock();
	update_ws_content();
	periodic_update();
	UiCommon::unlock();
}

static uint32_t parse_hex_rgb(const char *hex, uint32_t fallback)
{
	if(hex == nullptr)
	{
		return fallback;
	}
	if(*hex == '#')
	{
		hex++;
	}
	char *end = nullptr;
	unsigned long v = strtoul(hex, &end, 16);
	if(end == hex || *end != '\0')
	{
		return fallback;
	}
	return (uint32_t)v;
}

void clear_ai_card()
{
	if(!_ready)
	{
		return;
	}
	UiCommon::lock();
	if(_ai_card_overlay != NULL)
	{
		lv_obj_del(_ai_card_overlay);
		_ai_card_overlay = NULL;
	}
	UiCommon::unlock();
}

void show_ai_card(const char *title, const char *subtitle, const char *body, const char *accent_hex)
{
	if(!_ready)
	{
		return;
	}
	const uint32_t accent = parse_hex_rgb(accent_hex, 0x38BDF8u);

	UiCommon::lock();
	enter_sniffer();
	if(_ai_card_overlay != NULL)
	{
		lv_obj_del(_ai_card_overlay);
		_ai_card_overlay = NULL;
	}

	lv_obj_t *card = lv_obj_create(_view_sniffer.get_popups_layer());
	_ai_card_overlay = card;
	lv_obj_set_size(card, 432, 300);
	lv_obj_align(card, LV_ALIGN_CENTER, 0, 8);
	lv_obj_set_style_bg_color(card, lv_color_hex(0x0F172A), 0);
	lv_obj_set_style_bg_opa(card, LV_OPA_90, 0);
	lv_obj_set_style_border_color(card, lv_color_hex(accent), 0);
	lv_obj_set_style_border_width(card, 2, 0);
	lv_obj_set_style_radius(card, 18, 0);
	lv_obj_set_style_pad_all(card, 20, 0);

	lv_obj_t *lbl_title = lv_label_create(card);
	lv_label_set_text(lbl_title, title != nullptr ? title : "AI Display Card");
	lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(lbl_title, lv_color_hex(0xF8FAFC), 0);
	lv_obj_set_width(lbl_title, 350);
	lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_WRAP);
	lv_obj_align(lbl_title, LV_ALIGN_TOP_LEFT, 0, 0);

	lv_obj_t *lbl_sub = lv_label_create(card);
	lv_label_set_text(lbl_sub, subtitle != nullptr ? subtitle : "");
	lv_obj_set_style_text_font(lbl_sub, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(lbl_sub, lv_color_hex(accent), 0);
	lv_obj_set_width(lbl_sub, 380);
	lv_obj_align_to(lbl_sub, lbl_title, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 6);

	lv_obj_t *lbl_body = lv_label_create(card);
	lv_label_set_text(lbl_body, body != nullptr ? body : "");
	lv_obj_set_style_text_font(lbl_body, &lv_font_montserrat_16, 0);
	lv_obj_set_style_text_color(lbl_body, lv_color_hex(0xE2E8F0), 0);
	lv_obj_set_width(lbl_body, 388);
	lv_label_set_long_mode(lbl_body, LV_LABEL_LONG_WRAP);
	lv_obj_align_to(lbl_body, lbl_sub, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 14);

	lv_obj_t *btn_close = lv_btn_create(card);
	lv_obj_set_size(btn_close, 96, 36);
	lv_obj_align(btn_close, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
	lv_obj_set_style_bg_color(btn_close, lv_color_hex(accent), 0);
	lv_obj_set_style_radius(btn_close, 10, 0);
	lv_obj_add_event_cb(btn_close, [](lv_event_t *e) {
		if(lv_event_get_code(e) == LV_EVENT_CLICKED && _ai_card_overlay != NULL)
		{
			lv_obj_del_async(_ai_card_overlay);
			_ai_card_overlay = NULL;
		}
	}, LV_EVENT_CLICKED, NULL);
	lv_obj_t *lbl_btn = lv_label_create(btn_close);
	lv_label_set_text(lbl_btn, "Dismiss");
	lv_obj_set_style_text_color(lbl_btn, lv_color_hex(0x020617), 0);
	lv_obj_center(lbl_btn);

	UiCommon::unlock();
}

} // namespace QemuDirector
