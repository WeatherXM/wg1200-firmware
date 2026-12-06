/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY "director": builds the real WG1200 views the way
 * main/state_sniffer.cpp does and feeds them mock weather-station data.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

namespace WsFields { struct FieldPack; }

namespace QemuDirector
{

/** Boot sequence (splash -> main UI) + the 1 Hz update task. */
void start();

/** True once the main (sniffer) UI exists and commands may switch views. */
bool is_ready();

/** splash | settings | tiles | detailed | crypto | wifi | recovery */
bool show_view(const char *name);

/** Step through the four main tabs: +1 next, -1 previous. */
bool tab_step(int dir);

/** Scroll the Settings tab to an absolute y offset (clamped to its content). */
bool settings_scroll(int y);

/** lowbat | net | inactive | abnormal | reception | sd | off */
bool alert(const char *name);

/** open | success | fail | close */
bool claim(const char *action);

/** metric | imperial */
bool set_units(const char *name);

/** icon: ws | tb | gps | wifi     state: ok | warn | err | none */
bool set_status(const char *icon, const char *state);

/** live: mock packets every 2 s. off: station inactive, tiles show "--". */
bool set_data(const char *mode);

/** Stop / resume every automatic UI update (deterministic screenshots). */
void set_frozen(bool frozen);

/** Feed `samples` mock packets at once (one simulated minute each). */
bool prefill(int samples);

/** Virtual touch, LVGL screen coordinates. */
void tap(int x, int y);
/** Press at (x0,y0), move to (x1,y1) in 10 steps, release. */
void drag(int x0, int y0, int x1, int y1);
/** left | right | up | down: a drag across the middle of the screen. */
bool swipe(const char *dir);

/** Render + present the current frame now (do not wait for the LVGL task). */
void refresh_now();

/**
 * Wait (at most `timeout_ms`) until no LVGL animation and no touch scroll is
 * running, then render + present. Returns the number of animations still
 * running (endless ones such as a spinner never stop), 0 when the screen is static.
 */
int settle(int timeout_ms);

/** One-line state summary for the CLI. */
void print_info();

/** Live bridge for the QEMU HTTP Web Server Console (`main/ws/web_server.cpp`). */
bool get_latest_field_pack(WsFields::FieldPack *out);
float get_current_pressure_hpa();
float get_daily_precip_mm();
float get_precip_rate_mmh();
void sync_from_settings();
void show_ai_card(const char *title, const char *subtitle, const char *body, const char *accent_hex);
void clear_ai_card();

} // namespace QemuDirector
