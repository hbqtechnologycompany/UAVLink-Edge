#include "edge_control.h"

#include <algorithm>
#include <cmath>

namespace
{
DroneDemand limited(const DroneDemand &prev, float roll, float pitch, float yaw_rate, float climb)
{
	const auto limit = [](float previous, float value, float max, float step) {
		return std::clamp(std::clamp(value, -max, max), previous - step, previous + step);
	};
	return {limit(prev.roll, roll, 0.25f, 0.018f), limit(prev.pitch, pitch, 0.25f, 0.018f),
	        limit(prev.yaw_rate, yaw_rate, 0.75f, 0.06f), limit(prev.climb, climb, 0.60f, 0.05f)};
}
} // namespace

DroneDemand DroneController::manual(const PilotPreview &pilot, const EdgeEstimate &state)
{
	const float climb = state.height_ok ? 0.0012f * (pilot.z - 500) : 0.f;
	last = limited(last, 0.00025f * pilot.y, -0.00025f * pilot.x, 0.00075f * pilot.yaw, climb);
	if (!state.height_ok) { last.climb = 0; }
	return last;
}

DroneDemand DroneController::waypoint(const EdgeGoal &goal, const EdgeEstimate &state)
{
	const float gain = 0.55f / std::max(1.f, 0.55f * goal.distance);
	const float north = gain * goal.north - state.vn, east = gain * goal.east - state.ve;
	const float c = std::cos(state.yaw), s = std::sin(state.yaw);
	const float yaw_error = std::remainder(goal.heading - state.yaw, 6.2831853f);
	last = limited(last, 0.18f * (c * east - s * north), -0.18f * (c * north + s * east),
	               0.85f * yaw_error - 0.12f * state.yaw_rate, 0.6f * goal.height - 0.24f * state.climb);
	return last;
}
