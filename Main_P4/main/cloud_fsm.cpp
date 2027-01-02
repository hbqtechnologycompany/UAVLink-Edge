#include "cloud_fsm.h"

#include <algorithm>

CloudFsm::Action CloudFsm::step(const Input &in)
{
	if (!in.enabled && !in.register_requested) { phase_ = Phase::Disabled; }
	else if (!in.configured) { phase_ = Phase::Config; }
	else if (!in.route || in.route_changed) { phase_ = Phase::Link; }
	else if (!in.clock) { phase_ = Phase::Clock; }
	else if (in.now_ms < retry_at_) { phase_ = Phase::Retry; }
	else if (in.register_requested || !in.registered) {
		phase_ = Phase::Registration;
		if (in.register_requested) { return Action::Register; }
	} else if (!in.session) {
		phase_ = Phase::Auth;
		return Action::Authenticate;
	} else {
		if (in.peer) { peer_at_ = in.now_ms; }
		const bool sampled = in.probe_age_ms != UINT32_MAX;
		if (in.now_ms - peer_at_ >= 25000 || (sampled && in.probe_age_ms >= 30000)) {
			return Action::Close;
		}
		const bool poor = !in.peer || (sampled && (in.probe_age_ms > 5000 || in.probe_rtt_ms >= 350));
		poor_ticks_ = poor ? std::min<int>(poor_ticks_ + 1, 3) : 0;
		good_ticks_ = poor ? 0 : std::min<int>(good_ticks_ + 1, 3);
		if (phase_ == Phase::Tunnel) {
			// Initial handshake is reported separately until there is a peer.
			if (in.peer) { phase_ = poor ? Phase::Degraded : Phase::Online; }
		} else if (poor_ticks_ >= 3) { phase_ = Phase::Degraded; }
		else if (good_ticks_ >= 3) { phase_ = Phase::Online; }
		if (phase_ == Phase::Online && !poor) {
			if (!good_since_) { good_since_ = in.now_ms; }
			if (in.now_ms - good_since_ >= 15000) { failures_ = 0; }
		} else { good_since_ = 0; }
		return in.refresh_due ? Action::Refresh : Action::Idle;
	}
	return in.session ? Action::Close : Action::Idle;
}

void CloudFsm::authenticated(uint64_t now_ms)
{
	phase_ = Phase::Tunnel;
	peer_at_ = now_ms;
	retry_at_ = good_since_ = 0;
	poor_ticks_ = good_ticks_ = 0;
}

void CloudFsm::retry(uint64_t now_ms, uint32_t jitter_ms)
{
	const uint32_t backoff = std::min<uint32_t>(60000, 2000u << std::min<uint32_t>(failures_, 5));
	retry_at_ = now_ms + backoff + jitter_ms;
	++failures_;
	phase_ = Phase::Retry;
}

void CloudFsm::reset() { *this = {}; }

uint32_t CloudFsm::retry_seconds(uint64_t now_ms) const
{
	return now_ms < retry_at_ ? (retry_at_ - now_ms + 999)/1000 : 0;
}
