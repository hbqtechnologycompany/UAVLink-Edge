#pragma once

#include "modules/sensors/Integrator.hpp"

// One independent window per IMU. The trapezoid and coning history may only
// cross consecutive, valid frames from the same FIFO.
class ImuIntegral {
public:
	void restart() { *this = {}; }

	void put(const matrix::Vector3f &gyro, const matrix::Vector3f &accel, float dt)
	{
		// The PX4 integrators use a zero interval to seed the previous value.
		const float interval = primed_ ? dt : 0.f;
		gyro_.put(gyro, interval);
		accel_.put(accel, interval);
		primed_ = true;
	}

	bool take(float sample_dt, matrix::Vector3f &angle, matrix::Vector3f &velocity, uint32_t &dt_us)
	{
		if (gyro_.integral_dt() < 0.005f - sample_dt * 0.5f) { return false; }
		uint32_t accel_us = 0;
		if (gyro_.reset(angle, dt_us) && accel_.reset(velocity, accel_us) && dt_us == accel_us) { return true; }
		restart();
		return false;
	}

private:
	sensors::IntegratorConing gyro_;
	sensors::Integrator accel_;
	bool primed_ = false;
};
