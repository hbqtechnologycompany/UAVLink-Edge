#include "ekf_lite.h"

#include <cassert>
#include <cmath>
#include <cstdio>

namespace
{
constexpr float kG = 9.80665f, kDt = .005f, kPi = 3.141592653589793f;
constexpr uint64_t kStep = 5000;

struct Bench {
	EkfLite ekf;
	uint64_t now = 1000000;
	unsigned samples = 0;
	float roll = -.65f, pitch = .2f, yaw = 2.8f;
	float z = 0.f, vz = 0.f;
	bool noisy = false;

	float noise(float amplitude, unsigned phase) const
	{
		return noisy ? amplitude*sinf((samples + phase)*1.79f) : 0.f;
	}

	void sample(float yaw_rate = 0.f, float down_acceleration = 0.f,
	            bool aids = true, bool clipped = false, float roll_rate = 0.f, float pitch_rate = 0.f)
	{
		now += kStep;
		roll += roll_rate*kDt;
		pitch += pitch_rate*kDt;
		yaw += yaw_rate*kDt;
		z += kDt*(vz + .5f*kDt*down_acceleration);
		vz += kDt*down_acceleration;
		const float sr = sinf(roll), cr = cosf(roll), sp = sinf(pitch), cp = cosf(pitch);
		const float sy = sinf(yaw), cy = cosf(yaw);
		const float down[3] = {-sp, cp*sr, cp*cr};
		const float north[3] = {cy*cp, cy*sp*sr - sy*cr, cy*sp*cr + sy*sr};
		const float rate[3] = {roll_rate + down[0]*yaw_rate, pitch_rate*cr + down[1]*yaw_rate,
		                       -pitch_rate*sr + down[2]*yaw_rate};

		SensorMsg imu = {};
		imu.type = SensorType::Imu;
		imu.time_us = now;
		imu.dt = kDt;
		imu.at_rest = roll_rate == 0.f && pitch_rate == 0.f && yaw_rate == 0.f &&
		              down_acceleration == 0.f && vz == 0.f;
		for (int i = 0; i < 3; ++i) {
			imu.v[i] = (rate[i] + noise(.003f, 3*i)
			            + (noisy ? .007f*(i - 1) : 0.f))*kDt;
			imu.dvel[i] = (down[i]*(down_acceleration - kG + (noisy ? .18f : 0.f))
			               + noise(.08f, 2*i))*kDt;
			imu.clip[i] = clipped;
		}
		ekf.predict(imu);
		if (aids && samples % 4 == 0) {
			SensorMsg mag = {};
			mag.type = SensorType::Mag;
			mag.time_us = now - 2000; // async observation up to one IMU period earlier
			for (int i = 0; i < 3; ++i) { mag.v[i] = .38f*north[i] + .2f*down[i] + noise(.004f, i); }
			ekf.fuse_mag(mag);
		}
		if (aids && samples % 8 == 0) { ekf.fuse_baro(now - 1000, z + noise(.25f, 1)); }
		++samples;
	}

