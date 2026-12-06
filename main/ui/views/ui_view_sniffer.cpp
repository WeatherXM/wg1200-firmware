#include "ui/views/include/ui_view_sniffer.h"
#include <cmath>
#include <ctime>
#include "settings.h"
#include "ui/resources/ui_resources.h"
#include "units.h"
#include "wifi.h"
#include "ws/include/ws_data.h"
#include "ws/include/ws_handler.h"
#include "ws/include/ai_appliance.h"


namespace UiViewSniffer
{

View *_view_context = NULL;

const int UI_SNIFFER_STATUSBAR_HEIGHT = 30;
const int UI_SNIFFER_TABVIEW_HEIGHT = 450;

View &View::create(lv_obj_t *parent)
{
	_last_dew = 0.0f;
	strcpy(_last_dew_units, "C");
	if(NULL != _view_context)
	{
		return *this;
	}
	_parent_lv_obj = parent;
	lv_obj_t *old_scr = lv_scr_act();
	_self_lv_obj = lv_obj_create(NULL);
	lv_scr_load(_self_lv_obj);
	if(old_scr != NULL && old_scr != _self_lv_obj)
	{
		lv_obj_del_async(old_scr);
	}
	lv_obj_set_scrollbar_mode(_self_lv_obj, LV_SCROLLBAR_MODE_OFF);
	_tabview_main.create(_self_lv_obj)
		.size(UI_SCREEN_WIDTH, UI_SNIFFER_TABVIEW_HEIGHT)
		.align(LV_ALIGN_BOTTOM_MID, 0, 0);
	_view_statusbar.create(_self_lv_obj)
		.size(UI_SCREEN_WIDTH, UI_SNIFFER_STATUSBAR_HEIGHT)
		.align(LV_ALIGN_TOP_MID, 0, 0);

	_tabview_main.add_tab(&_tab_settings, _STR_SETTINGS_TAB);
	lv_obj_set_scrollbar_mode(_tab_settings, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_style_pad_all(_tab_settings, 0, LV_PART_MAIN);

	_tabview_main.add_tab(&_tab_tiles, _STR_TILES_TAB);
	lv_obj_set_scrollbar_mode(_tab_tiles, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_style_pad_all(_tab_tiles, 0, LV_PART_MAIN);

	_tabview_main.add_tab(&_tab_detailed, _STR_DETAILED_TAB);
	lv_obj_set_scrollbar_mode(_tab_detailed, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_style_pad_all(_tab_detailed, 0, LV_PART_MAIN);

	_tabview_main.add_tab(&_tab_crypto, _STR_CRYPTO_TAB);
	lv_obj_set_scrollbar_mode(_tab_crypto, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_style_pad_all(_tab_crypto, 0, LV_PART_MAIN);

	_tabview_main.sel_tab(1);

	_tabview_main.set_cb([](lv_event_t *event) {
		lv_event_code_t  event_code = lv_event_get_code(event);		
		if(event_code == LV_EVENT_VALUE_CHANGED)
		{
			UiViewSniffer::View *view = (UiViewSniffer::View *) lv_event_get_user_data(event);
			view->_view_statusbar.update_nav_index(lv_tabview_get_tab_act(view->_tabview_main.self_lv_obj()));
			lv_event_send(view->self_lv_obj(), LV_EVENT_VALUE_CHANGED, NULL);
		}
	}, this); 

	_view_tiles.create(_tab_tiles)
		.size(UI_SCREEN_WIDTH, UI_SNIFFER_TABVIEW_HEIGHT)
		.clickable(false)
		.align(LV_ALIGN_BOTTOM_MID, 0, 0);
	_view_detailed.create(_tab_detailed)
		.size(UI_SCREEN_WIDTH, UI_SNIFFER_TABVIEW_HEIGHT)
		.clickable(false)
		.align(LV_ALIGN_BOTTOM_MID, 0, 0);
	_view_settings.create(_tab_settings)
		.size(UI_SCREEN_WIDTH, 1426) // +62: Settings -> Connect AI row in SYSTEM
		// .clickable(false)
		.align(LV_ALIGN_TOP_MID, 0, 0);
	_view_crypto.create(_tab_crypto)
		.size(UI_SCREEN_WIDTH, UI_SNIFFER_TABVIEW_HEIGHT)
		.clickable(false)
		.align(LV_ALIGN_TOP_MID, 0, 0);

	_view_context = this;

	// Borderless status-bar AI indicator: #00F5A0 green when connected, #5B6B80 muted when disconnected/off.
	_btn_ai_quick = lv_obj_create(_self_lv_obj);
	lv_obj_remove_style_all(_btn_ai_quick);
	lv_obj_set_size(_btn_ai_quick, 30, UI_SNIFFER_STATUSBAR_HEIGHT);
	lv_obj_align(_btn_ai_quick, LV_ALIGN_TOP_RIGHT, -108, 0);
	lv_obj_set_style_bg_opa(_btn_ai_quick, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(_btn_ai_quick, 0, 0);
	lv_obj_set_style_outline_width(_btn_ai_quick, 0, 0);
	lv_obj_set_style_shadow_width(_btn_ai_quick, 0, 0);
	lv_obj_set_style_pad_all(_btn_ai_quick, 0, 0);
	lv_obj_clear_flag(_btn_ai_quick, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(_btn_ai_quick, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(_btn_ai_quick, [](lv_event_t *e) {
		if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
			AiAppliance::open_quick_action_drawer();
		}
	}, LV_EVENT_CLICKED, NULL);
	_lbl_ai_quick = lv_label_create(_btn_ai_quick);
	lv_label_set_text(_lbl_ai_quick, "AI");
	lv_obj_set_style_text_font(_lbl_ai_quick, &UiResources::ui_font_montserrat_20_bold, 0);
	lv_obj_center(_lbl_ai_quick);
	_last_ai_conn_state = -1;
	update_ai_button_visibility(AiAppliance::is_active());

	_layer_popups = lv_obj_create(_self_lv_obj); // Keep it safe. That's the top-most layer of the sniffer view!
	lv_obj_remove_style_all(_layer_popups);
	lv_obj_set_size(_layer_popups, UI_SCREEN_WIDTH, UI_SCREEN_HEIGHT);
	lv_obj_align(_layer_popups, LV_ALIGN_CENTER, 0, 0);	
	lv_obj_set_style_bg_opa(_layer_popups, LV_OPA_TRANSP, LV_PART_MAIN);
	lv_obj_set_style_border_opa(_layer_popups, LV_OPA_TRANSP, LV_PART_MAIN);
	lv_obj_move_foreground(_layer_popups);

	set_background_touch(true);

	return *this;
}

void View::set_background_touch(bool flag)
{
	if(flag)
	{
		lv_obj_clear_flag(get_popups_layer(), LV_OBJ_FLAG_CLICKABLE);		
	}
	else
	{
		lv_obj_add_flag(get_popups_layer(), LV_OBJ_FLAG_CLICKABLE);
	}    
}

void View::update_temp(float temp, char *units)
{
	char buff[10];
	snprintf(buff, sizeof(buff), "%.1f°%s", temp, units);
	_view_detailed.update_temp(buff);
	_view_detailed.update_temp_chart_temp(temp);
	_view_tiles.update_temp(buff);
	_view_crypto.update_temp(temp, units);
}

void View::update_feels_like(float feels_like, char *units)
{
	char buff[10];
	snprintf(buff, sizeof(buff), "%.0f°%s", feels_like, units);
	_view_detailed.update_feels_like(buff);
	_view_detailed.update_temp_chart_feels_like(feels_like);
	_view_tiles.update_feels_like(buff);
	_view_crypto.update_feels_like(feels_like, units);
}

void View::update_icon(UiTypes::WeatherIconType icon)
{
	_view_tiles.update_icon(icon);
}

static void format_precip_val(float val, char *out, size_t out_sz)
{
	if(val <= 0.0f || !std::isfinite(val))
	{
		snprintf(out, out_sz, "0.0");
	}
	else if(val > 99.9f)
	{
		snprintf(out, out_sz, "%.0f", val);
	}
	else
	{
		snprintf(out, out_sz, "%.1f", val);
	}
}

void View::refresh_detailed_precip_footer()
{
	char footer[48];
	if(!_has_precip_live && !_has_precip_rate_max)
	{
		snprintf(footer, sizeof(footer), "%s", UI_VALUES_DEFAULT);
	}
	else
	{
		float live_r = _has_precip_live ? _last_precip_rate : 0.0f;
		float max_r = _has_precip_rate_max
			? Units::convert_precip(_last_precip_rate_max_mm, Settings::get_precip_unit())
			: live_r;
		if(live_r > max_r)
		{
			max_r = live_r;
		}
		char live_s[12];
		char max_s[12];
		format_precip_val(live_r, live_s, sizeof(live_s));
		format_precip_val(max_r, max_s, sizeof(max_s));
		snprintf(footer, sizeof(footer), "#E6EDF3 %s# " LV_SYMBOL_UP " #E6EDF3 %s# %s/h",
			live_s, max_s, _last_precip_units);
	}
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(),
		UiTypes::SimpleTileType::PRECIP_DAILY, NULL, NULL, footer);
}

void View::update_precip(float daily, float rate)
{
	_last_precip_rate = rate;
	_has_precip_live = true;

	char daily_buff[12];
	format_precip_val(daily, daily_buff, sizeof(daily_buff));

	char rate_buff[12];
	format_precip_val(rate, rate_buff, sizeof(rate_buff));

	// Screen 2 (Tiles view with big temperature icon): Shows live Rain Rate
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRECIP_RATE, (char *)UI_SIMPLE_TILE_PRECIP_RATE_TITLE, rate_buff, NULL);

	// Screen 3 (Detailed view with charts): Shows cumulative Daily Rain + live/max rate footer
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRECIP_DAILY, NULL, daily_buff, NULL);
	refresh_detailed_precip_footer();

	_view_crypto.update_precip(daily, rate);
}

void View::update_precip_rate(float rate)
{
	update_precip(rate, rate);
}

void View::update_precip_units(char *units)
{
	if(units != NULL && units[0] != '\0')
	{
		strncpy(_last_precip_units, units, sizeof(_last_precip_units) - 1);
		_last_precip_units[sizeof(_last_precip_units) - 1] = '\0';
	}

	char rate_units[16];
	snprintf(rate_units, sizeof(rate_units), "%s/h", _last_precip_units);

	// Screen 2 (Tiles): mm/h or in/h
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRECIP_RATE, NULL, NULL, rate_units);

	// Screen 3 (Detailed): keep DAILY RAIN bullet header, update inline unit ("mm"/"in") & single-line rate/max footer
	UiTypes::SimpleTile **det_tiles = _view_detailed.get_simple_tiles_array();
	uint16_t det_len = _view_detailed.get_simple_tiles_array_len();
	for(uint16_t i = 0; i < det_len; i++)
	{
		if(det_tiles[i]->get_type() == UiTypes::SimpleTileType::PRECIP_DAILY)
		{
			det_tiles[i]->title(UI_SIMPLE_TILE_PRECIP_DAILY_TITLE);
			det_tiles[i]->inline_unit(_last_precip_units);
		}
	}
	refresh_detailed_precip_footer();

	_view_crypto.update_precip_units(_last_precip_units);
}

void View::update_daily_extremes(const WsData::DailyExtremes &extremes)
{
	char buf[64];

	// 1. Temperature min/max on TempDualTile
	if(!isnan(extremes.temp_min) && !isnan(extremes.temp_max))
	{
		float t_min = Units::convert_temp(extremes.temp_min, Settings::get_temp_unit());
		float t_max = Units::convert_temp(extremes.temp_max, Settings::get_temp_unit());
		snprintf(buf, sizeof(buf), LV_SYMBOL_DOWN " #E6EDF3 %.1f°#  " LV_SYMBOL_UP " #E6EDF3 %.1f°#", t_min, t_max);
		_view_detailed.update_temp_min_max(buf);
	}
	else
	{
		_view_detailed.update_temp_min_max("");
	}

	// 2. Wind peak gust on WindDualTile
	if(!isnan(extremes.wind_gust_max))
	{
		float g_max = Units::convert_wind_speed(extremes.wind_gust_max, Settings::get_wind_speed_unit());
		const WindSpeedUnitDesc *wind_desc = Units::get_wind_speed_unit_desc(nullptr, Settings::get_wind_speed_unit());
		snprintf(buf, sizeof(buf), "Max " LV_SYMBOL_UP " #E6EDF3 %.*f %s#", g_max == 0.0f ? 0 : 1, g_max, wind_desc ? wind_desc->symbol : "");
		_view_detailed.update_wind_peak_gust(buf);
	}
	else
	{
		_view_detailed.update_wind_peak_gust("");
	}

	// 3. Pressure min/max on SimpleTile PRESSURE
	if(!isnan(extremes.pressure_min) && !isnan(extremes.pressure_max))
	{
		float p_min = Units::convert_press(extremes.pressure_min, Settings::get_press_unit());
		float p_max = Units::convert_press(extremes.pressure_max, Settings::get_press_unit());
		snprintf(buf, sizeof(buf), LV_SYMBOL_DOWN " #E6EDF3 %.1f#  " LV_SYMBOL_UP " #E6EDF3 %.1f#", p_min, p_max);
		UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
			UiTypes::SimpleTileType::PRESSURE, NULL, NULL, buf);
	}

	// 4. Humidity min/max on SimpleTile HUMIDITY
	if(!isnan(extremes.hum_min) && !isnan(extremes.hum_max))
	{
		snprintf(buf, sizeof(buf), LV_SYMBOL_DOWN " #E6EDF3 %.0f%%#  " LV_SYMBOL_UP " #E6EDF3 %.0f%%#", extremes.hum_min, extremes.hum_max);
		UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
			UiTypes::SimpleTileType::HUMIDITY, NULL, NULL, buf);
	}

	// 5. Daily Rain live rate + peak rate single-line footer on SimpleTile PRECIP_DAILY
	if(!isnan(extremes.precip_rate_max))
	{
		_last_precip_rate_max_mm = extremes.precip_rate_max;
		_has_precip_rate_max = true;
	}
	else
	{
		_has_precip_rate_max = false;
	}
	refresh_detailed_precip_footer();

	// 6. UV Index peak on SimpleTile UV_INDEX
	if(extremes.uv_max > 0 || extremes.has_data)
	{
		snprintf(buf, sizeof(buf), "Max " LV_SYMBOL_UP " #E6EDF3 %u#", extremes.uv_max);
		UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
			UiTypes::SimpleTileType::UV_INDEX, NULL, NULL, buf);
	}

