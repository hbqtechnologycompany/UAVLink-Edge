#pragma once

#include "control_preview.h"

enum class EdgeMode : uint8_t { Idle, Manual, Validate, Mission, Hold, Complete };
enum class EdgeStop : uint8_t { None, Pilot, Estimator, LaneSwitch, Position, Plan, Waypoint, Boundary, Pause, Deadline, Budget };
enum class EdgeCommand : uint8_t { Stop, Manual, Mission, BenchRover, BenchQuad, BenchHex };

constexpr uint32_t kEdgePeriodUs = 20000;
constexpr uint32_t kEdgeBudgetUs = 750;
constexpr uint32_t kEdgeLateUs = 2 * kEdgePeriodUs;

struct EdgeEstimate {
	uint64_t attitude_us, gps_us;
	uint32_t ekf_switches;
	uint8_t healthy_mask;
	int32_t lat, lon;
	float yaw, yaw_rate, height, climb, vn, ve;
	bool tilt_ok, yaw_ok, height_ok, position_ok;
};

enum class EdgeWaypointFrame : uint8_t { Unsupported, Global, Relative };
struct EdgeWaypoint {
	int32_t lat, lon;
	float height, hold_s, radius_m, yaw_deg;
	EdgeWaypointFrame frame;
	bool supported, autocontinue;
};

struct EdgePlanItem {
	uint32_t revision;
	uint16_t count;
	EdgeWaypoint point;
};

struct RoverDemand { float drive, steering; };
struct DroneDemand { float roll, pitch, yaw_rate, climb; };
struct EdgeGoal { float north, east, height, heading, distance; };

struct RoverController {
	RoverDemand manual(const PilotPreview &pilot, const EdgeEstimate &state);
	RoverDemand waypoint(const EdgeGoal &goal, const EdgeEstimate &state);
	RoverDemand last{};
};

struct DroneController {
	DroneDemand manual(const PilotPreview &pilot, const EdgeEstimate &state);
	DroneDemand waypoint(const EdgeGoal &goal, const EdgeEstimate &state);
	DroneDemand last{};
};

/* In-memory setpoints for bench/replay. No actuator bindings. */
struct EdgeOutput {
	VehicleProfile profile;
	EdgeMode mode;
	EdgeStop reason;
	uint16_t index, count;
	RoverDemand rover;
	DroneDemand drone;
};

using EdgePlanRead = EdgePlanItem (*)(uint16_t index);

class EdgeController {
public:
	void command(EdgeCommand command);
	void hold(EdgeStop reason);
	void discard_demands();
	EdgeOutput step(uint64_t now, const PilotPreview &pilot, const EdgeEstimate &state, EdgePlanRead read);
	// Commit progress only for a timely step. A safety stop takes precedence over rollback.
	void finish(const EdgeController &candidate, EdgeStop fault, bool over_budget);
	const EdgeOutput &output() const { return output_; }
	bool uses_position() const { return output_.mode == EdgeMode::Validate || output_.mode == EdgeMode::Mission; }
	bool active() const { return output_.mode == EdgeMode::Manual || uses_position(); }

private:
	void navigate(uint64_t now, const EdgeEstimate &state, EdgePlanRead read);
	EdgeOutput output_{};
	RoverController rover_{};
	DroneController drone_{};
	bool profile_known_ = false, anchor_set_ = false;
	uint32_t revision_ = 0, switches_ = 0;
	int32_t origin_lat_ = 0, origin_lon_ = 0;
	float east_scale_ = 0, origin_height_ = 0;
	uint64_t arrival_us_ = 0;
};

const char *edge_mode_name(EdgeMode mode);
const char *edge_stop_name(EdgeStop reason);
