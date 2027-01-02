#include "edge_control.h"
#include "edge_safety.h"

#include <algorithm>
#include <cmath>

namespace
{
constexpr float kDegToRad = 0.01745329252f;
constexpr float kNorthPerE7 = 0.011131949f;
constexpr float kMaxRadius = 100.f;

int64_t longitude_delta(int32_t point, int32_t origin)
{
	const int64_t delta = int64_t(point) - origin;
	if (delta > 1800000000LL) { return delta - 3600000000LL; }
	if (delta < -1800000000LL) { return delta + 3600000000LL; }
	return delta;
}

bool valid_waypoint(const EdgeWaypoint &p, bool rover)
{
	return p.supported && p.frame != EdgeWaypointFrame::Unsupported &&
	       (rover || (p.frame == EdgeWaypointFrame::Relative && p.height >= 0.f && p.height <= 30.f)) &&
	       p.lat >= -850000000 && p.lat <= 850000000 && p.lon >= -1800000000 && p.lon <= 1800000000 &&
	       (std::isnan(p.hold_s) || (p.hold_s >= 0.f && p.hold_s <= 60.f)) &&
	       (std::isnan(p.radius_m) || (p.radius_m >= 0.f && p.radius_m <= 10.f)) &&
	       (std::isnan(p.yaw_deg) || (p.yaw_deg >= -360.f && p.yaw_deg <= 360.f));
}
} // namespace

void EdgeController::discard_demands()
{
	rover_ = {};
	drone_ = {};
	output_.rover = {};
	output_.drone = {};
}

void EdgeController::command(EdgeCommand command)
{
	discard_demands();
	anchor_set_ = false;
	arrival_us_ = 0;
	output_.index = output_.count = 0;
	output_.reason = EdgeStop::None;
	output_.mode = command == EdgeCommand::Manual ? EdgeMode::Manual :
	               command == EdgeCommand::Mission ? EdgeMode::Validate : EdgeMode::Idle;
}

void EdgeController::hold(EdgeStop reason)
{
	if (active()) {
		output_.mode = EdgeMode::Hold;
		output_.reason = reason;
		discard_demands();
	}
}

EdgeOutput EdgeController::step(uint64_t now, const PilotPreview &pilot, const EdgeEstimate &state, EdgePlanRead read)
{
	if (profile_known_ && pilot.profile != output_.profile) { command(EdgeCommand::Stop); }
	profile_known_ = true;
	output_.profile = pilot.profile;
	if (!active()) { return output_; }
	const auto reason = edge_check_inputs(now, pilot, state, uses_position());
	if (reason != EdgeStop::None) { hold(reason); return output_; }
	if (uses_position()) {
		navigate(now, state, read);
	} else if (pilot.profile == VehicleProfile::Rover) {
		output_.rover = rover_.manual(pilot, state);
	} else {
		output_.drone = drone_.manual(pilot, state);
	}
	return output_;
}

void EdgeController::finish(const EdgeController &candidate, EdgeStop fault, bool over_budget)
{
	// Bind even a rejected first sample to its profile. A later profile change must stop this run.
	if (!profile_known_) {
		output_.profile = candidate.output_.profile;
		profile_known_ = candidate.profile_known_;
	}
	// A missed deadline can itself age out the captured inputs. Report that
	// timing failure, while an explicit stop still takes the controller to Idle.
	if (fault == EdgeStop::Deadline && candidate.output_.mode != EdgeMode::Idle) {
		hold(fault);
	} else if (candidate.output_.mode == EdgeMode::Hold || candidate.output_.mode == EdgeMode::Idle) {
		*this = candidate;
	} else if (fault != EdgeStop::None) {
		hold(fault);
	} else if (over_budget) {
		discard_demands();
		arrival_us_ = 0;
	} else {
		*this = candidate;
	}
}

