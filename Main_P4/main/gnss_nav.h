#pragma once

#include <stdint.h>

struct GnssFix {
	uint64_t time_us = 0; // local time when the complete message was received
	uint32_t tow_ms = 0;
	int32_t lat = 0, lon = 0, altitude_mm = 0; // degrees x 1e7, MSL mm
	float vn = 0, ve = 0, vd = 0;
	float hacc = 0, vacc = 0, sacc = 0, pdop = 0;
	uint8_t satellites = 0, fix = 0;
	bool valid = false;
};

/* UBX NAV-PVT extractor. Other UBX frames are skipped by length. */
class GnssParser {
public:
	bool feed(uint8_t byte, uint64_t now_us, GnssFix &fix);
private:
	uint8_t state_ = 0, cls_ = 0, id_ = 0, a_ = 0, b_ = 0;
	uint16_t length_ = 0, offset_ = 0;
	uint8_t payload_[92];
};

struct GnssNav {
	GnssFix fix;
	int active = -1;
	uint8_t good_mask = 0;
	bool conflict = false, valid = false;
	uint32_t switches = 0;
	int32_t lat = 0, lon = 0;
	float north = 0, east = 0, vn = 0, ve = 0;
};

/* Separate horizontal KF. One receiver contributes per epoch. */
class GnssSelector {
public:
	GnssNav step(uint8_t mode, uint64_t now_us, const GnssFix (&fix)[2]);
private:
	struct Axis {
		float pos = 0, vel = 0, pp = 0, pv = 0, vv = 0;
		void predict(float dt);
		bool update(float value, float noise, bool velocity);
	};
	GnssNav nav_;
	Axis north_, east_;
	uint64_t fused_us_ = 0, better_since_ = 0;
	uint64_t consumed_[2] = {};
	uint64_t checked_[2] = {};
	uint8_t stable_[2] = {};
	int last_source_ = -1;
	int32_t lat0_ = 0, lon0_ = 0;
	double east_scale_ = 1;
	bool origin_ = false;
};

enum class EstimatePhase { Aligning, Attitude, Navigation, GpsHold, ImuLost };
class EstimateSupervisor {
public:
	EstimatePhase step(bool attitude, bool gps_expected, bool position);
private:
	uint8_t stable_ = 0;
	bool aligned_ = false, had_navigation_ = false;
};
