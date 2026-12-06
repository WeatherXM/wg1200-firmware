#ifndef UI_VIEW_STATUSBAR_H
#define UI_VIEW_STATUSBAR_H

#include "ui/include/ui_common.h"

namespace UiViewStatusBar
{

enum class WiFiSignalType
{
	NONE,
	GOOD,
	MEDIUM,
	BAD
};

class View : public UiTypes::ContainerBase<View>
{
  public:
  public:
	View &create(lv_obj_t *parent);
	void update_nav_index(uint8_t index);
	void update_datetime(char *txt);	
	void update_icon_status_ws(UiTypes::StatusIconComponent::StatusType status);
	void update_icon_status_tb(UiTypes::StatusIconComponent::StatusType status);
	void update_icon_status_gps(UiTypes::StatusIconComponent::StatusType status);
	void update_icon_status_wifi(UiTypes::StatusIconComponent::StatusType status, WiFiSignalType signal_type);

  protected:
	View &realign_children();

  private:
	
	UiTypes::LabelComponent _lbl_datetime;
	lv_obj_t *_nav_dots[4] = {};
	uint8_t _active_nav_index = 1;
	UiTypes::StatusIconComponent _icon_ws;
	UiTypes::StatusIconComponent _icon_tb;
	UiTypes::StatusIconComponent _icon_gps;
	UiTypes::StatusIconComponent _icon_wifi;

	const uint16_t _nav_dot_size = 10;
	const uint16_t _nav_pill_width = 22;
	const uint16_t _nav_dot_gap = 6;
	const uint16_t _icon_width = 30;
	const uint16_t _icon_gap = 8;
	const uint16_t _left_offset = 6;
	const uint16_t _right_offset = 4;
};

} // namespace UiViewStatusBar

#endif