	// 7. Solar irradiance peak on SimpleTile IRRADIANCE
	if(!isnan(extremes.solar_rad_max))
	{
		snprintf(buf, sizeof(buf), "Max " LV_SYMBOL_UP " #E6EDF3 %.0f#", extremes.solar_rad_max);
		UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
			UiTypes::SimpleTileType::IRRADIANCE, NULL, NULL, buf);
	}
}

void View::update_wind_units(char *units)
{
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, NULL, NULL, units);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, NULL, NULL, units);
	_view_detailed.update_wind_dual_units(units);
	_view_crypto.update_wind_units(units);
}

void View::update_wind_dir(uint16_t wind_dir)
{
	char buff[10];

	int dir_index = ((int)(wind_dir + 22.5f) % 360) / 45;
	char dir[][3] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
	if(dir_index > sizeof(dir) / sizeof(dir[0]) - 1)
	{
		dir_index = -1;
	}
	snprintf(buff, sizeof(buff), "%s", dir_index < 0 ? "-" : dir[dir_index]);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, buff, NULL, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, buff, NULL, NULL);
	_view_detailed.update_wind_dual_dir(buff);
}

void View::update_wind_speed_and_gust(float wind_spd, float wind_gust)
{
	char buff[32];
	int wind_spd_decimals = wind_spd == 0.0f ? 0 : 1;
	int wind_gust_decimals = wind_gust == 0.0f ? 0 : 1;
	snprintf(buff, sizeof(buff), "%.*f #5B6B80 /# %.*f", wind_spd_decimals, wind_spd, wind_gust_decimals, wind_gust);
	_view_detailed.update_wind_dual(buff);
	_view_detailed.update_wind_chart(wind_spd, wind_gust);

	snprintf(buff, sizeof(buff), "%.0f", wind_spd);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, NULL, buff, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, NULL, buff, NULL);
	_view_crypto.update_wind_spd(wind_spd);
}

