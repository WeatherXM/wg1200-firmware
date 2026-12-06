#ifndef AUTO_FALLBACK_H
#define AUTO_FALLBACK_H

#include <stdint.h>

namespace AutoFallback
{

constexpr uint32_t DEFAULT_PHASE_DURATION_MS        = 5u * 60u * 1000u;   // 5 min (Local, Cloud, WS1001)
constexpr uint32_t DEFAULT_WS1300_SWEEP_DURATION_MS = 16u * 60u * 1000u;  // 16 min (8 channels * 2 min)
constexpr uint32_t DEFAULT_WS1300_CHANNEL_DWELL_MS  = 2u * 60u * 1000u;   // 2 min per WS1300 channel
constexpr uint32_t DEFAULT_COOLDOWN_DURATION_MS     = 30u * 60u * 1000u;  // 30 min cooldown (~1h cycle)

enum class Phase
{
	PHASE_LOCAL_NVS = 0,     // Phase 1: Local NVS station
	PHASE_CLOUD_NVS = 1,     // Phase 2: Cloud NVS station (if different)
	PHASE_WS1001_SCAN = 2,   // Phase 3: Dedicated WS1001 scan on Base (868.0 MHz)
	PHASE_WS1300_SWEEP = 3,  // Phase 4: Dedicated WS1300 sweep (CH0-CH7, 2 min per channel)
	PHASE_COOLDOWN = 4,      // Phase 5: 30-minute cooldown parked on primary target
	PHASE_LATCHED = 5,       // Station latched and active
	PHASE_MANUAL = 6         // Manual override from Web UI / monitor-only OFF mode
};

enum class Action
{
	NONE = 0,
	LATCHED,
	SWITCH_LOCAL,
	SWITCH_CLOUD,
	SWITCH_WS1001_SCAN,
	SWITCH_WS1300_SWEEP,
	SWITCH_IDLE_SCAN
};

struct Config
{
	uint32_t phase_duration_ms        = DEFAULT_PHASE_DURATION_MS;
	uint32_t ws1300_sweep_duration_ms = DEFAULT_WS1300_SWEEP_DURATION_MS;
	uint32_t cooldown_duration_ms     = DEFAULT_COOLDOWN_DURATION_MS;
	bool enable_phase3_ws1001         = true;
};

struct State
{
	Phase phase             = Phase::PHASE_LOCAL_NVS;
	uint64_t phase_start_ms = 0;
	bool tried_local        = false;
	bool tried_cloud        = false;
	bool manual_override    = false;
};

struct Inputs
{
	uint64_t now_ms              = 0;
	bool pair_mode_off           = false;
	bool is_paired               = false;
	bool station_active          = false;
	bool station_inactive        = false;
	bool active_source_is_cloud  = false;
	bool has_local               = false;
	bool has_cloud               = false;
	bool profiles_distinct       = false;
	bool prefer_cloud            = false;
};

inline const char* phase_name(Phase phase)
{
	switch (phase)
	{
		case Phase::PHASE_LOCAL_NVS:    return "local";
		case Phase::PHASE_CLOUD_NVS:    return "cloud";
		case Phase::PHASE_WS1001_SCAN:  return "ws1001_scan";
		case Phase::PHASE_WS1300_SWEEP: return "ws1300_sweep";
		case Phase::PHASE_COOLDOWN:     return "cooldown";
		case Phase::PHASE_LATCHED:      return "latched";
		case Phase::PHASE_MANUAL:       return "manual";
		default:                        return "unknown";
	}
}

inline uint32_t seconds_remaining(const State &st, uint64_t now_ms, const Config &cfg = Config{})
{
	if (st.phase == Phase::PHASE_LATCHED || st.phase == Phase::PHASE_MANUAL)
	{
		return 0;
	}
	uint32_t duration_ms = cfg.phase_duration_ms;
	if (st.phase == Phase::PHASE_WS1300_SWEEP)
	{
		duration_ms = cfg.ws1300_sweep_duration_ms;
	}
	else if (st.phase == Phase::PHASE_COOLDOWN)
	{
		duration_ms = cfg.cooldown_duration_ms;
	}
	uint64_t elapsed_ms = (now_ms >= st.phase_start_ms) ? (now_ms - st.phase_start_ms) : 0;
	if (elapsed_ms >= duration_ms)
	{
		return 0;
	}
	return static_cast<uint32_t>((duration_ms - elapsed_ms) / 1000u);
}

inline Action enter_desperate_scan(State &st, uint64_t now_ms, const Config &cfg)
{
	st.phase_start_ms = now_ms;
	st.tried_local = true;
	st.tried_cloud = true;
	if (cfg.enable_phase3_ws1001)
	{
		st.phase = Phase::PHASE_WS1001_SCAN;
		return Action::SWITCH_WS1001_SCAN;
	}
	st.phase = Phase::PHASE_WS1300_SWEEP;
	return Action::SWITCH_WS1300_SWEEP;
}

inline Action start_cycle(State &st, uint64_t now_ms, bool pair_mode_off,
                          bool has_local, bool has_cloud, bool prefer_cloud,
                          const Config &cfg = Config{})
{
	st.phase_start_ms = now_ms;
	st.tried_local = false;
	st.tried_cloud = false;
	st.manual_override = false;

	if (pair_mode_off)
	{
		st.phase = Phase::PHASE_MANUAL;
		st.manual_override = true;
		return Action::NONE;
	}

	if (prefer_cloud && has_cloud)
	{
		st.phase = Phase::PHASE_CLOUD_NVS;
		st.tried_cloud = true;
		return Action::SWITCH_CLOUD;
	}
	if (has_local)
	{
		st.phase = Phase::PHASE_LOCAL_NVS;
		st.tried_local = true;
		return Action::SWITCH_LOCAL;
	}
	if (has_cloud)
	{
		st.phase = Phase::PHASE_CLOUD_NVS;
		st.tried_cloud = true;
		return Action::SWITCH_CLOUD;
	}
	return enter_desperate_scan(st, now_ms, cfg);
}

inline void set_phase(State &st, Phase phase, uint64_t now_ms)
{
	st.phase = phase;
	st.phase_start_ms = now_ms;
	if (phase == Phase::PHASE_MANUAL)
	{
		st.manual_override = true;
	}
	else if (phase == Phase::PHASE_LATCHED)
	{
		st.manual_override = false;
		st.tried_local = false;
		st.tried_cloud = false;
	}
	else if (phase == Phase::PHASE_LOCAL_NVS)
	{
		st.manual_override = false;
		st.tried_local = true;
	}
	else if (phase == Phase::PHASE_CLOUD_NVS)
	{
		st.manual_override = false;
		st.tried_cloud = true;
	}
	else
	{
		st.manual_override = false;
	}
}

inline Action tick(State &st, const Inputs &in, const Config &cfg = Config{})
{
	if (st.phase == Phase::PHASE_MANUAL || in.pair_mode_off)
	{
		return Action::NONE;
	}

	if (st.phase == Phase::PHASE_LATCHED)
	{
		if (!in.station_inactive)
		{
			return Action::NONE;
		}

		// Previously latched station has been silent for WS_LOST_TIMEOUT_MS (5 min).
		// Mark the just-lost profile as already attempted so we try the other known
		// profile once (if distinct), then proceed straight into open discovery/latch.
		st.tried_local = false;
		st.tried_cloud = false;
		st.phase_start_ms = in.now_ms;

		if (in.is_paired)
		{
			if (in.active_source_is_cloud)
			{
				st.tried_cloud = true;
			}
			else
			{
				st.tried_local = true;
			}
		}

		if (st.tried_cloud && in.has_local && in.profiles_distinct)
		{
			st.phase = Phase::PHASE_LOCAL_NVS;
			st.tried_local = true;
			return Action::SWITCH_LOCAL;
		}
		if (st.tried_local && in.has_cloud && in.profiles_distinct)
		{
			st.phase = Phase::PHASE_CLOUD_NVS;
			st.tried_cloud = true;
			return Action::SWITCH_CLOUD;
		}
		if (!in.is_paired)
		{
			if (in.prefer_cloud && in.has_cloud)
			{
				st.phase = Phase::PHASE_CLOUD_NVS;
				st.tried_cloud = true;
				return Action::SWITCH_CLOUD;
			}
			if (in.has_local)
			{
				st.phase = Phase::PHASE_LOCAL_NVS;
				st.tried_local = true;
				return Action::SWITCH_LOCAL;
			}
			if (in.has_cloud)
			{
				st.phase = Phase::PHASE_CLOUD_NVS;
				st.tried_cloud = true;
				return Action::SWITCH_CLOUD;
			}
		}

		return enter_desperate_scan(st, in.now_ms, cfg);
	}

	// Only latch when paired AND actively receiving packets from the paired target.
	// Foreign sniffed packets while UNPAIRED must never trigger PHASE_LATCHED.
	if (in.is_paired && in.station_active)
	{
		st.phase = Phase::PHASE_LATCHED;
		st.phase_start_ms = in.now_ms;
		st.tried_local = false;
		st.tried_cloud = false;
		return Action::LATCHED;
	}

	uint64_t elapsed_ms = (in.now_ms >= st.phase_start_ms) ? (in.now_ms - st.phase_start_ms) : 0;

	switch (st.phase)
	{
		case Phase::PHASE_LOCAL_NVS:
		{
			st.tried_local = true;
			if (elapsed_ms >= cfg.phase_duration_ms)
			{
				if (!st.tried_cloud && in.has_cloud && (!in.has_local || in.profiles_distinct))
				{
					st.phase = Phase::PHASE_CLOUD_NVS;
					st.phase_start_ms = in.now_ms;
					st.tried_cloud = true;
					return Action::SWITCH_CLOUD;
				}
				return enter_desperate_scan(st, in.now_ms, cfg);
			}
			break;
		}

		case Phase::PHASE_CLOUD_NVS:
		{
			st.tried_cloud = true;
			if (elapsed_ms >= cfg.phase_duration_ms)
			{
				if (!st.tried_local && in.has_local && (!in.has_cloud || in.profiles_distinct))
				{
					st.phase = Phase::PHASE_LOCAL_NVS;
					st.phase_start_ms = in.now_ms;
					st.tried_local = true;
					return Action::SWITCH_LOCAL;
				}
				return enter_desperate_scan(st, in.now_ms, cfg);
			}
			break;
		}

		case Phase::PHASE_WS1001_SCAN:
		{
			if (elapsed_ms >= cfg.phase_duration_ms)
			{
				st.phase = Phase::PHASE_WS1300_SWEEP;
				st.phase_start_ms = in.now_ms;
				return Action::SWITCH_WS1300_SWEEP;
			}
			break;
		}

		case Phase::PHASE_WS1300_SWEEP:
		{
			if (elapsed_ms >= cfg.ws1300_sweep_duration_ms)
			{
				st.phase = Phase::PHASE_COOLDOWN;
				st.phase_start_ms = in.now_ms;
				if (in.has_cloud)
				{
					return Action::SWITCH_CLOUD;
				}
				if (in.has_local)
				{
					return Action::SWITCH_LOCAL;
				}
				return Action::SWITCH_IDLE_SCAN;
			}
			break;
		}

		case Phase::PHASE_COOLDOWN:
		{
			if (elapsed_ms >= cfg.cooldown_duration_ms)
			{
				return start_cycle(st, in.now_ms, false,
				                   in.has_local, in.has_cloud, in.prefer_cloud, cfg);
			}
			break;
		}

		default:
			break;
	}

	return Action::NONE;
}

} // namespace AutoFallback

#endif // AUTO_FALLBACK_H
