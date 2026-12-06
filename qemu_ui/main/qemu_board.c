/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU board shim for the WG1200 virtual LCD target (QEMU-ONLY).
 *
 * The production LVGL port (main/lv_port.c) is compiled unmodified. This file
 * supplies the small BSP surface it links against, declared by the REAL
 * headers (components/bsp/include/bsp_board.h, bsp_lcd.h, src/indev/indev.h,
 * main/include/backlight_bridge.h), and routes it to the virtual RGB panel of
 * Espressif's QEMU instead of the ST7701 / LCD_CAM / FT5x06 hardware:
 *
 *   bsp_board_get_description()  480x480 RGB panel with a touch panel
 *   bsp_lcd_get_frame_buffer()   the two full-frame buffers (in QEMU VRAM)
 *   bsp_lcd_flush()              "show this frame buffer" on the last flush
 *   indev_get_major_value()      virtual touch, driven by the UART CLI
 *   backlight_set_level_percent_c()  recorded, not emulated
 *
 * Virtual panel = QEMU device "display.esp.rgb" (hw/display/esp_rgb.c, tag
 * esp-develop-9.2.2-20250817): registers at 0x21000000, guest-visible VRAM at
 * 0x20000000. The device copies the announced rectangle out of guest memory
 * whenever the host refreshes the console (SDL window) or a `screendump` is
 * taken, and only accepts source addresses inside that VRAM window or internal
 * DRAM. That is why the LVGL frame buffers are placed in the VRAM window rather
 * than in PSRAM as on the device.
 */
#include <string.h>

#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_board.h"
#include "bsp_lcd.h"
#include "indev/indev.h"
#include "backlight_bridge.h"

#include "qemu_board.h"

#if !CONFIG_WXM_QEMU_TARGET
#error "qemu_board.c belongs to the QEMU-only wg1200_qemu target (CONFIG_WXM_QEMU_TARGET)."
#endif
#if !CONFIG_LCD_AVOID_TEAR || !CONFIG_LCD_LVGL_DIRECT_MODE
#error "wg1200_qemu mirrors wg1200_release: CONFIG_LCD_AVOID_TEAR + CONFIG_LCD_LVGL_DIRECT_MODE are required."
#endif

static const char *TAG = "qemu_board";

/* ---- hw/display/esp_rgb.h -------------------------------------------------- */
#define QEMU_RGB_REG_BASE       0x21000000u
#define QEMU_RGB_VRAM_BASE      0x20000000u
#define QEMU_RGB_MAX_WIDTH      800u
#define QEMU_RGB_MAX_HEIGHT     600u
#define QEMU_RGB_VRAM_SIZE      (QEMU_RGB_MAX_WIDTH * QEMU_RGB_MAX_HEIGHT * 4u)

typedef struct {
    volatile uint32_t version;         /* 0x00  [31:16] major, [15:0] minor            */
    volatile uint32_t win_size;        /* 0x04  [31:16] width, [15:0] height           */
    volatile uint32_t update_from;     /* 0x08  [31:16] x,     [15:0] y  (inclusive)   */
    volatile uint32_t update_to;       /* 0x0c  [31:16] x,     [15:0] y  (exclusive)   */
    volatile uint32_t update_content;  /* 0x10  guest address of the pixel data        */
    volatile uint32_t update_status;   /* 0x14  bit0 ENA: copy on next host refresh    */
    volatile uint32_t bpp;             /* 0x18  16 (RGB565) or 32 (XRGB8888)           */
} qemu_rgb_dev_t;

#define QEMU_RGB ((qemu_rgb_dev_t *)QEMU_RGB_REG_BASE)

/* hw/xtensa/esp32s3.c stores "QEMU" at APB_CTRL(SYSCON) + 0x3F8. On silicon this
 * word is not that value, so it tells the emulator and a real chip apart. */
#define QEMU_SIGNATURE_REG      (*(volatile uint32_t *)(0x60026000u + 0x3F8u))
#define QEMU_SIGNATURE          0x51454d55u

