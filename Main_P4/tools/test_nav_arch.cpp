#include "cloud_fsm.h"
#include "gnss_nav.h"

#include <array>
#include <cassert>
#include <cstdio>

namespace
{
void cloud_policy()
{
	using A = CloudFsm::Action;
	using P = CloudFsm::Phase;
	CloudFsm fsm;
	CloudFsm::Input in{};
	in.now_ms = 1000;
	in.configured = in.enabled = in.registered = true;
	in.probe_age_ms = UINT32_MAX;
	assert(fsm.step(in) == A::Idle && fsm.phase() == P::Link);
	in.route = true;
	assert(fsm.step(in) == A::Idle && fsm.phase() == P::Clock);
	in.clock = true;
	assert(fsm.step(in) == A::Authenticate);
	fsm.retry(in.now_ms, 25);
	assert(fsm.step(in) == A::Idle && fsm.retry_seconds(in.now_ms) == 3);
	in.now_ms += 2025;
	assert(fsm.step(in) == A::Authenticate);
	fsm.authenticated(in.now_ms);
	in.session = true;
	assert(fsm.step(in) == A::Idle && fsm.phase() == P::Tunnel);
	in.peer = true;
	assert(fsm.step(in) == A::Idle && fsm.phase() == P::Online);
	in.probe_age_ms = 20;
	in.probe_rtt_ms = 400;
	for (int i = 0; i < 3; ++i) { in.now_ms += 500; fsm.step(in); }
	assert(fsm.phase() == P::Degraded);
	in.probe_rtt_ms = 40;
	for (int i = 0; i < 3; ++i) { in.now_ms += 500; fsm.step(in); }
	assert(fsm.phase() == P::Online);
	in.refresh_due = true;
	assert(fsm.step(in) == A::Refresh);
	in.refresh_due = false;
	in.probe_age_ms = 31000;
	assert(fsm.step(in) == A::Close);
	in.probe_age_ms = UINT32_MAX;
	in.peer = false;
	in.now_ms += 25000;
	assert(fsm.step(in) == A::Close);
	in.peer = true;
	in.route_changed = true;
	assert(fsm.step(in) == A::Close);
	in.route_changed = in.session = false;
	in.registered = false;
	assert(fsm.step(in) == A::Idle && fsm.phase() == P::Registration);
	in.register_requested = true;
	assert(fsm.step(in) == A::Register);
}

void serial_replay()
{
	std::array<uint8_t, 100> packet{0xb5, 0x62, 1, 7, 92};
	const auto set = [&](int offset, uint32_t v) {
		for (int i = 0; i < 4; ++i) { packet[6+offset+i] = v >> (i*8); }
	};
	set(0, 84901);
	packet[6+20] = 3; packet[6+21] = 1; packet[6+23] = 12;
	set(24, 1067020300);
	set(28, 107800250);
	set(36, 21550);
	set(40, 1300);
	set(44, 2000);
	set(48, 1000);
	set(52, -1200);
	set(68, 300);
	packet[6+76] = 151;
	uint8_t a = 0, b = 0;
	for (unsigned i = 2; i < 98; ++i) { a += packet[i]; b += a; }
	packet[98] = a;
	packet[99] = b;
	GnssParser parser;
	GnssFix g;
	packet[99] ^= 1;
	for (const auto v : packet) { assert(!parser.feed(v, 1000, g)); }
	packet[99] ^= 1;
	for (unsigned i = 0; i < packet.size(); ++i) {
		assert(parser.feed(packet[i], 2000, g) == (i == packet.size()-1));
	}
	assert(g.valid && g.vn > .99f && g.ve < -1.19f && g.lon == 1067020300 && g.tow_ms == 84901);
}

void receivers_and_recovery()
{
	GnssSelector nav;
	GnssSelector disabled;
	GnssFix gps[2] = {};
	uint64_t now = 1000000;
	for (auto &g : gps) {
		g.valid = true; g.fix = 3; g.satellites = 12;
		g.lat = 107800250; g.lon = 1067020300;
		g.hacc = 1.f; g.sacc = .3f; g.pdop = 1.4f;
	}
	for (int i = 0; i < 3; ++i) {
		now += 200000;
		gps[0].time_us = gps[1].time_us = now;
		assert(!disabled.step(0, now, gps).valid);
		assert(nav.step(1, now, gps).valid == (i == 2));
	}
	auto result = nav.step(2, now, gps);
	assert(result.active == 0 && result.valid);
	for (int i = 0; i < 3; ++i) {
		now += 200000;
		gps[0].time_us = gps[1].time_us = now;
		result = nav.step(2, now, gps);
	}
	assert(result.good_mask == 3 && result.active == 0);
	gps[1].lon += 30000;
	gps[1].time_us = ++now;
	result = nav.step(2, now, gps);
	assert(result.conflict && !result.valid);
	gps[1].lon = gps[0].lon;
	gps[0].valid = false;
	gps[1].time_us = now += 200000;
	result = nav.step(2, now, gps);
	assert(result.active == 1 && result.valid && result.switches == 1);
	assert(!nav.step(2, now + 1700000, gps).valid);

	EstimateSupervisor supervisor;
	assert(supervisor.step(false, false, false) == EstimatePhase::Aligning);
	assert(supervisor.step(true, true, true) == EstimatePhase::Aligning);
	assert(supervisor.step(true, true, true) == EstimatePhase::Aligning);
	assert(supervisor.step(true, true, true) == EstimatePhase::Navigation);
	assert(supervisor.step(true, true, false) == EstimatePhase::GpsHold);
	assert(supervisor.step(false, true, false) == EstimatePhase::ImuLost);
}
} // namespace

int main()
{
	cloud_policy();
	serial_replay();
	receivers_and_recovery();
	std::puts("Cloud retry/refresh/recovery, UBX framing, and 0/1/2 GPS with disagreement and failover passed.");
}
