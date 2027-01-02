#include "edge_control.h"

#include <algorithm>
#include <cmath>

namespace
{
float slew(float from, float to, float delta)
{
	return std::clamp(to, from - delta, from + delta);
}
} // namespace

RoverDemand RoverController::manual(const PilotPreview &pilot, const EdgeEstimate &state)
{
	const float steering = std::clamp(0.00065f * pilot.yaw - 0.10f * state.yaw_rate, -0.65f, 0.65f);
	last = {slew(last.drive, std::clamp(0.00045f * pilot.z, -0.45f, 0.45f), 0.02f),
	        slew(last.steering, steering, 0.05f)};
	return last;
}

RoverDemand RoverController::waypoint(const EdgeGoal &goal, const EdgeEstimate &state)
{
	const float error = std::remainder(goal.heading - state.yaw, 6.2831853f);
	const float steer = std::clamp(0.9f * error - 0.12f * state.yaw_rate, -0.65f, 0.65f);
	const float forward_speed = std::cos(state.yaw) * state.vn + std::sin(state.yaw) * state.ve;
	const float target = std::min(goal.distance * 0.4f, 0.9f) * std::max(0.f, std::cos(error));
	const float drive = std::clamp(0.6f * target - 0.24f * forward_speed, 0.f, 0.38f);
	last = {slew(last.drive, drive, 0.02f), slew(last.steering, steer, 0.05f)};
	return last;
}
