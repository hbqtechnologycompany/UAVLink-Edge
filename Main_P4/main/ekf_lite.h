#pragma once

#include "sensor_data.h"

/* Nominal state: body-to-NED quaternion, body gyro bias, down position,
 * down velocity, and down accelerometer bias. The quaternion error is
 * a three-dimensional rotation in body coordinates. */
class EkfLite {
public:
	struct Config {
		float gyro_noise = .015f;
		float accel_noise = .35f;
		float gyro_walk = .001f;
		float accel_walk = .01f;
		float initial_angle = .1f;
		float initial_gyro_bias = .1f;
		float initial_accel_bias = .2f;
		float gravity_noise = 1.f;
		float heading_noise = .3f;
		float mag_gate = 3.f;
		float baro_noise = 2.f;
		float baro_gate = 5.f;
		float declination = 0.f; // radians, east positive
		bool mag_enabled = true;
	};

	struct Output {
		float q[4] = {1.f, 0.f, 0.f, 0.f};
		float gyro_bias[3] = {};
		float down = 0.f, down_speed = 0.f, down_accel_bias = 0.f;
		bool tilt_ok = false;
	};

	static constexpr uint64_t imu_timeout_us = 100000;

	void reset(const Config &config);
	bool predict(const SensorMsg &imu);
	void fuse_mag(const SensorMsg &mag);
	void fuse_baro(uint64_t time_us, float down);
	bool healthy(uint64_t now) const;
	bool using_mag(uint64_t now) const;
	bool using_baro(uint64_t now) const;
	float score(uint64_t now) const;
	const Output &output() const { return state_; }
	void attitude(float euler[3], float down_body[3]) const;

private:
	static constexpr int n = 9;
	using Covariance = float[n][n];

	void reset_state();
	void gravity(const float force[3], float norm);
	void predict_covariance(const float rotation[3], const float force[3],
	                        const float down_body[3], float dt, bool clipped);
	void inject(const float correction[n]);
	bool update(const float h[n], float residual, float variance, float gate, float &ratio);

	Config cfg_;
	Output state_;
	Covariance p_ = {};
	uint64_t last_imu_ = 0;
	uint64_t last_mag_ = 0, last_baro_ = 0;
	uint64_t accepted_mag_ = 0, accepted_baro_ = 0;
	uint64_t last_gravity_ = 0;
	float init_force_[3] = {};
	float init_dt_ = 0.f;
	float gyro_speed_ = 0.f;
	float field_strength_ = 0.f;
	float mag_ratio_ = 0.f, baro_ratio_ = 0.f;
};