void View::update_humidity(float hum)
{
	char buff[10];
	snprintf(buff, sizeof(buff), "%.0f", hum);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::HUMIDITY, NULL, buff, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::HUMIDITY, NULL, buff, NULL);
	_view_crypto.update_hum(hum);
}

void View::update_dew(float dew)
{
	_last_dew = dew;
	char buff[10];
	snprintf(buff, sizeof(buff), "%.1f", dew);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::DEW_POINT, NULL, buff, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::DEW_POINT, NULL, buff, NULL);
	_view_crypto.update_dew(dew);

	char detailed_buff[16];
	snprintf(detailed_buff, sizeof(detailed_buff), "%.1f°%s", _last_dew, _last_dew_units);
	_view_tiles.update_dew(detailed_buff);
}

void View::update_dew_units(char *units)
{
	if (units != NULL) {
		strncpy(_last_dew_units, units, sizeof(_last_dew_units) - 1);
		_last_dew_units[sizeof(_last_dew_units) - 1] = '\0';
	}
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::DEW_POINT, NULL, NULL, units);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::DEW_POINT, NULL, NULL, units);
	_view_crypto.update_dew_units(units);

	char detailed_buff[16];
	snprintf(detailed_buff, sizeof(detailed_buff), "%.1f°%s", _last_dew, _last_dew_units);
	_view_tiles.update_dew(detailed_buff);
}