	float heading_error() const
	{
		float angles[3], down[3];
		ekf.attitude(angles, down);
		assert(fabsf(angles[0] - roll) < .025f);
		assert(fabsf(angles[1] - pitch) < .025f);
		return fabsf(remainderf(angles[2] - yaw, 2.f*kPi));
	}
};

void bench_dynamics()
{
	Bench b;
	for (int i = 0; i < 240; ++i) { b.sample(); }
	assert(b.ekf.healthy(b.now) && b.ekf.using_mag(b.now) && b.ekf.using_baro(b.now));
	assert(b.heading_error() < .015f);
	for (int i = 0; i < 400; ++i) { b.sample(.5f, -1.f, true, false, .3f, -.2f); }
	for (int i = 0; i < 400; ++i) { b.sample(.5f, 1.f, true, false, -.3f, .2f); }
	const auto &out = b.ekf.output();
	const float z_error = fabsf(out.down - b.z), speed_error = fabsf(out.down_speed - b.vz);
	assert(b.heading_error() < .025f);
	assert(z_error < .12f && speed_error < .1f);
	std::printf("Dynamic pitch/roll/yaw, z and vz: heading %.3f deg, z %.3f m, vz %.3f m/s error\n",
	            b.heading_error()*180.f/kPi, z_error, speed_error);

	const float before = out.down;
	b.sample(0.f, 0.f, false, true);
	SensorMsg spike = {};
	spike.time_us = b.now;
	spike.v[0] = 1.5f;
	b.ekf.fuse_mag(spike);
	b.ekf.fuse_baro(b.now, 100.f);
	assert(b.ekf.score(b.now) > 1.f);
	assert(fabsf(out.down - before) < .02f && b.heading_error() < .025f);
	b.ekf.fuse_baro(b.now - 40000, -100.f);
	assert(fabsf(out.down - before) < .02f);

	for (int i = 0; i < 110; ++i) { b.sample(0.f, 0.f, false); }
	assert(b.ekf.healthy(b.now) && !b.ekf.using_mag(b.now) && !b.ekf.using_baro(b.now));
	assert(!b.ekf.healthy(b.now + EkfLite::imu_timeout_us + 1));
	b.now += EkfLite::imu_timeout_us + 1;
	b.sample();
	assert(!b.ekf.healthy(b.now));
	for (int i = 0; i < 100; ++i) { b.sample(); }
	assert(b.ekf.healthy(b.now) && b.ekf.using_mag(b.now) && b.ekf.using_baro(b.now));
	assert(fabsf(out.down - b.z) < .03f);
	std::puts("Rejected magnetic/pressure spikes and stale observation. Detected IMU loss and realigned.");
}

void bench_without_mag()
{
	Bench b;
	EkfLite::Config config;
	config.mag_enabled = false;
	b.ekf.reset(config);
	for (int i = 0; i < 240; ++i) { b.sample(); }
	assert(b.ekf.healthy(b.now) && !b.ekf.using_mag(b.now) && b.ekf.using_baro(b.now));
	float angles[3], down[3];
	b.ekf.attitude(angles, down);
	assert(fabsf(angles[0] - b.roll) < .025f && fabsf(angles[1] - b.pitch) < .025f);
	assert(fabsf(angles[2]) < .025f);
	std::puts("Tilt and barometric height work with magnetometer fusion disabled.");
}

void bench_with_bias()
{
	Bench b;
	b.noisy = true;
	for (int i = 0; i < 8000; ++i) { b.sample(); }
	const auto &out = b.ekf.output();
	std::printf("Bias estimates: gyro %.4f %.4f %.4f rad/s, vertical accel %.3f m/s², down %.3f m, heading error %.3f deg\n",
	            out.gyro_bias[0], out.gyro_bias[1], out.gyro_bias[2], out.down_accel_bias,
	            out.down, b.heading_error()*180.f/kPi);
	std::fflush(stdout);
	assert(b.heading_error() < .025f && fabsf(out.down_accel_bias - .18f) < .05f);
	assert(fabsf(out.gyro_bias[0] + .007f) < .002f && fabsf(out.gyro_bias[2] - .007f) < .002f);
	assert(fabsf(out.down) < .15f && fabsf(out.down_speed) < .06f);
	for (int i = 0; i < 400; ++i) { b.sample(.4f, 1.f); }
	for (int i = 0; i < 400; ++i) { b.sample(.4f, -1.f); }
	assert(b.heading_error() < .03f && fabsf(out.down - b.z) < .2f);
	std::printf("With gyro/accelerometer bias and asynchronous noisy aiding: heading %.3f deg, z %.3f m error\n",
	            b.heading_error()*180.f/kPi, fabsf(out.down - b.z));
}
} // namespace

int main()
{
	bench_dynamics();
	bench_without_mag();
	bench_with_bias();
}