#define LCD_W                   ((uint32_t)CONFIG_LCD_EVB_SCREEN_WIDTH)
#define LCD_H                   ((uint32_t)CONFIG_LCD_EVB_SCREEN_HEIGHT)
#define FRAME_BYTES             (LCD_W * LCD_H * sizeof(uint16_t))     /* RGB565 */

_Static_assert(CONFIG_LCD_EVB_SCREEN_WIDTH <= QEMU_RGB_MAX_WIDTH &&
               CONFIG_LCD_EVB_SCREEN_HEIGHT <= QEMU_RGB_MAX_HEIGHT,
               "panel larger than QEMU's virtual RGB device");
_Static_assert(2u * CONFIG_LCD_EVB_SCREEN_WIDTH * CONFIG_LCD_EVB_SCREEN_HEIGHT * 2u <= QEMU_RGB_VRAM_SIZE,
               "two RGB565 frame buffers must fit QEMU's VRAM window");

static uint8_t *const s_fb0 = (uint8_t *)QEMU_RGB_VRAM_BASE;
#define s_fb1 (s_fb0 + FRAME_BYTES)

/* ---- board description (what lv_port.c reads) ------------------------------ */
/* Mirrors the fields of the WG1200 entry in
 * components/bsp/src/boards/sensecap_indicator_board.c that lv_port.c and the UI
 * consume: resolution, RGB interface, and "input device is a touch panel". */
static board_res_desc_t s_board_desc = {
    .FUNC_LCD_EN = true,
    .LCD_BUS_WIDTH = 16,
    .LCD_IFACE = LCD_IFACE_RGB,
    .LCD_DISP_IC_STR = "qemu-rgb",
    .LCD_WIDTH = CONFIG_LCD_EVB_SCREEN_WIDTH,
    .LCD_HEIGHT = CONFIG_LCD_EVB_SCREEN_HEIGHT,
    .LCD_FREQ = CONFIG_LCD_EVB_SCREEN_FREQ * 1000 * 1000,
    .GPIO_LCD_BL = GPIO_NUM_NC,
    .BSP_INDEV_IS_TP = true,
    .BSP_BUTTON_EN = false,
};

const board_res_desc_t *bsp_board_get_description(void)
{
    return &s_board_desc;
}

/* ---- virtual panel ---------------------------------------------------------- */
static bool (*s_trans_done_cb)(void *) = NULL;
static void *s_trans_done_arg = NULL;
static bool (*s_flush_is_last)(void) = NULL;
static void (*s_direct_mode_copy)(void) = NULL;
static volatile uint32_t s_frame_count = 0;

bool qemu_board_is_qemu(void)
{
    return QEMU_SIGNATURE_REG == QEMU_SIGNATURE;
}