void View::update_pressure(float press)
{
	char buff[10];
	snprintf(buff, sizeof(buff), "%.1f", press);
	if(press < 0.0f)
	{
		snprintf(buff, sizeof(buff), UI_VALUES_DEFAULT);
	}
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRESSURE, NULL, buff, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRESSURE, NULL, buff, NULL);
}

void View::update_pressure_units(char *units)
{
	// Screen 2 (Tiles): units in bottom row
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRESSURE, NULL, NULL, units);

	// Screen 3 (Detailed): keep colored bullet PRESSURE header, bottom row is min/max
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::PRESSURE, (char *)UI_SIMPLE_TILE_PRESSURE_TITLE, NULL, NULL);
}

void View::update_irradiance(float irr)
{
	char buff[10];
	snprintf(buff, sizeof(buff), "%.0f", irr);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::IRRADIANCE, NULL, buff, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::IRRADIANCE, NULL, buff, NULL);
}

void View::update_uv(uint8_t uv)
{
	char buff[10];
	snprintf(buff, sizeof(buff), "%d", uv);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::UV_INDEX, NULL, buff, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::UV_INDEX, NULL, buff, NULL);
}

void View::empty_weather_content()
{
	_has_precip_live = false;
	_has_precip_rate_max = false;
	_view_detailed.update_wind_dual((char *)"-- #5B6B80 /# --");
	_view_detailed.update_wind_dual_dir(UI_VALUES_DEFAULT);
	_view_detailed.update_temp(UI_VALUES_DEFAULT);
	_view_detailed.update_feels_like(UI_VALUES_DEFAULT);
	_view_detailed.update_temp_min_max("");
	_view_detailed.update_wind_peak_gust("");
	_view_tiles.update_temp(UI_VALUES_DEFAULT);
	_view_tiles.update_feels_like(UI_VALUES_DEFAULT);
	_view_crypto.empty_weather_content();
	empty_ws_status();

	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::ANY, NULL, (char *)UI_VALUES_DEFAULT, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::ANY, NULL, (char *)UI_VALUES_DEFAULT, (char *)UI_VALUES_DEFAULT);
	UiTypes::SimpleTile::update_per_type(_view_tiles.get_simple_tiles_array(), _view_tiles.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, NULL, (char *)UI_VALUES_DEFAULT, NULL);
	UiTypes::SimpleTile::update_per_type(_view_detailed.get_simple_tiles_array(), _view_detailed.get_simple_tiles_array_len(), 
		UiTypes::SimpleTileType::WIND, NULL, (char *)UI_VALUES_DEFAULT, NULL);
}

