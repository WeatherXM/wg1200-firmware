/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU board shim for the WG1200 virtual LCD target (QEMU-ONLY).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* True only under Espressif's qemu-system-xtensa (-M esp32s3). */
bool qemu_board_is_qemu(void);

/* Bring up the virtual panel (resolution, RGB565, cleared frame buffers).
 * Must run before lv_port_init(). Halts if the firmware is not under QEMU. */
void qemu_board_init(void);

/* Number of complete frames handed to the virtual panel so far. */
uint32_t qemu_board_frame_count(void);

/* Virtual touch panel, in LVGL screen coordinates (0,0 = top-left). */
void qemu_board_touch(bool pressed, int x, int y);

/* Number of times LVGL has sampled the virtual touch panel. A scripted gesture
 * waits for its samples to be read instead of assuming the 20 ms input period,
 * so it does not depend on the emulation speed. */
uint32_t qemu_board_touch_reads(void);

/* Last level requested through the backlight bridge (0..100). */
uint8_t qemu_board_backlight_percent(void);

#ifdef __cplusplus
}
#endif
