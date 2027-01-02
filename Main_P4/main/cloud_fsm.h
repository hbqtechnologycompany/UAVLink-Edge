#pragma once

#include <stdint.h>

/* Policy only. The cloud task owns every socket and executes the requests. */
class CloudFsm {
public:
	enum class Phase { Disabled, Config, Link, Clock, Registration, Retry, Auth, Tunnel, Online, Degraded };
	enum class Action { Idle, Close, Register, Authenticate, Refresh };
	struct Input {
		uint64_t now_ms;
		bool enabled, configured, registered, register_requested;
		bool route, clock, route_changed, session, refresh_due, peer;
		uint32_t probe_age_ms; // UINT32_MAX if this tunnel has not answered a probe
		uint32_t probe_rtt_ms;
	};

	Action step(const Input &in);
	void authenticated(uint64_t now_ms);
	void retry(uint64_t now_ms, uint32_t jitter_ms);
	void reset();
	Phase phase() const { return phase_; }
	uint32_t failures() const { return failures_; }
	uint32_t retry_seconds(uint64_t now_ms) const;

private:
	Phase phase_ = Phase::Disabled;
	uint64_t retry_at_ = 0, peer_at_ = 0, good_since_ = 0;
	uint32_t failures_ = 0;
	uint8_t poor_ticks_ = 0, good_ticks_ = 0;
};