void View::set_wifi_info(char *ssid, int rssi)
{
	char buff[80];
	char *ip = Wifi::get_ip_str();
	if(strlen(ssid) > 15)
	{
		snprintf(buff, sizeof(buff), "SSID: %.15s..., RSSI: %d, IP: %s", ssid, rssi, ip);
	}
	else
	{
		snprintf(buff, sizeof(buff), "SSID: %s, RSSI: %d, IP: %s", ssid, rssi, ip);
	}
	_view_settings._info_wifi.set_info(buff);
	_view_settings.set_about_title(ip);
}

void View::empty_wifi_info()
{
	_view_settings._info_wifi.set_info("SSID: --, RSSI: --, IP: --");
	_view_settings.set_about_title(nullptr);
}

void View::set_gps_info(float lan, float lon, char * time_fmt)
{
	char buff[60];
	snprintf(buff, sizeof(buff), "Lat: %.4f, Lon: %.4f, TS: %s", lan, lon, time_fmt);
	_view_settings._info_gps.set_info(buff);
}

void View::empty_gps_info()
{
	_view_settings._info_gps.set_info("Lat: --, Lon: --, TS: --");
}

void View::set_act_tab(uint16_t tab_index)
{
	// Manually selecting a tab do not trigger the tab_changed event. So we have to set it in both places.
	_view_statusbar.update_nav_index(tab_index);
	_tabview_main.sel_tab(tab_index);
}

