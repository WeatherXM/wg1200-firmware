#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Runtime mode helper for the WG1200 1-app-firmware / 2-bootloaders / 2-runtime-modes
 * architecture.
 *
 * Returns true when running in Open Edition mode:
 *   - Compile-time CONFIG_GATEWAY_EDITION_OPEN=1, or
 *   - Runtime ESP32-S3 EFUSE_BLK_KEY5 (BLK9) != 0 (one-way 32-byte "WXUL"
 *     unlock marker committed by the signed unlock-aware bootloader).
 *
 * Returns false on stock/locked WXM gateways (EFUSE_BLK_KEY5 all zero) and on
 * non-ESP32-S3 targets unless CONFIG_GATEWAY_EDITION_OPEN is set, failing closed
 * to WXM mode if eFuse readback ever fails.
 */
bool wxm_is_open_edition_mode(void);

#ifdef __cplusplus
}
#endif
