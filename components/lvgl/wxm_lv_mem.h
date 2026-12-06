/**
 * WG1200: LVGL heap lives in PSRAM, not in internal DMA-capable SRAM.
 *
 * Selected through CONFIG_LV_MEM_CUSTOM_INCLUDE="wxm_lv_mem.h" (lv_mem.c includes
 * it after lv_conf_internal.h, so the #undef/#define below win).
 *
 * Why: with CONFIG_LV_MEM_CUSTOM=y LVGL used plain malloc(), and
 * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048 sends every malloc() below 2 KB to
 * internal RAM. LVGL objects, styles and label text are all small, so the whole
 * widget tree (~76 KB on the bench, measured per caller) sat in the only memory
 * Wi-Fi, TLS, SPI DMA and task stacks can use, and every new widget shrank it.
 *
 * Safe because nothing here is touched with the flash cache disabled or handed to
 * a DMA peripheral: the esp-lcd ISR only reaches lv_disp_flush_ready(), which
 * reads the static disp_drv/draw_buf in lv_port.c, and the draw buffers are
 * allocated there explicitly. Internal RAM stays as the fallback.
 */
#ifndef WXM_LV_MEM_H
#define WXM_LV_MEM_H

#include <stddef.h>
#include <stdlib.h>
#include "sdkconfig.h"

#if defined(CONFIG_SPIRAM) && defined(ESP_PLATFORM)
#include "esp_heap_caps.h"

#define WXM_LV_MEM_PSRAM 1 /* marker checked by tools/wg1200_qa_gate.py */

static inline void *wxm_lv_malloc(size_t size)
{
    return heap_caps_malloc_prefer(size, 2,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static inline void *wxm_lv_realloc(void *ptr, size_t size)
{
    return heap_caps_realloc_prefer(ptr, size, 2,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

#undef LV_MEM_CUSTOM_ALLOC
#undef LV_MEM_CUSTOM_REALLOC
#undef LV_MEM_CUSTOM_FREE
#define LV_MEM_CUSTOM_ALLOC   wxm_lv_malloc
#define LV_MEM_CUSTOM_REALLOC wxm_lv_realloc
#define LV_MEM_CUSTOM_FREE    heap_caps_free
#endif

#endif /* WXM_LV_MEM_H */
