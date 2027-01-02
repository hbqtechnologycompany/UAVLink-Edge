#include "gnss_nav.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
uint32_t u32(const uint8_t *p)
{
	return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
int32_t i32(const uint8_t *p)
{
	const uint32_t value = u32(p);
	int32_t out;
	memcpy(&out, &value, sizeof(out));
	return out;
}
float sq(float v) { return v*v; }
constexpr uint64_t kTimeout = 1500000;
constexpr double kScale = 0.011131949079; // metres per 1e-7 degree at equator
constexpr double kRadE7 = 1.745329251994e-9;
constexpr int64_t kFullLongitude = 3600000000LL;
int64_t longitude_delta(int64_t v)
{
	if (v > kFullLongitude/2) { v -= kFullLongitude; }
	if (v < -kFullLongitude/2) { v += kFullLongitude; }
	return v;
}

bool fresh(uint64_t time, uint64_t now)
{
	return time && now >= time && now - time <= kTimeout;
}

bool usable(const GnssFix &g, uint64_t now)
{
	return fresh(g.time_us, now) && g.valid && g.satellites >= 6 && g.pdop > 0.f && g.pdop <= 4.f &&
	       g.hacc > 0.f && g.hacc <= 8.f && g.sacc > 0.f && g.sacc <= 2.f;
}

float quality(const GnssFix &g) { return g.hacc + 2.f*g.sacc; }

bool agree(const GnssFix &a, const GnssFix &b)
{
	const double dt = (double(b.time_us) - double(a.time_us))*1e-6;
	const float n = (int64_t(b.lat) - a.lat)*kScale - a.vn*dt;
	const float e = longitude_delta(int64_t(b.lon) - a.lon)*kScale*cos(a.lat*kRadE7) - a.ve*dt;
	return hypotf(n, e) <= std::max(10.f, 3.f*hypotf(a.hacc, b.hacc)) &&
	       hypotf(a.vn-b.vn, a.ve-b.ve) <= std::max(4.f, 3.f*hypotf(a.sacc, b.sacc));
}
} // namespace

bool GnssParser::feed(uint8_t v, uint64_t now, GnssFix &fix)
{
	if (state_ >= 2 && state_ <= 6) { a_ += v; b_ += a_; }
	switch (state_) {
	case 0: state_ = v == 0xb5; break;
	case 1: state_ = v == 0x62 ? 2 : v == 0xb5; a_ = b_ = 0; break;
	case 2: cls_ = v; state_ = 3; break;
	case 3: id_ = v; state_ = 4; break;
	case 4: length_ = v; state_ = 5; break;
	case 5:
		length_ |= uint16_t(v) << 8;
		offset_ = 0;
		state_ = length_ > 1024 ? 0 : length_ ? 6 : 7;
		break;
	case 6:
		if (offset_ < sizeof(payload_)) { payload_[offset_] = v; }
		if (++offset_ == length_) { state_ = 7; }
		break;
	case 7: state_ = v == a_ ? 8 : v == 0xb5; break;
	case 8:
		state_ = 0;
		if (v != b_ || cls_ != 1 || id_ != 7 || length_ != sizeof(payload_)) { break; }
		{
			const auto *p = payload_;
			GnssFix next = {};
			next.time_us = now;
			next.tow_ms = u32(p);
			next.fix = p[20];
			next.satellites = p[23];
			next.lon = i32(p+24);
			next.lat = i32(p+28);
			next.altitude_mm = i32(p+36);
			next.hacc = u32(p+40)*.001f;
			next.vacc = u32(p+44)*.001f;
			next.vn = i32(p+48)*.001f;
			next.ve = i32(p+52)*.001f;
			next.vd = i32(p+56)*.001f;
			next.sacc = u32(p+68)*.001f;
			next.pdop = (p[76] | p[77] << 8)*.01f;
			next.valid = (p[21] & 1) && (next.fix == 3 || next.fix == 4) &&
			             std::abs(double(next.lat)) <= 850000000 && std::abs(double(next.lon)) <= 1800000000 &&
			             std::abs(double(next.altitude_mm)) <= 100000000 &&
			             hypotf(next.vn, next.ve) <= 200.f && fabsf(next.vd) <= 100.f;
			fix = next;
			return true;
		}
	}
	return false;
}

void GnssSelector::Axis::predict(float dt)
{
	const float q = 4.f*dt;
	pos += dt*vel;
	pp += 2.f*dt*pv + dt*dt*(vv + q/3.f);
	pv += dt*(vv + q*.5f);
	vv += q;
}

