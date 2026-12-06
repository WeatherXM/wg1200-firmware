#ifndef PUBLIC_API_H
#define PUBLIC_API_H

#include "const.h"
#include "struct.h"
#include "math.h"

namespace PublicApi
{

/** Response callback */
typedef void (*DevSearchCb) (const char* dev_id, const char* cell_index);

struct Rewards
{
	float total_rewards = NAN;
	float latest_total_reward = NAN;
	uint32_t ts = 0;
};

enum class PolReason
{
	NONE = 0,
	NO_LOCATION_DATA,
	LOCATION_NOT_VERIFIED,
	/** Gateway is unlocked (UNLOCKED_OPEN_EDITION): location cannot be verified */
	UNLOCKED_OPEN_EDITION,
	/** Any other non-empty reason this firmware does not know: never "verified" */
	UNKNOWN
};

struct DevInfo
{
	PolReason pol_reason = PolReason::NONE;
	uint8_t qod_score = 0;
	char address[PUB_API_ADDRESS_CHAR_SIZE] = {0};
};

void req_rewards_data();
void req_dev_info_data();
bool get_cached_address(char* out, size_t out_len);
bool get_cached_cell_index(char* out, size_t out_len);

void init();

}

#endif