void View::set_fw_ver_info(char *fw_ver)
{
	char buff[40];
	snprintf(buff, sizeof(buff), "v%s", fw_ver);
	_view_settings._info_fw_ver.set_info(buff);
}

void View::set_serial_info(char *serial)
{
	_view_settings._info_sn.set_info(serial);
}

void View::set_device_name_info(const char *device_name)
{
	_view_settings._info_dev_name.set_info((char *)device_name);
}

void View::set_ws_pair_info(bool is_paired, uint8_t* sn, size_t sn_len)
{
	if(sn_len == 0 || sn_len > 10 || sn == nullptr) return;

	if(is_paired)
	{
		char buff[50];
		char sn_hex_chars[21];
		for(int i = 0; i < 10; i++)
		{
			snprintf(&sn_hex_chars[2 * i], sizeof(sn_hex_chars), "%02X", sn[i]);
		}
		const char *source = WsHandler::get_active_pair_source() == PairSource::PAIR_SOURCE_CLOUD
			? "Cloud" : "Local";
		snprintf(buff, sizeof(buff), "%s target S/N: %s", source, sn_hex_chars);
			_view_settings._button_unpair.clickable(false);
		_view_settings._button_unpair.set_title(buff);
	}
	else
	{
		_view_settings._button_unpair.set_title("No station target");
		_view_settings._button_unpair.clickable(false);
	}
}

void View::set_ws_pair_info(bool is_paired, uint32_t id)
{
	if(is_paired)
	{
		char buff[40];
		bool is_cloud =
			WsHandler::get_active_pair_source() == PairSource::PAIR_SOURCE_CLOUD;
		snprintf(buff, sizeof(buff), "%s target ID: %08X",
			is_cloud ? "Cloud" : "Local", id);
			_view_settings._button_unpair.clickable(!is_cloud);
		_view_settings._button_unpair.set_title(buff);
	}
	else
	{
		_view_settings._button_unpair.set_title("No station target");
		_view_settings._button_unpair.clickable(false);
	}
}

