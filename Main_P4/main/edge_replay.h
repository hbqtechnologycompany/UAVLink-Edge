#pragma once

#include "edge_safety.h"

// Captive input and I/O model for the USB bench. Never updates a live profile or plan.
class EdgeReplay {
public:
	bool start(EdgeCommand request, uint64_t now);
	bool active() const { return active_; }
	bool expired(uint64_t now) const { return active_ && now - started_ >= 12000000; }
	void stop();
	void inputs(uint64_t now, EdgeController &controller, PilotPreview &pilot, EdgeEstimate &state);
	bool check_io(uint64_t now, EdgeMode mode);
	uint32_t frames() const { return frames_; }
	static EdgePlanItem waypoint(uint16_t);

private:
	VehicleProfile profile_ = VehicleProfile::Quad;
	uint64_t started_ = 0;
	uint32_t frames_ = 0;
	bool active_ = false, mission_ = false;
	EdgeIoInterlock io_;
};