void EdgeController::navigate(uint64_t now, const EdgeEstimate &state, EdgePlanRead read)
{
	const auto item = read(output_.index);
	const auto &wp = item.point;
	const bool rover = output_.profile == VehicleProfile::Rover;
	if (!anchor_set_) {
		if (!item.count) { hold(EdgeStop::Plan); return; }
		anchor_set_ = true;
		output_.count = item.count;
		revision_ = item.revision;
		switches_ = state.ekf_switches;
		origin_lat_ = state.lat;
		origin_lon_ = state.lon;
		origin_height_ = rover ? 0.f : state.height;
		east_scale_ = kNorthPerE7 * std::cos(float(origin_lat_) * 1e-7f * kDegToRad);
	}
	if (state.ekf_switches != switches_) { hold(EdgeStop::LaneSwitch); return; }
	if (item.revision != revision_ || item.count != output_.count) { hold(EdgeStop::Plan); return; }

	if (output_.mode == EdgeMode::Validate && !valid_waypoint(wp, rover)) {
		hold(EdgeStop::Waypoint);
		return;
	}
	const float point_n = (int64_t(wp.lat) - origin_lat_) * kNorthPerE7;
	const float point_e = longitude_delta(wp.lon, origin_lon_) * east_scale_;
	if (output_.mode == EdgeMode::Validate) {
		if (point_n * point_n + point_e * point_e > kMaxRadius * kMaxRadius) { hold(EdgeStop::Boundary); return; }
		if (++output_.index == output_.count) {
			output_.index = 0;
			output_.mode = EdgeMode::Mission;
		}
		return;
	}

	const float n = (state.lat - origin_lat_) * kNorthPerE7;
	const float e = longitude_delta(state.lon, origin_lon_) * east_scale_;
	const float height = rover ? 0.f : state.height - origin_height_;
	if (n * n + e * e > kMaxRadius * kMaxRadius || height < -2.f || height > 32.f) {
		hold(EdgeStop::Boundary);
		return;
	}
	EdgeGoal goal{point_n - n, point_e - e, rover ? 0.f : wp.height - height, state.yaw, 0.f};
	goal.distance = std::sqrt(goal.north * goal.north + goal.east * goal.east);
	const float radius = wp.radius_m > 0.f ? std::max(1.f, wp.radius_m) : 2.f;
	bool yaw_reached = true;
	if (!rover && std::isfinite(wp.yaw_deg) && goal.distance <= radius) {
		goal.heading = wp.yaw_deg * kDegToRad;
		yaw_reached = std::abs(std::remainder(goal.heading - state.yaw, 6.2831853f)) <= 0.25f;
	} else if (goal.distance > radius) {
		goal.heading = std::atan2(goal.east, goal.north);
	}
	if (goal.distance <= radius && std::abs(goal.height) <= 1.f && yaw_reached) {
		discard_demands();
		if (!arrival_us_) { arrival_us_ = now; }
		const auto hold_us = wp.hold_s > 0.f ? uint64_t(wp.hold_s * 1e6f) : 0;
		if (now - arrival_us_ < hold_us) { return; }
		if (!wp.autocontinue) { hold(EdgeStop::Pause); return; }
		arrival_us_ = 0;
		if (++output_.index == output_.count) { output_.mode = EdgeMode::Complete; }
		return;
	}
	arrival_us_ = 0;
	if (rover) {
		output_.rover = rover_.waypoint(goal, state);
	} else {
		output_.drone = drone_.waypoint(goal, state);
	}
}

const char *edge_mode_name(EdgeMode mode)
{
	constexpr const char *names[] = {"idle", "manual", "validating", "mission", "hold", "complete"};
	return names[static_cast<unsigned>(mode)];
}

const char *edge_stop_name(EdgeStop reason)
{
	constexpr const char *names[] = {"none", "pilot-expired", "ekf", "ekf-switch", "gnss", "plan", "waypoint",
	                                 "boundary", "pause", "deadline", "budget"};
	return names[static_cast<unsigned>(reason)];
}