void View::enable_ws_info(bool freq_is_selectable)
{
	_view_settings._dd_ws_type.hidden(false);
	_view_settings._dd_ws_freq.hidden(false).enable_top_separator();
	if(freq_is_selectable)
	{
		_view_settings._dd_ws_freq.clickable(true);
	}
	_view_settings._info_ws_status.hidden(false).enable_top_separator();
	_view_settings._button_unpair.hidden(false).enable_top_separator();

	if(_view_settings._lbl_ws_sync_section_title.self_lv_obj() != NULL)
	{
		_view_settings._lbl_ws_sync_section_title.del_self();
	}
	if(_view_settings._icon_ws_sync_section_icon.self_lv_obj() != NULL)
	{
		_view_settings._icon_ws_sync_section_icon.del_self();
	}
	if(_view_settings._lbl_ws_sync_section_msg.self_lv_obj() != NULL)
	{
		_view_settings._lbl_ws_sync_section_msg.del_self();
	}
	if(_view_settings._cont_ws_sync_section.self_lv_obj() != NULL)
	{
		_view_settings._cont_ws_sync_section.del_self();
	}
}

void View::set_ws_status(bool is_battery_low, uint8_t reception_perc)
{
	char buff[50];
	snprintf(buff, sizeof(buff), "Battery Level: %s, Reception: %d%%", is_battery_low ? "Low" : "Good", reception_perc);
	_view_settings._info_ws_status.set_info(buff);
}

void View::set_station_radio_info(const char *frequency, const char *power,
	int16_t rssi, int8_t snr, bool signal_available)
{
	if(signal_available)
	{
		snprintf(_station_radio_info, sizeof(_station_radio_info),
			"%s / %s Power / %d RSSI / %d SNR",
			frequency != NULL ? frequency : "--",
			power != NULL ? power : "--", rssi, snr);
	}
	else
	{
		snprintf(_station_radio_info, sizeof(_station_radio_info), "%s / %s Power",
			frequency != NULL ? frequency : "--", power != NULL ? power : "--");
	}
	_view_settings._dd_ws_freq.set_title("Frequency");
	_view_settings._dd_ws_freq.set_display_text(_station_radio_info);
}

void View::empty_ws_status()
{
	_view_settings._info_ws_status.set_info("Battery Level: --, Reception: --");
	_view_settings._dd_ws_freq.set_title("Frequency");
	_view_settings._dd_ws_freq.clear_display_text();
}

lv_obj_t * View::get_popups_layer()
{
	return _layer_popups;
}

void View::update_ai_button_visibility(bool visible)
{
	(void)visible;
	if(_btn_ai_quick != nullptr && _lbl_ai_quick != nullptr)
	{
		lv_obj_clear_flag(_btn_ai_quick, LV_OBJ_FLAG_HIDDEN);
		AiAppliance::RuntimeStatus st = AiAppliance::get_runtime_status();
		int8_t conn = (st.openclaw_connected || st.cloud_bridge_connected) ? 1 : 0;
		if(conn != _last_ai_conn_state)
		{
			_last_ai_conn_state = conn;
			lv_obj_set_style_text_color(_lbl_ai_quick,
				conn ? lv_color_hex(WXM_HEX_GREEN) : lv_color_hex(WXM_HEX_TEXT_3), 0);
		}
	}
}

void sync_ai_button_visibility()
{
	if(_view_context != NULL)
	{
		_view_context->update_ai_button_visibility(AiAppliance::is_active());
	}
}

View &View::realign_children()
{
	_tabview_main.realign();
	_view_statusbar.realign();
	_view_tiles.realign();
	_view_detailed.realign();
	_view_crypto.realign();
	_view_settings.realign();
	return *this;
}

} // namespace UiViewSniffer
