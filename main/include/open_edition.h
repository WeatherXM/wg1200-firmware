#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Runtime mode helper for the WG1200 1-app-firmware / 2-bootloaders / 2-runtime-modes
 * architecture.
 *
 * wxm_is_unlocked_efuse(): hardware unlock state only. True when ESP32-S3
 * EFUSE_BLK_KEY5 (BLK9) != 0 (one-way 32-byte "WXUL" unlock marker committed
 * by the signed unlock-aware bootloader). Cached after the first read. Returns
 * false on stock/locked gateways, on non-ESP32-S3 targets, and fails closed to
 * false if eFuse readback ever fails.
 *
 * wxm_is_open_edition_mode(): true when running in Open Edition mode by
 * build or hardware:
 *   - Compile-time CONFIG_GATEWAY_EDITION_OPEN=1, or
 *   - wxm_is_unlocked_efuse().
 *
 * Neither helper knows about the ThingsBoard-declared (locked) Open Edition;
 * use Settings::is_open_edition() for the full runtime answer.
 */
bool wxm_is_unlocked_efuse(void);
bool wxm_is_open_edition_mode(void);

#ifdef __cplusplus
}
#endif
