#include "ui/views/include/ui_view_statusbar.h"
#include "ui/resources/ui_resources.h"

namespace UiViewStatusBar
{

View &View::create(lv_obj_t *parent)
{
	_parent_lv_obj = parent;
	_self_lv_obj = lv_obj_create(_parent_lv_obj);
	lv_obj_remove_style_all(_self_lv_obj);
	lv_obj_add_style(_self_lv_obj, UiThemeWxm::get_style_obj_basic(), LV_PART_ANY);

	_lbl_datetime.create(_self_lv_obj)
		.style(UiThemeWxm::get_style_heading_5())
		.color(UI_TEXT_COLOR_LIGHT)
		.text("")
		.align(LV_ALIGN_LEFT_MID, 10, 0);

	for(uint8_t i = 0; i < 4; i++)
	{
		_nav_dots[i] = lv_obj_create(_self_lv_obj);
		lv_obj_remove_style_all(_nav_dots[i]);
		lv_obj_set_size(_nav_dots[i], _nav_dot_size, _nav_dot_size);
		lv_obj_set_style_radius(_nav_dots[i], 5, 0);
		lv_obj_set_style_bg_opa(_nav_dots[i], LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(_nav_dots[i], lv_color_hex(WXM_HEX_BORDER), 0);
		lv_obj_clear_flag(_nav_dots[i], LV_OBJ_FLAG_CLICKABLE);
		lv_obj_clear_flag(_nav_dots[i], LV_OBJ_FLAG_SCROLLABLE);
	}


	_icon_ws.create(_self_lv_obj)
		.status_config(UiTypes::StatusIconComponent::StatusType::NONE, &UiResources::icon_ws_error,
					   UiThemeWxm::get_color_neg())
		.status_config(UiTypes::StatusIconComponent::StatusType::POS, &UiResources::icon_ws_ok,
					   UiThemeWxm::get_color_pos())
		.status_config(UiTypes::StatusIconComponent::StatusType::NEG, &UiResources::icon_ws_error,
					   UiThemeWxm::get_color_neg())
		.status_config(UiTypes::StatusIconComponent::StatusType::WARN, &UiResources::icon_ws_warning,
					   UiThemeWxm::get_color_warn())
		.status(UiTypes::StatusIconComponent::StatusType::NONE)
		.align(LV_ALIGN_RIGHT_MID, -(83), 0);
	_icon_tb.create(_self_lv_obj)
		.status_config(UiTypes::StatusIconComponent::StatusType::NONE, &UiResources::icon_tb_ok,
					   UiThemeWxm::get_color_neg())
		.status_config(UiTypes::StatusIconComponent::StatusType::POS, &UiResources::icon_tb_ok,
					   UiThemeWxm::get_color_pos())
		.status_config(UiTypes::StatusIconComponent::StatusType::NEG, &UiResources::icon_tb_ok,
					   UiThemeWxm::get_color_neg())
		.status(UiTypes::StatusIconComponent::StatusType::NONE)
		.align(LV_ALIGN_RIGHT_MID, -(55), 0);
	_icon_gps.create(_self_lv_obj)
		.status_config(UiTypes::StatusIconComponent::StatusType::NONE, &UiResources::icon_gps_ok,
					   UiThemeWxm::get_color_neg())
		.status_config(UiTypes::StatusIconComponent::StatusType::POS, &UiResources::icon_gps_ok,
					   UiThemeWxm::get_color_pos())
		.status_config(UiTypes::StatusIconComponent::StatusType::NEG, &UiResources::icon_gps_ok,
					   UiThemeWxm::get_color_neg())
		.status(UiTypes::StatusIconComponent::StatusType::NONE)
		.align(LV_ALIGN_RIGHT_MID, -(31), 0);
	_icon_wifi.create(_self_lv_obj)
		.status_config(UiTypes::StatusIconComponent::StatusType::NONE, &UiResources::icon_wifi_error,
					   UiThemeWxm::get_color_neg())
		.status_config(UiTypes::StatusIconComponent::StatusType::POS, &UiResources::icon_wifi_ok_full,
					   UiThemeWxm::get_color_pos())
		.status_config(UiTypes::StatusIconComponent::StatusType::WARN, &UiResources::icon_wifi_warning,
					   UiThemeWxm::get_color_warn())
		.status_config(UiTypes::StatusIconComponent::StatusType::NEG, &UiResources::icon_wifi_error,
					   UiThemeWxm::get_color_neg())
		.status(UiTypes::StatusIconComponent::StatusType::NONE)
		.align(LV_ALIGN_RIGHT_MID, -(7), 0);

	update_nav_index(1);
	return *this;
}

View &View::realign_children()
{
	_lbl_datetime.realign();
	update_nav_index(_active_nav_index);
	_icon_ws.realign();
	_icon_tb.realign();
	_icon_gps.realign();
	_icon_wifi.realign();
	return *this;
}

void View::update_datetime(char *txt)
{
	_lbl_datetime.text(txt);
}

void View::update_nav_index(uint8_t index)
{
	if(index > 3)
	{
		index = 1;
	}
	_active_nav_index = index;
	const int total_w = 3 * _nav_dot_size + _nav_pill_width + 3 * _nav_dot_gap; // 70px
	int cur_x = (UI_SCREEN_WIDTH - total_w) / 2; // 205px
	for(uint8_t i = 0; i < 4; i++)
	{
		if(_nav_dots[i] == nullptr)
		{
			continue;
		}
		int w = (i == _active_nav_index) ? _nav_pill_width : _nav_dot_size;
		lv_obj_set_size(_nav_dots[i], w, _nav_dot_size);
		lv_obj_set_style_bg_color(_nav_dots[i],
			(i == _active_nav_index) ? lv_color_hex(WXM_HEX_CYAN) : lv_color_hex(WXM_HEX_BORDER), 0);
		lv_obj_align(_nav_dots[i], LV_ALIGN_LEFT_MID, cur_x, 0);
		cur_x += w + _nav_dot_gap;
	}
}

void View::update_icon_status_ws(UiTypes::StatusIconComponent::StatusType status)
{
	_icon_ws.status(status);
}

void View::update_icon_status_tb(UiTypes::StatusIconComponent::StatusType status)
{
	_icon_tb.status(status);
}

void View::update_icon_status_gps(UiTypes::StatusIconComponent::StatusType status)
{
	_icon_gps.status(status);
}

void View::update_icon_status_wifi(UiTypes::StatusIconComponent::StatusType status, WiFiSignalType signal_type)
{
	_icon_wifi.status(status);
	if(UiTypes::StatusIconComponent::StatusType::POS == status)
	{
		if(WiFiSignalType::MEDIUM == signal_type)
		{
			// TODO:
			// _icon_wifi.status_config(UiTypes::StatusIconComponent::StatusType::POS,
			// img).status(UiTypes::StatusIconComponent::StatusType::POS);
		}
		else if(WiFiSignalType::BAD == signal_type)
		{
			// TODO:
			// _icon_wifi.status_config(UiTypes::StatusIconComponent::StatusType::POS,
			// img).status(UiTypes::StatusIconComponent::StatusType::POS);
		}
	}
}

} // namespace UiViewStatusBar