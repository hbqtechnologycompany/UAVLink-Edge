#include "edge_safety.h"

#include <algorithm>
#include <cmath>

namespace
{
bool fresh(uint64_t now, uint64_t sample, uint64_t max_age)
{
	return sample && now >= sample && now - sample <= max_age;
}
} // namespace

EdgeStop edge_check_inputs(uint64_t now, const PilotPreview &pilot, const EdgeEstimate &state, bool autonomous)
{
	if (!state.tilt_ok || !state.healthy_mask || !fresh(now, state.attitude_us, kEdgePeriodUs) ||
	    !std::isfinite(state.yaw_rate)) { return EdgeStop::Estimator; }
	if (!autonomous) { return pilot.fresh ? EdgeStop::None : EdgeStop::Pilot; }
	if (!state.yaw_ok || !std::isfinite(state.yaw)) { return EdgeStop::Estimator; }
	if (pilot.profile != VehicleProfile::Rover &&
	    (!state.height_ok || !std::isfinite(state.height) || !std::isfinite(state.climb))) { return EdgeStop::Estimator; }
	if (!state.position_ok || !fresh(now, state.gps_us, 1500000) ||
	    state.lat < -850000000 || state.lat > 850000000 || state.lon < -1800000000 || state.lon > 1800000000 ||
	    !std::isfinite(state.vn) || !std::isfinite(state.ve)) { return EdgeStop::Position; }
	return EdgeStop::None;
}

EdgeStop EdgeBudget::record(uint32_t work_us, uint64_t gap_us)
{
	++samples;
	total_us += work_us;
	maximum_us = std::max(maximum_us, work_us);
	max_gap_us = std::max(max_gap_us, uint32_t(std::min<uint64_t>(gap_us, UINT32_MAX)));
	const bool over = work_us > kEdgeBudgetUs;
	const bool late = gap_us >= kEdgeLateUs || work_us >= kEdgePeriodUs;
	over_budget += over;
	missed += late;
	over_streak = over ? std::min(3u, over_streak + 1) : 0;
	if (late) { return EdgeStop::Deadline; }
	return over_streak == 3 ? EdgeStop::Budget : EdgeStop::None;
}

void EdgeIoInterlock::receive(EdgeIoPath from, const EdgeIoReport &report, uint64_t now)
{
	auto &link = links_[static_cast<unsigned>(from)];
	const uint32_t advance = report.seq - link.seq;
	if (link.known && (!advance || advance >= 0x80000000u)) {
		// An inhibit always takes priority, but replayed releases cannot renew the lease.
		if (report.inhibit || !report.ready) { link.inhibit = true; stop(); }
		return;
	}
	if (link.known && !fresh(now, link.seen, kLeaseUs)) { stop(); }
	link = {now, report.seq, true, report.ready, report.inhibit};
	if (report.inhibit || !report.ready) { stop(); }
}

bool EdgeIoInterlock::healthy(uint64_t now) const
{
	for (const auto &link : links_) {
		if (!link.known || !link.ready || link.inhibit || !fresh(now, link.seen, kLeaseUs)) { return false; }
	}
	return true;
}

void EdgeIoInterlock::reconnect(EdgeIoPath path)
{
	stop();
	links_[static_cast<unsigned>(path)] = {};
}

bool EdgeIoInterlock::request(EdgeIoPath output, uint64_t now, bool software_permit)
{
	if (enabled_ || !software_permit || !healthy(now)) { return false; }
	owner_ = output;
	enabled_ = true;
	return true;
}

bool EdgeIoInterlock::tick(uint64_t now, bool software_permit)
{
	if (!software_permit || !healthy(now)) { stop(); }
	return enabled_;
}
