#include "wifi_qos.h"

#include <algorithm>

WifiQos WifiQosPolicy::update(const WifiLoad &w)
{
	if (!w.active) {
		*this = {};
		return {};
	}

	if (w.router_ms && (!router_base_ || w.router_ms < router_base_)) { router_base_ = w.router_ms; }
	if (w.vpn_ms && (!vpn_base_ || w.vpn_ms < vpn_base_)) { vpn_base_ = w.vpn_ms; }
	const bool vpn_delayed = w.vpn_ms >= std::max<uint32_t>(160, vpn_base_ + 75);
	// A fresh VPN reply already traversed the gateway. Treat a slow local
	// ICMP reply as congestion only without that evidence or with flow pressure.
	const bool use_router = !w.vpn_ms || vpn_delayed || w.vpn_missed || w.mav_fail || w.mav_slow ||
	                        (w.video_busy && w.video_stalled);
	const bool delayed = vpn_delayed ||
	                     (use_router && w.router_ms >= std::max<uint32_t>(45, router_base_ + 30));
	const bool very_delayed = w.vpn_ms >= std::max<uint32_t>(300, vpn_base_ + 180) ||
	                          (use_router && w.router_ms >= std::max<uint32_t>(110, router_base_ + 80));
	const bool probe_missed = w.vpn_missed || (use_router && w.router_missed);
	const bool severe = very_delayed || w.mav_fail >= 2 || w.mav_slow >= 4 ||
	                    (w.video_stalled && (delayed || probe_missed || w.video_busy));
	const bool pressure = severe || delayed || probe_missed || w.mav_fail || w.mav_slow || w.video_busy;
	severe_ = severe ? std::min(severe_ + 1, 2u) : 0;
	busy_ = pressure ? std::min(busy_ + 1, 3u) : 0;
	quiet_ = pressure ? 0 : std::min(quiet_ + 1, 10u);

	if (severe_ >= 2) {
		rate_ = MavRate::Low;
	} else if (rate_ == MavRate::Fast && (pressure || !w.drone)) {
		rate_ = MavRate::High;
		quiet_ = 0;
	} else if (busy_ >= 3 && rate_ == MavRate::High) {
		rate_ = MavRate::Medium;
	} else if (quiet_ >= 10 && (rate_ == MavRate::Low || rate_ == MavRate::Medium)) {
		rate_ = rate_ == MavRate::Low ? MavRate::Medium : MavRate::High;
		quiet_ = 0;
	} else if (quiet_ >= 10 && rate_ == MavRate::High && w.drone) {
		rate_ = MavRate::Fast;
		quiet_ = 0;
	}
	return {true, rate_, rate_ == MavRate::Low ? 50u : rate_ == MavRate::Medium ? 75u : 100u};
}
