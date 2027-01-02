#pragma once

#include <stdint.h>

enum class VideoMode : uint8_t { Auto, Native, Small };
constexpr int kVideoMinFps = 10;
constexpr int kVideoMaxFps = 30;
struct VideoProfile {
	int kbps = 0;
	bool small = false;
	int fps = kVideoMaxFps;
};
struct VideoWindow {
	float capture_fps, encoded_fps, stream_fps, send_ms;
	uint32_t skipped, tx_errors, encode_errors;
	bool streaming;
};

/* Policy runs every two seconds. Changes stay in RAM. */
class VideoAdapt {
public:
	explicit VideoAdapt(bool hd = false) : hd_(hd) {}
	VideoProfile update(VideoProfile current, int cap, int max_fps, VideoMode mode, bool can_scale, const VideoWindow &w);
private:
	static constexpr unsigned kHdTrialWindows = 10;
	static constexpr unsigned kHdQuietWindows = 12;
	static constexpr unsigned kHdQuietMax = 48;
	const bool hd_;
	unsigned slow_ = 0, good_ = 0;
	bool hd_was_small_ = false;
	unsigned hd_trial_age_ = kHdTrialWindows, hd_quiet_needed_ = kHdQuietWindows;
};
