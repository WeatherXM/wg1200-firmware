/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY UART0 command line for the WG1200 virtual LCD firmware.
 *
 * QEMU reads every GPIO as 0, so there is no usable button: this line-based
 * CLI on UART0 (QEMU `-serial`) is the only input. It is a thin text front-end
 * for the QemuDirector API.
 *
 * Protocol (what tools/run_wg1200_qemu_ui.py synchronises on):
 *   - one command per line, terminated by LF or CR, tokens separated by spaces;
 *   - every command prints exactly ONE completion line, at the start of a line:
 *         OK <command and arguments as accepted>
 *         ERR <command>: <reason>
 *     Informational output (help text, `QEMU_UI: INFO ...`) comes before it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"

#include "qemu_cli.h"
#include "qemu_director.h"

#if !CONFIG_WXM_QEMU_TARGET
#error "qemu_cli.cpp belongs to the QEMU-only wg1200_qemu target (CONFIG_WXM_QEMU_TARGET)."
#endif

namespace QemuCli
{
static const char TAG[] = "QemuCli";

static const uart_port_t CLI_UART = UART_NUM_0;
static const int CLI_LINE_MAX = 96;
static const int CLI_MAX_ARGS = 5;
static const int CLI_TASK_STACK = 6144;
static const int CLI_TASK_PRIORITY = 4;

static const char HELP_TEXT[] =
	"QEMU_UI: commands (one per line; each answers `OK ...` or `ERR ...`)\n"
	"  help                                   this text\n"
	"  info                                   one-line state summary\n"
	"  view <splash|settings|tiles|detailed|crypto|wifi|recovery>\n"
	"  tab <next|prev>                        step through the four main tabs\n"
	"  scroll <y>                             scroll the Settings tab to y px (clamped)\n"
	"  alert <lowbat|net|inactive|abnormal|reception|sd|off>\n"
	"  claim <open|success|fail|close>        claiming popup\n"
	"  units <metric|imperial>\n"
	"  status <ws|tb|gps|wifi> <ok|warn|err|none>   status bar icons\n"
	"  data <live|off>                        mock packets on / station inactive\n"
	"  freeze <on|off>                        stop / resume automatic UI updates\n"
	"  prefill <n>                            feed n mock packets (1..1440)\n"
	"  tap <x> <y>                            virtual touch, screen coordinates\n"
	"  drag <x0> <y0> <x1> <y1>               press, move, release\n"
	"  swipe <left|right|up|down>             drag across the middle of the screen\n"
	"  settle [ms]                            wait for animations (default 1500), then draw\n"
	"  wait <ms>                              do nothing for ms milliseconds (0..60000)\n"
	"  refresh                                draw + present the current frame now\n";

static void reply_ok(int argc, char **argv)
{
	char line[CLI_LINE_MAX + 8] = "OK";
	for(int i = 0; i < argc; i++)
	{
		strlcat(line, " ", sizeof(line));
		strlcat(line, argv[i], sizeof(line));
	}
	printf("%s\n", line);
}

static void reply_err(const char *cmd, const char *reason)
{
	printf("ERR %s: %s\n", cmd, reason);
}

/** Strict decimal integer parse (optional sign). */
static bool parse_int(const char *str, int *out)
{
	if(str == NULL || *str == '\0')
	{
		return false;
	}
	char *end = NULL;
	long val = strtol(str, &end, 10);
	if(*end != '\0')
	{
		return false;
	}
	*out = (int)val;
	return true;
}

static void handle_line(char *line)
{
	char *argv[CLI_MAX_ARGS] = {};
	int argc = 0;
	char *saveptr = NULL;
	for(char *tok = strtok_r(line, " \t", &saveptr); tok != NULL; tok = strtok_r(NULL, " \t", &saveptr))
	{
		if(argc == CLI_MAX_ARGS)
		{
			reply_err(argv[0], "too many arguments");
			return;
		}
		argv[argc++] = tok;
	}
	if(argc == 0)
	{
		return;
	}
	const char *cmd = argv[0];
	const int nargs = argc - 1;

	// Commands that work before the main UI exists.
	if(strcmp(cmd, "help") == 0)
	{
		fputs(HELP_TEXT, stdout);
		reply_ok(1, argv);
		return;
	}
	if(strcmp(cmd, "info") == 0)
	{
		QemuDirector::print_info();
		reply_ok(1, argv);
		return;
	}
	if(strcmp(cmd, "freeze") == 0)
	{
		if(nargs != 1 || (strcmp(argv[1], "on") != 0 && strcmp(argv[1], "off") != 0))
		{
			reply_err(cmd, "usage: freeze <on|off>");
			return;
		}
		QemuDirector::set_frozen(strcmp(argv[1], "on") == 0);
		reply_ok(argc, argv);
		return;
	}
	if(strcmp(cmd, "refresh") == 0)
	{
		QemuDirector::refresh_now();
		reply_ok(1, argv);
		return;
	}
	if(strcmp(cmd, "settle") == 0)
	{
		int timeout_ms = 1500;
		if(nargs > 1 || (nargs == 1 && (!parse_int(argv[1], &timeout_ms) || timeout_ms < 0 || timeout_ms > 60000)))
		{
			reply_err(cmd, "usage: settle [0..60000 ms]");
			return;
		}
		const int running = QemuDirector::settle(timeout_ms);
		printf("QEMU_UI: SETTLE running_animations=%d\n", running);
		reply_ok(argc, argv);
		return;
	}
	if(strcmp(cmd, "wait") == 0)
	{
		int ms = 0;
		if(nargs != 1 || !parse_int(argv[1], &ms) || ms < 0 || ms > 60000)
		{
			reply_err(cmd, "usage: wait <0..60000 ms>");
			return;
		}
		vTaskDelay(pdMS_TO_TICKS(ms));
		reply_ok(argc, argv);
		return;
	}
	if(strcmp(cmd, "tap") == 0)
	{
		int x = 0, y = 0;
		if(nargs != 2 || !parse_int(argv[1], &x) || !parse_int(argv[2], &y) ||
		   x < 0 || x >= CONFIG_LCD_EVB_SCREEN_WIDTH || y < 0 || y >= CONFIG_LCD_EVB_SCREEN_HEIGHT)
		{
			reply_err(cmd, "usage: tap <x> <y> (inside the screen)");
			return;
		}
		QemuDirector::tap(x, y);
		reply_ok(argc, argv);
		return;
	}
	if(strcmp(cmd, "drag") == 0)
	{
		int p[4] = {};
		bool ok = nargs == 4;
		for(int i = 0; ok && i < 4; i++)
		{
			const int limit = (i % 2 == 0) ? CONFIG_LCD_EVB_SCREEN_WIDTH : CONFIG_LCD_EVB_SCREEN_HEIGHT;
			ok = parse_int(argv[i + 1], &p[i]) && p[i] >= 0 && p[i] < limit;
		}
		if(!ok)
		{
			reply_err(cmd, "usage: drag <x0> <y0> <x1> <y1> (inside the screen)");
			return;
		}
		QemuDirector::drag(p[0], p[1], p[2], p[3]);
		reply_ok(argc, argv);
		return;
	}
	if(strcmp(cmd, "swipe") == 0)
	{
		if(nargs != 1 || !QemuDirector::swipe(argv[1]))
		{
			reply_err(cmd, "usage: swipe <left|right|up|down>");
			return;
		}
		reply_ok(argc, argv);
		return;
	}

	// Everything below drives the main UI.
	bool known = true;
	bool usage_ok = true;
	bool done = false;
	const char *usage = "";

	if(strcmp(cmd, "view") == 0)
	{
		usage = "usage: view <splash|settings|tiles|detailed|crypto|wifi|recovery>";
		usage_ok = nargs == 1;
	}
	else if(strcmp(cmd, "tab") == 0)
	{
		usage = "usage: tab <next|prev>";
		usage_ok = nargs == 1 && (strcmp(argv[1], "next") == 0 || strcmp(argv[1], "prev") == 0);
	}
	else if(strcmp(cmd, "scroll") == 0)
	{
		usage = "usage: scroll <y>";
		int y = 0;
		usage_ok = nargs == 1 && parse_int(argv[1], &y) && y >= 0 && y <= 4000;
	}
	else if(strcmp(cmd, "alert") == 0)
	{
		usage = "usage: alert <lowbat|net|inactive|abnormal|reception|sd|off>";
		usage_ok = nargs == 1;
	}
	else if(strcmp(cmd, "claim") == 0)
	{
		usage = "usage: claim <open|success|fail|close>";
		usage_ok = nargs == 1;
	}
	else if(strcmp(cmd, "units") == 0)
	{
		usage = "usage: units <metric|imperial>";
		usage_ok = nargs == 1;
	}
	else if(strcmp(cmd, "status") == 0)
	{
		usage = "usage: status <ws|tb|gps|wifi> <ok|warn|err|none>";
		usage_ok = nargs == 2;
	}
	else if(strcmp(cmd, "data") == 0)
	{
		usage = "usage: data <live|off>";
		usage_ok = nargs == 1;
	}
	else if(strcmp(cmd, "prefill") == 0)
	{
		usage = "usage: prefill <1..1440>";
		int n = 0;
		usage_ok = nargs == 1 && parse_int(argv[1], &n) && n >= 1 && n <= 1440;
	}
	else
	{
		known = false;
	}

	if(!known)
	{
		reply_err(cmd, "unknown command (try `help`)");
		return;
	}
	if(!usage_ok)
	{
		reply_err(cmd, usage);
		return;
	}
	if(!QemuDirector::is_ready())
	{
		reply_err(cmd, "not ready (main UI is still booting; wait for `QEMU_UI: READY`)");
		return;
	}

	if(strcmp(cmd, "view") == 0)
	{
		done = QemuDirector::show_view(argv[1]);
	}
	else if(strcmp(cmd, "tab") == 0)
	{
		done = QemuDirector::tab_step(strcmp(argv[1], "next") == 0 ? 1 : -1);
	}
	else if(strcmp(cmd, "scroll") == 0)
	{
		done = QemuDirector::settings_scroll(atoi(argv[1]));
	}
	else if(strcmp(cmd, "alert") == 0)
	{
		done = QemuDirector::alert(argv[1]);
	}
	else if(strcmp(cmd, "claim") == 0)
	{
		done = QemuDirector::claim(argv[1]);
	}
	else if(strcmp(cmd, "units") == 0)
	{
		done = QemuDirector::set_units(argv[1]);
	}
	else if(strcmp(cmd, "status") == 0)
	{
		done = QemuDirector::set_status(argv[1], argv[2]);
	}
	else if(strcmp(cmd, "data") == 0)
	{
		done = QemuDirector::set_data(argv[1]);
	}
	else if(strcmp(cmd, "prefill") == 0)
	{
		done = QemuDirector::prefill(atoi(argv[1]));
	}

	if(done)
	{
		reply_ok(argc, argv);
	}
	else
	{
		reply_err(cmd, usage);
	}
}

static void cli_task(void *)
{
	static char line[CLI_LINE_MAX + 1];
	int len = 0;
	bool overflow = false;

	while(1)
	{
		uint8_t ch = 0;
		if(uart_read_bytes(CLI_UART, &ch, 1, portMAX_DELAY) != 1)
		{
			continue;
		}
		if(ch == '\n' || ch == '\r')
		{
			if(overflow)
			{
				reply_err("line", "too long");
			}
			else if(len > 0)
			{
				line[len] = '\0';
				handle_line(line);
			}
			len = 0;
			overflow = false;
			continue;
		}
		if(ch < 0x20 || ch > 0x7e)
		{
			continue; // control / non-ASCII bytes are ignored
		}
		if(len < CLI_LINE_MAX)
		{
			line[len++] = (char)ch;
		}
		else
		{
			overflow = true;
		}
	}
}

void start()
{
	// RX through the UART driver; stdout keeps using the console VFS on the same port.
	esp_err_t err = uart_driver_install(CLI_UART, 1024, 0, 0, NULL, 0);
	if(err != ESP_OK)
	{
		ESP_LOGE(TAG, "uart_driver_install failed: %s. The CLI is unavailable.", esp_err_to_name(err));
		return;
	}
	xTaskCreatePinnedToCore(cli_task, "qemu_cli", CLI_TASK_STACK, NULL, CLI_TASK_PRIORITY, NULL, 0);
	printf("QEMU_UI: CLI ready on UART0 (type `help`)\n");
}

} // namespace QemuCli
