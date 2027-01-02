#pragma once

#include <stdint.h>

enum class MavRate : uint8_t { Low, Medium, High, Fast };

constexpr unsigned mav_hz(MavRate rate)
{
	switch (rate) {
	case MavRate::Low: return 2;
	case MavRate::Medium: return 5;
	case MavRate::Fast: return 20;
	default: return 10;
	}
}

constexpr unsigned kMavTickMs = 10;
constexpr unsigned kMavTicksPerSecond = 1000 / kMavTickMs;

/* Distribute ATTITUDE, quaternion, IMU and altitude over four distinct ticks. */
constexpr int mav_sensor_slot(MavRate rate, uint32_t tick)
{
	const unsigned slot = tick % (kMavTicksPerSecond / mav_hz(rate));
	if (rate == MavRate::Fast) { return slot < 4 ? int(slot) : -1; }
	return slot < 8 && slot % 2 == 0 ? int(slot / 2) : -1;
}

struct WifiQos {
	bool active = false;
	MavRate rate = MavRate::High;
	unsigned video_percent = 100;
};

struct WifiLoad {
	bool active;
	uint32_t router_ms, vpn_ms;
	bool router_missed, vpn_missed;
	uint32_t mav_fail, mav_slow;
	bool video_busy, video_stalled;
	bool drone = false;
};

/* Called once per second. Worsen quickly, recover one level at a time. */
class WifiQosPolicy {
public:
	WifiQos update(const WifiLoad &load);
private:
	MavRate rate_ = MavRate::High;
	uint32_t router_base_ = 0, vpn_base_ = 0;
	unsigned busy_ = 0, severe_ = 0, quiet_ = 0;
};
