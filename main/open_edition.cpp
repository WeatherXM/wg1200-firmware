#include "open_edition.h"

#include <atomic>
#include <stddef.h>
#include <stdint.h>

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#if defined(CONFIG_IDF_TARGET_ESP32S3)
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_err.h"
#endif
#endif

namespace {

// -1 = uninitialized, 0 = locked (KEY5 all zero / unreadable), 1 = unlocked (KEY5 != 0)
static std::atomic<int8_t> s_cached_unlocked_efuse{-1};

static bool detect_unlocked_efuse()
{
#if defined(ESP_PLATFORM) && defined(CONFIG_IDF_TARGET_ESP32S3)
	uint32_t key5[8] = {0};
	if (esp_efuse_read_block(EFUSE_BLK_KEY5, key5, 0, sizeof(key5) * 8) != ESP_OK) {
		return false; // Fail closed to locked on unexpected read error
	}
	for (size_t i = 0; i < 8; ++i) {
		if (key5[i] != 0) {
			return true;
		}
	}
	return false;
#else
	return false;
#endif
}

} // namespace

extern "C" bool wxm_is_unlocked_efuse(void)
{
	int8_t cached = s_cached_unlocked_efuse.load(std::memory_order_relaxed);
	if (cached >= 0) {
		return cached != 0;
	}
	const bool unlocked = detect_unlocked_efuse();
	s_cached_unlocked_efuse.store(unlocked ? 1 : 0, std::memory_order_relaxed);
	return unlocked;
}

extern "C" bool wxm_is_open_edition_mode(void)
{
#if defined(CONFIG_GATEWAY_EDITION_OPEN)
	return true;
#else
	return wxm_is_unlocked_efuse();
#endif
}