void qemu_board_init(void)
{
    if (!qemu_board_is_qemu()) {
        /* Never touch 0x20000000 / 0x21000000 on silicon: they do not exist. */
        for (;;) {
            esp_rom_printf("wg1200_qemu: this firmware only runs under qemu-system-xtensa "
                           "-M esp32s3. Halting.\n");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }
    const uint32_t ver = QEMU_RGB->version;
    memset(s_fb0, 0, 2 * FRAME_BYTES);
    QEMU_RGB->win_size = (LCD_W << 16) | LCD_H;
    QEMU_RGB->bpp = 16;                               /* RGB565 == LV_COLOR_DEPTH_16 */
    ESP_LOGI(TAG, "QEMU virtual RGB panel v%u.%u: %ux%u RGB565, frame buffers @%p / %p",
             (unsigned)(ver >> 16), (unsigned)(ver & 0xffff), (unsigned)LCD_W, (unsigned)LCD_H,
             s_fb0, s_fb1);
}

/* Announce a complete frame. QEMU copies it out of guest memory on its next
 * console refresh (SDL) or screendump; ENA is cleared by the device afterwards.
 * The whole frame is announced every time so a headless screendump taken at any
 * moment returns one consistent, fully rendered frame. */
static void qemu_rgb_present(const void *frame)
{
    QEMU_RGB->update_from = 0;
    QEMU_RGB->update_to = (LCD_W << 16) | LCD_H;
    QEMU_RGB->update_content = (uint32_t)(uintptr_t)frame;
    QEMU_RGB->update_status = 1;
    s_frame_count++;
}

uint32_t qemu_board_frame_count(void)
{
    return s_frame_count;
}

/* Same contract as components/bsp/src/peripherals/bsp_lcd.c in direct mode:
 * on the last flush of a refresh, show the buffer LVGL just completed, let
 * lv_port.c copy the dirty areas into the other buffer, then report "done".
 * The hardware version additionally waits for the panel VSYNC; there is no
 * scan-out to wait for here. */
esp_err_t bsp_lcd_flush(int x1, int y1, int x2, int y2, const void *p_data)
{
    (void)x1; (void)y1; (void)x2; (void)y2;
    if (s_flush_is_last == NULL || s_flush_is_last()) {
        qemu_rgb_present(p_data);
        if (s_direct_mode_copy) {
            s_direct_mode_copy();
        }
    }
    if (s_trans_done_cb) {
        s_trans_done_cb(s_trans_done_arg);
    }
    return ESP_OK;
}

esp_err_t bsp_lcd_set_cb(bool (*trans_done_cb)(void *), void *data)
{
    s_trans_done_cb = trans_done_cb;
    s_trans_done_arg = data;
    return ESP_OK;
}

void bsp_lcd_get_frame_buffer(void **buf1, void **buf2)
{
    *buf1 = s_fb0;
    *buf2 = s_fb1;
}

void bsp_lcd_direct_mode_register(void (*func)(void))
{
    s_direct_mode_copy = func;
}

void bsp_lcd_flush_is_last_register(bool (*func)(void))
{
    s_flush_is_last = func;
}

/* lv_port.c syncs the PSRAM data cache after copying dirty areas between the
 * two frame buffers. The QEMU VRAM window is plain RAM (no cache in front of
 * it, and not a cache-mapped address esp_cache_msync() would accept), so calls
 * for that window succeed as no-ops. Everything else goes to the real one. */
esp_err_t __real_esp_cache_msync(void *addr, size_t size, int flags);

esp_err_t __wrap_esp_cache_msync(void *addr, size_t size, int flags)
{
    const uintptr_t a = (uintptr_t)addr;
    if (a >= QEMU_RGB_VRAM_BASE && size <= QEMU_RGB_VRAM_SIZE &&
        a + size <= QEMU_RGB_VRAM_BASE + QEMU_RGB_VRAM_SIZE) {
        return ESP_OK;
    }
    return __real_esp_cache_msync(addr, size, flags);
}

/* ---- virtual touch panel ---------------------------------------------------- */
static volatile bool s_touch_pressed = false;
static volatile int32_t s_touch_x = 0;
static volatile int32_t s_touch_y = 0;
static volatile uint32_t s_touch_reads = 0;

void qemu_board_touch(bool pressed, int x, int y)
{
    /* lv_port.c touchpad_read() maps the raw panel sample as
     *   point.x = CONFIG_LCD_EVB_SCREEN_WIDTH  - raw.x
     *   point.y = CONFIG_LCD_EVB_SCREEN_HEIGHT - raw.y
     * so hand it the mirrored sample to land on the requested LVGL point. */
    s_touch_x = (int32_t)LCD_W - x;
    s_touch_y = (int32_t)LCD_H - y;
    s_touch_pressed = pressed;
}

esp_err_t indev_get_major_value(indev_data_t *data)
{
    if (data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    data->x = s_touch_x;
    data->y = s_touch_y;
    data->z = 0;
    data->btn_val = 0;
    data->pressed = s_touch_pressed;
    s_touch_reads++;
    return ESP_OK;
}

uint32_t qemu_board_touch_reads(void)
{
    return s_touch_reads;
}

/* ---- backlight -------------------------------------------------------------- */
static volatile uint8_t s_backlight_percent = 100;

void backlight_set_level_percent_c(uint8_t percent, backlight_wake_reason_t reason)
{
    s_backlight_percent = percent > 100 ? 100 : percent;
    ESP_LOGI(TAG, "backlight -> %u%% (reason %d; recorded, not emulated)",
             (unsigned)s_backlight_percent, (int)reason);
}

uint8_t qemu_board_backlight_percent(void)
{
    return s_backlight_percent;
}
