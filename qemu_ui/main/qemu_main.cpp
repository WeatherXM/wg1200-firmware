/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY entry point of the WG1200 virtual LCD + Web Server Console firmware.
 *
 * Mirrors the display + web server initialization of main/main.cpp app_main():
 *
 *   bsp_board_init()                      -> qemu_board_init()   (virtual panel)
 *   Settings / Credentials / RAM state    -> QemuStubs::init()
 *   lv_port_init()                        -> the REAL main/lv_port.c
 *   UiThemeWxm::lv_theme_basic_init()     -> the REAL main/ui/ui_theme_wxm.cpp
 *   Wifi + WebServer::start()             -> QemuNet::start()    (QEMU openeth + real web_server.cpp)
 *   Utils::normal_boot() / StateSniffer   -> QemuDirector        (mock data, real views + history)
 */
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

#include "lv_port.h"
#include "ui/include/ui_common.h"
#include "ui/include/ui_theme_wxm.h"

#include "qemu_board.h"
#include "qemu_cli.h"
#include "qemu_director.h"
#include "qemu_net.h"
#include "qemu_stubs.h"

#if !CONFIG_WXM_QEMU_TARGET
#error "qemu_main.cpp belongs to the QEMU-only wg1200_qemu target (CONFIG_WXM_QEMU_TARGET)."
#endif

static const char TAG[] = "QemuMain";

extern "C" void app_main()
{
	esp_log_level_set("*", ESP_LOG_INFO);

	// Halts (never returns) when the firmware is not running under QEMU.
	qemu_board_init();
	QemuStubs::init();

	ESP_LOGI(TAG, "WG1200 virtual LCD + Web Console (QEMU-only). Free heap: %u, free PSRAM: %u",
			 (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

	lv_port_init();

	// Same two calls as main/main.cpp. The LVGL task is already running, so they
	// are made under the UI lock here.
	UiCommon::lock();
	static lv_theme_t *wxm_theme_dark = UiThemeWxm::lv_theme_basic_init(NULL);
	lv_disp_set_theme(NULL, wxm_theme_dark);
	UiCommon::unlock();

	QemuNet::start();
	QemuDirector::start();
	QemuCli::start();
}
