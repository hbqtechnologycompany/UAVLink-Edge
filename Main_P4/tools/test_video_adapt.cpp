#include "video_adapt.h"

#include <cassert>
#include <cstdio>

int main()
{
	VideoAdapt policy;
	const VideoWindow good{40, 30, 30, 3, 0, 0, 0, true};
	const VideoWindow congestion{38, 20, 17, 39, 14, 0, 0, true};
	const VideoWindow no_viewer{42, 0, 0, 0, 0, 0, 0, false};
	const VideoWindow overload{19, 18, 18, 3, 0, 0, 2, true};
	const VideoWindow timed_out{41, 0, 0, 220, 8, 1, 0, false};
	const auto sample = [&](VideoProfile p, VideoWindow w) {
		return policy.update(p, 1000, 30, VideoMode::Auto, true, w);
	};

	VideoProfile p{1000, false};
	for (int i = 0; i < 16; ++i) { p = sample(p, no_viewer); }
	assert(!p.small && p.kbps == 1000);
	p = sample(p, congestion);
	assert(!p.small && p.kbps == 1000);
	p = sample(p, congestion);
	assert(!p.small && p.kbps == 750);
	for (int i = 0; i < 6; ++i) { p = sample(p, congestion); }
	assert(p.small && p.kbps == 400);
	assert(p.fps == 30);
	for (int i = 0; i < 20; ++i) { p = sample(p, timed_out); }
	assert(p.small && p.kbps == 175 && p.fps == 10);
	for (int i = 0; i < 175; ++i) { p = sample(p, good); }
	assert(!p.small && p.kbps == 1000 && p.fps == 30);
	p = sample(sample(p, overload), overload);
	assert(p.small && p.kbps == 650);
	p = policy.update(p, 300, 30, VideoMode::Native, true, congestion);
	assert(!p.small && p.kbps == 300);
	p = policy.update(p, 300, 30, VideoMode::Small, false, congestion);
	assert(!p.small && p.kbps == 300);
	p = sample({1000, false}, timed_out);
	assert(p.kbps == 1000);
	p = sample(p, no_viewer);
	p = sample(p, timed_out);
	assert(p.kbps == 750 && p.fps == 30);
	VideoAdapt hd(true);
	const auto hd_sample = [&](VideoProfile current, VideoWindow window) {
		return hd.update(current, 1000, 30, VideoMode::Auto, true, window);
	};
	p = {1000, false, 30};
	p = hd_sample(hd_sample(p, congestion), congestion);
	assert(!p.small && p.kbps == 750 && p.fps == 30);
	p = hd_sample(hd_sample(p, congestion), congestion);
	assert(p.small && p.kbps == 650 && p.fps == 30);
	for (int i = 0; i < 11; ++i) { p = hd_sample(p, good); }
	assert(p.small);
	p = hd_sample(p, no_viewer);
	for (int i = 0; i < 12; ++i) { p = hd_sample(p, good); }
	assert(!p.small && p.kbps == 650 && p.fps == 30);
	// Encoder keeps up while transport falls behind. Reduce bitrate first,
	// even if no queue skips or socket errors were visible in the window.
	const VideoWindow slow_send{45, 30, 19, 4, 0, 0, 0, true};
	p = {1000, false, 30};
	p = hd_sample(p, slow_send);
	assert(!p.small && p.kbps == 1000);
	p = hd_sample(p, slow_send);
	assert(!p.small && p.kbps == 750 && p.fps == 30);
	// Do not treat an initial GOP or a new session as steady state.
	VideoWindow reconnecting = slow_send;
	reconnecting.streaming = false;
	p = hd_sample(hd_sample(p, reconnecting), reconnecting);
	assert(!p.small && p.kbps == 750);

	// Repeated short-lived HD probes should keep the stable profile longer.
	VideoAdapt flapping_hd(true);
	const auto tick = [&](VideoProfile current, const VideoWindow &window) {
		return flapping_hd.update(current, 1000, 30, VideoMode::Auto, true, window);
	};
	p = {650, true, 30};
	for (int i = 0; i < 12; ++i) { p = tick(p, good); }
	assert(!p.small);
	p = tick(tick(p, congestion), congestion);
	assert(p.small);
	for (int i = 0; i < 23; ++i) {
		p = tick(p, good);
		assert(p.small);
	}
	p = tick(p, good);
	assert(!p.small);
	for (int i = 0; i < 10; ++i) { p = tick(p, good); }
	p = tick(tick(p, congestion), congestion);
	assert(p.small);
	for (int i = 0; i < 12; ++i) { p = tick(p, good); }
	assert(!p.small);
	std::puts("Bitrate-first scaling, congestion/disconnect handling, hysteresis, fallback and manual mode passed.");
}
