#include "video_adapt.h"

#include <algorithm>

VideoProfile VideoAdapt::update(VideoProfile p, int cap, int max_fps, VideoMode mode, bool can_scale, const VideoWindow &w)
{
	max_fps = std::clamp(max_fps, kVideoMinFps, kVideoMaxFps);
	const auto ceiling = [&](bool small) { return small ? std::min(cap, 650) : cap; };
	if (mode != VideoMode::Auto) {
		slow_ = good_ = 0;
		hd_was_small_ = false;
		hd_trial_age_ = kHdTrialWindows;
		hd_quiet_needed_ = kHdQuietWindows;
		p.small = can_scale && mode == VideoMode::Small;
		p.kbps = ceiling(p.small);
		p.fps = max_fps;
		return p;
	}
	if (!can_scale) { p.small = false; }
	if (hd_ && can_scale) {
		// Account for profiles that the encoder actually applied. Repeated
		// short HD trials should not interrupt a healthy 800x600 stream.
		if (p.small != hd_was_small_) {
			if (!p.small) { hd_trial_age_ = 0; }
			else if (hd_trial_age_ < kHdTrialWindows) {
				hd_quiet_needed_ = std::min(hd_quiet_needed_ * 2, kHdQuietMax);
			}
			hd_was_small_ = p.small;
		}
		if (!p.small && hd_trial_age_ < kHdTrialWindows && ++hd_trial_age_ == kHdTrialWindows) {
			hd_quiet_needed_ = kHdQuietWindows;
		}
	}
	p.kbps = std::clamp(p.kbps, 100, ceiling(p.small));
	p.fps = std::clamp(p.fps, kVideoMinFps, max_fps);
	// Reconnect downtime breaks recovery, but consecutive send failures may span sessions.
	if (!w.streaming && !w.tx_errors && !w.encode_errors) { good_ = 0; return p; }

	const bool falling = w.stream_fps < p.fps - 2.5f;
	const bool tx_behind = w.streaming && falling && w.encoded_fps >= w.stream_fps + 2.5f;
	const bool network = w.tx_errors || w.skipped >= 3 || w.send_ms >= 700.f/p.fps || tx_behind;
	const bool compute = w.encode_errors || (!network && falling && w.encoded_fps < p.fps - 2.5f);
	const bool bad = compute || (network && (falling || w.skipped >= 3 || w.tx_errors));
	const bool good = !network && !compute && w.stream_fps >= p.fps - 1.5f &&
	                  w.capture_fps >= std::min(max_fps, p.fps + 5) - 1.5f;
	slow_ = bad ? slow_ + 1 : 0;
	good_ = good ? good_ + 1 : 0;
	if (slow_ >= 2) {
		slow_ = 0;
		const int floor = std::min(cap, p.small ? 175 : hd_ && can_scale ? 550 : 400);
		const bool hd_below_goal = hd_ && network && (w.stream_fps < 22.f || w.tx_errors) && p.kbps <= 750;
		if (can_scale && !p.small && (compute || p.kbps <= floor || hd_below_goal)) {
			p.small = true;
			p.kbps = std::min(p.kbps, ceiling(true));
		} else if (network && p.kbps > floor) {
			p.kbps = std::max(floor, (p.kbps*3/4)/25*25);
		} else if (falling || w.tx_errors || w.encode_errors) {
			p.fps = std::max(kVideoMinFps, p.fps - 5);
		}
	} else if (good_ >= 6 && p.fps < max_fps) {
		p.fps = std::min(max_fps, p.fps + 5);
		good_ = 0;
	} else if (hd_ && p.small && p.kbps >= std::min(cap, 550)) {
		if (good_ >= hd_quiet_needed_) {
			p.small = false;
			good_ = 0;
		}
	} else if (good_ >= 6 && p.kbps < ceiling(p.small)) {
		p.kbps = std::min(ceiling(p.small), p.kbps + std::max(50, (p.kbps/10)/25*25));
		good_ = 0;
	} else if (good_ >= 12 && p.small) {
		p.small = false; // keep the current bitrate on the first native window
		good_ = 0;
	}
	return p;
}
