#include "edge_replay.h"

#include <cmath>

bool EdgeReplay::start(EdgeCommand request, uint64_t now)
{
	stop();
	if (request != EdgeCommand::Stop) { frames_ = 0; }
	switch (request) {
	case EdgeCommand::BenchRover: profile_ = VehicleProfile::Rover; break;
	case EdgeCommand::BenchQuad: profile_ = VehicleProfile::Quad; break;
	case EdgeCommand::BenchHex: profile_ = VehicleProfile::Hex; break;
	default: return false;
	}
	started_ = now;
	active_ = true;
	mission_ = false;
	io_ = {};
	return true;
}

void EdgeReplay::stop()
{
	io_.stop();
	active_ = false;
}

void EdgeReplay::inputs(uint64_t now, EdgeController &controller, PilotPreview &pilot, EdgeEstimate &state)
{
	if (!mission_ && now - started_ >= 2000000 && controller.output().mode == EdgeMode::Manual) {
		mission_ = true;
		controller.command(EdgeCommand::Mission);
	}
	pilot = {profile_, 350, 200, 650, 140, 0, 0, !mission_};
	state = {now, now, 0, 3, 105000000, 1067000000, 0.15f, 0.03f, 0.f, 0.f, 0.25f, 0.05f,
	         true, true, true, true};
}

EdgePlanItem EdgeReplay::waypoint(uint16_t)
{
	return {1, 1, {105000600, 1067000300, 2.f, 0.f, 1.f, NAN, EdgeWaypointFrame::Relative, true, true}};
}

bool EdgeReplay::check_io(uint64_t now, EdgeMode mode)
{
	const EdgeIoReport report{++frames_, true, false};
	io_.receive(EdgeIoPath::A, report, now);
	io_.receive(EdgeIoPath::B, report, now);
	const bool eligible = mode == EdgeMode::Manual || mode == EdgeMode::Mission;
	if (frames_ == 1) { io_.request(EdgeIoPath::A, now, eligible); }
	return io_.tick(now, eligible);
}