bool GnssSelector::Axis::update(float value, float noise, bool velocity)
{
	const float residual = value - (velocity ? vel : pos);
	const float p = velocity ? pv : pp, v = velocity ? vv : pv;
	const float s = (velocity ? vv : pp) + sq(noise);
	if (sq(residual) > 25.f*s) { return false; }
	pos += p/s*residual;
	vel += v/s*residual;
	pp = std::max(.001f, pp-p*p/s);
	pv -= p*v/s;
	vv = std::max(.001f, vv-v*v/s);
	return true;
}

GnssNav GnssSelector::step(uint8_t mode, uint64_t now, const GnssFix (&fix)[2])
{
	for (int i = 0; i < 2; ++i) {
		if (mode <= i || !usable(fix[i], now)) { stable_[i] = 0; }
		else if (fix[i].time_us != checked_[i]) {
			checked_[i] = fix[i].time_us;
			stable_[i] = std::min<int>(stable_[i]+1, 3);
		}
	}
	const bool a = stable_[0] == 3, b = stable_[1] == 3;
	nav_.good_mask = a | (b << 1);
	nav_.conflict = a && b && !agree(fix[0], fix[1]);
	int selected = nav_.active;
	if (!nav_.conflict && (a || b)) {
		if (selected < 0 || !(nav_.good_mask & (1 << selected))) {
			selected = a && (!b || quality(fix[0]) <= quality(fix[1])) ? 0 : 1;
			better_since_ = 0;
		} else if (a && b && quality(fix[1-selected]) < .65f*quality(fix[selected])) {
			if (!better_since_) { better_since_ = now; }
			if (now - better_since_ >= 2500000) { selected = 1-selected; better_since_ = 0; }
		} else { better_since_ = 0; }
	} else { selected = -1; better_since_ = 0; }
	nav_.active = selected;
	if (selected >= 0 && last_source_ != selected) {
		nav_.switches += last_source_ >= 0;
		last_source_ = selected;
	}
	nav_.valid = selected >= 0 && nav_.fix.time_us == fused_us_ && fresh(fused_us_, now);
	if (selected < 0) { return nav_; }
	const GnssFix &g = fix[selected];
	if (g.time_us <= fused_us_ || g.time_us == consumed_[selected]) { return nav_; }
	consumed_[selected] = g.time_us;

	if (!origin_) {
		lat0_ = g.lat;
		lon0_ = g.lon;
		east_scale_ = kScale*cos(lat0_*kRadE7);
		origin_ = true;
	}
	const float north = (int64_t(g.lat) - lat0_)*kScale;
	const float east = longitude_delta(int64_t(g.lon) - lon0_)*east_scale_;
	const float pn = std::max(1.f, g.hacc), vn = std::max(.2f, g.sacc);
	if (!fresh(fused_us_, now)) {
		north_ = {north, g.vn, sq(pn), 0.f, sq(vn)};
		east_ = {east, g.ve, sq(pn), 0.f, sq(vn)};
	} else {
		const float dt = (g.time_us - fused_us_)*1e-6f;
		Axis n = north_, e = east_;
		n.predict(dt);
		e.predict(dt);
		if (!n.update(north, pn, false) || !e.update(east, pn, false) ||
		    !n.update(g.vn, vn, true) || !e.update(g.ve, vn, true)) { return nav_; }
		north_ = n;
		east_ = e;
	}
	fused_us_ = g.time_us;
	nav_.fix = g;
	nav_.north = north_.pos; nav_.east = east_.pos; nav_.vn = north_.vel; nav_.ve = east_.vel;
	nav_.lat = std::clamp<int64_t>(lat0_ + llround(north_.pos/kScale), -900000000, 900000000);
	nav_.lon = longitude_delta(lon0_ + llround(east_.pos/east_scale_));
	nav_.valid = true;
	return nav_;
}

EstimatePhase EstimateSupervisor::step(bool attitude, bool gps_expected, bool position)
{
	if (!attitude) {
		stable_ = 0;
		return aligned_ ? EstimatePhase::ImuLost : EstimatePhase::Aligning;
	}
	if (stable_ < 3) { ++stable_; }
	if (stable_ < 3) { return aligned_ ? EstimatePhase::ImuLost : EstimatePhase::Aligning; }
	aligned_ = true;
	if (position) { had_navigation_ = true; return EstimatePhase::Navigation; }
	return gps_expected && had_navigation_ ? EstimatePhase::GpsHold : EstimatePhase::Attitude;
}
