#include "wifi_qos.h"

#include <array>
#include <cassert>
#include <cstdio>

int main()
{
	WifiQosPolicy policy;
	WifiLoad w{true, 5, 20, false, false, 0, 0, false, false};
	auto sample = [&](unsigned seconds) {
		WifiQos q;
		for (unsigned i = 0; i < seconds; ++i) { q = policy.update(w); }
		return q;
	};
	auto q = sample(10);
	assert(q.active && mav_hz(q.rate) == 10 && q.video_percent == 100);
	w.video_busy = true;
	assert(sample(2).rate == MavRate::High);
	q = sample(1);
	assert(mav_hz(q.rate) == 5 && q.video_percent == 75);
	w.video_stalled = true;
	assert(sample(1).rate == MavRate::Medium);
	q = sample(1);
	assert(mav_hz(q.rate) == 2 && q.video_percent == 50);
	w.video_stalled = w.video_busy = false;
	assert(sample(9).rate == MavRate::Low);
	assert(sample(1).rate == MavRate::Medium);
	assert(sample(10).rate == MavRate::High);
	w.mav_fail = 2;
	assert(sample(2).rate == MavRate::Low);
	w.active = false;
	q = sample(1);
	assert(!q.active && q.rate == MavRate::High && q.video_percent == 100);
	w = {true, 0, 220, false, false, 0, 0, false, false};
	assert(sample(15).rate == MavRate::High);
	w.vpn_ms = 315;
	assert(sample(3).rate == MavRate::Medium);
	w.vpn_ms = 500;
	assert(sample(2).rate == MavRate::Low);

	policy = {};
	w = {true, 5, 20, false, false, 0, 0, false, false, true};
	assert(sample(9).rate == MavRate::High);
	q = sample(1);
	assert(mav_hz(q.rate) == 20 && q.video_percent == 100);
	w.video_busy = true;
	assert(sample(1).rate == MavRate::High);
	assert(sample(2).rate == MavRate::Medium);
	w.video_stalled = true;
	assert(sample(2).rate == MavRate::Low);
	w.video_stalled = w.video_busy = false;
	assert(sample(10).rate == MavRate::Medium);
	assert(sample(10).rate == MavRate::High);
	assert(sample(10).rate == MavRate::Fast);
	w.drone = false;
	assert(sample(20).rate == MavRate::High);

	// A slow or missing gateway reply alone cannot outweigh fresh VPN traffic.
	policy = {};
	w = {true, 5, 15, false, false, 0, 0, false, false, true};
	assert(sample(1).rate == MavRate::High);
	w.router_ms = 230;
	assert(sample(9).rate == MavRate::Fast);
	w.router_ms = 0;
	w.router_missed = true;
	assert(sample(12).rate == MavRate::Fast);
	// When the VPN also stops responding, the missed probes lower the rates.
	w.vpn_ms = 0;
	w.vpn_missed = true;
	assert(sample(3).rate == MavRate::Medium);
	w.router_ms = 230;
	assert(sample(2).rate == MavRate::Low);

	for (auto rate : {MavRate::Low, MavRate::Medium, MavRate::High, MavRate::Fast}) {
		std::array<unsigned, 4> count{};
		std::array<int, 4> previous;
		previous.fill(-1);
		for (unsigned tick = 0; tick < 2 * kMavTicksPerSecond; ++tick) {
			const int slot = mav_sensor_slot(rate, tick % kMavTicksPerSecond);
			if (slot < 0) { continue; }
			assert(slot < int(count.size()));
			if (previous[slot] >= 0) {
				assert(tick - previous[slot] == kMavTicksPerSecond / mav_hz(rate));
			}
			previous[slot] = tick;
			++count[slot];
		}
		for (unsigned frames : count) { assert(frames == 2 * mav_hz(rate)); }
	}
	puts("Wi-Fi QoS tiers and per-message MAVLink rates passed");
}
