#include "edge_control.h"
#include "edge_replay.h"
#include "edge_safety.h"

#include <cassert>
#include <cmath>
#include <cstdio>

namespace
{
EdgePlanItem plan{7, 1, {105000500, 1067000000, 2.f, 0.f, 1.f, NAN, EdgeWaypointFrame::Relative, true, true}};
unsigned reads = 0;
EdgePlanItem read(uint16_t) { ++reads; return plan; }

struct Fixture {
	EdgeController controller;
	PilotPreview pilot{VehicleProfile::Rover, 800, 300, 1000, 400, 0, 0, true};
	EdgeEstimate state{0, 0, 4, 3, 105000000, 1067000000, 0, 0, 12, 0, 0, 0, true, true, true, true};
	uint64_t now = 1000000;
	EdgeOutput tick(bool ekf_fresh = true, bool gps_fresh = true)
	{
		now += kEdgePeriodUs;
		if (ekf_fresh) { state.attitude_us = now; }
		if (gps_fresh) { state.gps_us = now; }
		return controller.step(now, pilot, state, read);
	}
};

void test_controllers()
{
	Fixture f;
	f.state.position_ok = false;
	f.controller.command(EdgeCommand::Manual);
	auto o = f.tick();
	assert(o.mode == EdgeMode::Manual && o.rover.drive > 0 && o.rover.drive <= 0.02f && o.drone.roll == 0);
	for (int i = 0; i < 50; ++i) { o = f.tick(); }
	assert(o.rover.drive <= 0.45f && o.rover.steering <= 0.65f);
	f.pilot.fresh = false;
	o = f.tick();
	assert(o.mode == EdgeMode::Hold && o.reason == EdgeStop::Pilot && o.rover.drive == 0);
	f.pilot.fresh = true;
	assert(f.tick().mode == EdgeMode::Hold);
	f.pilot.profile = VehicleProfile::Hex;
	assert(f.tick().mode == EdgeMode::Idle);
	f.controller.command(EdgeCommand::Manual);
	o = f.tick();
	assert(o.mode == EdgeMode::Manual && o.drone.pitch < 0 && o.drone.roll > 0 && o.rover.drive == 0);
	f.state.height_ok = false;
	assert(f.tick().drone.climb == 0);
	f.now += 40000;
	o = f.tick(false);
	assert(o.mode == EdgeMode::Hold && o.reason == EdgeStop::Estimator && o.drone.pitch == 0);
}

void test_mission()
{
	Fixture f;
	f.pilot.fresh = false;
	f.controller.command(EdgeCommand::Mission);
	const auto count_before = reads;
	auto o = f.tick();
	assert(o.mode == EdgeMode::Mission && o.rover.drive == 0 && reads == count_before + 1);
	assert(f.tick().rover.drive > 0 && reads == count_before + 2);
	f.state.lat = plan.point.lat;
	assert(f.tick().mode == EdgeMode::Complete);

	f.pilot.profile = VehicleProfile::Quad;
	f.state.lat = 105000000;
	f.tick();
	f.controller.command(EdgeCommand::Mission);
	assert(f.tick().mode == EdgeMode::Mission);
	assert(f.tick().drone.climb > 0);
	++plan.revision;
	o = f.tick();
	assert(o.mode == EdgeMode::Hold && o.reason == EdgeStop::Plan && o.drone.climb == 0);
	f.controller.command(EdgeCommand::Mission);
	plan.point.supported = false;
	o = f.tick();
	assert(o.mode == EdgeMode::Hold && o.reason == EdgeStop::Waypoint);
	plan.point.supported = true;
	f.controller.command(EdgeCommand::Mission);
	assert(f.tick().mode == EdgeMode::Mission);
	++f.state.ekf_switches;
	assert(f.tick().reason == EdgeStop::LaneSwitch);
	f.controller.command(EdgeCommand::Mission);
	assert(f.tick().mode == EdgeMode::Mission);
	f.now += 1500000;
	assert(f.tick(true, false).reason == EdgeStop::Position);
	f.controller.command(EdgeCommand::Mission);
	plan.point.lat += 10000;
	assert(f.tick().reason == EdgeStop::Boundary);
	plan.point.lat -= 10000;

	f.pilot.profile = VehicleProfile::Rover;
	f.tick();
	plan.point.hold_s = 1.f;
	plan.point.autocontinue = false;
	f.controller.command(EdgeCommand::Mission);
	assert(f.tick().mode == EdgeMode::Mission);
	f.state.lat = plan.point.lat;
	assert(f.tick().mode == EdgeMode::Mission);
	f.now += 1000000;
	assert(f.tick().reason == EdgeStop::Pause);
}

void test_supervisors()
{
	EdgeBudget budget;
	assert(budget.record(90, 20000) == EdgeStop::None);
	assert(budget.record(kEdgeBudgetUs + 1, 20000) == EdgeStop::None);
	assert(budget.record(90, 20000) == EdgeStop::None && budget.over_streak == 0);
	assert(budget.record(kEdgeBudgetUs + 1, 20000) == EdgeStop::None);
	assert(budget.record(kEdgeBudgetUs + 1, 20000) == EdgeStop::None);
	assert(budget.record(kEdgeBudgetUs + 1, 20000) == EdgeStop::Budget);
	assert(budget.record(90, 40000) == EdgeStop::Deadline);
	assert(budget.over_budget == 4 && budget.missed == 1 && budget.maximum_us == kEdgeBudgetUs + 1);
	assert(budget.max_gap_us == 40000);
	assert(budget.record(kEdgePeriodUs, 20000) == EdgeStop::Deadline);

	EdgeIoInterlock io;
	const auto a = EdgeIoPath::A, b = EdgeIoPath::B;
	assert(!io.request(a, 100, true));
	io.receive(a, {1, true, false}, 100);
	io.receive(b, {9, true, false}, 100);
	assert(!io.request(a, 100, false));
	assert(io.request(a, 100, true) && io.tick(500, true));
	assert(!io.request(b, 500, true) && io.owner() == a);
	io.receive(a, {2, true, false}, 50000);
	io.receive(b, {9, true, false}, 50000); // Replay must not extend the lease.
	assert(!io.tick(60200, true));
	io.receive(b, {10, true, false}, 60200);
	assert(!io.tick(60200, true));
	assert(io.request(b, 60200, true) && io.tick(60200, true) && io.owner() == b);
	io.receive(a, {3, true, true}, 60201);
	assert(!io.tick(60201, true));
	io.reconnect(a);
	io.receive(a, {1, true, false}, 60202);
	assert(io.request(b, 60202, true));
	assert(!io.tick(60203, false) && !io.tick(60204, true));
}

void test_deadline_rollback()
{
	Fixture f;
	const auto initial = plan;
	plan.point.hold_s = 0;
	plan.point.autocontinue = true;
	f.controller.command(EdgeCommand::Mission);
	auto attempt = [&](EdgeStop fault, bool over) {
		auto candidate = f.controller;
		f.now += kEdgePeriodUs;
		f.state.attitude_us = f.state.gps_us = f.now;
		candidate.step(f.now, f.pilot, f.state, read);
		f.controller.finish(candidate, fault, over);
		return f.controller.output();
	};
	assert(attempt(EdgeStop::None, true).mode == EdgeMode::Validate);
	assert(f.controller.output().profile == VehicleProfile::Rover);
	auto changed = f.controller;
	auto other = f.pilot;
	other.profile = VehicleProfile::Hex;
	assert(changed.step(f.now, other, f.state, read).mode == EdgeMode::Idle);
	assert(attempt(EdgeStop::None, false).mode == EdgeMode::Mission);
	assert(attempt(EdgeStop::None, false).rover.drive > 0);
	f.state.lat = plan.point.lat;
	auto dropped = attempt(EdgeStop::None, true);
	assert(dropped.mode == EdgeMode::Mission && dropped.index == 0 && dropped.rover.drive == 0);
	assert(attempt(EdgeStop::Deadline, false).reason == EdgeStop::Deadline);
	f.controller.command(EdgeCommand::Mission);
	f.state.position_ok = false;
	assert(attempt(EdgeStop::None, true).reason == EdgeStop::Position);
	f.controller.command(EdgeCommand::Manual);
	f.state.tilt_ok = false;
	const auto late = attempt(EdgeStop::Deadline, true);
	assert(late.mode == EdgeMode::Hold && late.reason == EdgeStop::Deadline);
	assert(late.rover.drive == 0.f);
	f.controller.command(EdgeCommand::Manual);
	assert(attempt(EdgeStop::None, false).reason == EdgeStop::Estimator);
	plan = initial;
}

void test_replay()
{
	EdgeController controller;
	EdgeReplay bench;
	PilotPreview pilot{};
	EdgeEstimate state{};
	assert(bench.start(EdgeCommand::BenchHex, 1000));
	controller.command(EdgeCommand::Manual);
	for (unsigned i = 0; i < 600; ++i) {
		const uint64_t now = 1000 + i * kEdgePeriodUs;
		assert(!bench.expired(now));
		bench.inputs(now, controller, pilot, state);
		const auto result = controller.step(now, pilot, state, EdgeReplay::waypoint);
		assert(result.profile == VehicleProfile::Hex);
		assert(result.mode == (i < 100 ? EdgeMode::Manual : EdgeMode::Mission));
		assert(bench.check_io(now, result.mode));
	}
	assert(bench.expired(12001000) && bench.frames() == 600);
	bench.stop();
	assert(!bench.active());
	assert(!bench.start(EdgeCommand::Mission, 12002000) && bench.frames() == 0);
}
} // namespace

int main()
{
	test_controllers();
	test_mission();
	test_supervisors();
	test_deadline_rollback();
	test_replay();
	puts("Edge controllers, mission, software budget and redundant I/O interlock passed");
}
