#include "ekf_lite.h"

#include <algorithm>
#include <cmath>

namespace
{
constexpr float kG = 9.80665f;
constexpr float kPi = 3.14159265358979323846f;
constexpr unsigned kAngle = 0, kGyroBias = 3, kDown = 6, kSpeed = 7, kAccelBias = 8;
constexpr uint64_t kAidAgeUs = 20000, kAidTimeoutUs = 500000;

float sq(float x) { return x * x; }
float dot(const float *a, const float *b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }
float length(const float *v) { return sqrtf(dot(v, v)); }
bool finite(const float *v) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); }

void cross(const float *a, const float *b, float *out)
{
	out[0] = a[1]*b[2] - a[2]*b[1];
	out[1] = a[2]*b[0] - a[0]*b[2];
	out[2] = a[0]*b[1] - a[1]*b[0];
}

/* q <- q * exp(rotation/2). Use a series for the small IMU increments. */
void rotate_body(float *q, const float *rotation, float scale = 1.f)
{
	const float h2 = .25f * sq(scale) * dot(rotation, rotation);
	const float h = h2 > .0025f ? sqrtf(h2) : 0.f;
	const float c = h > 0.f ? cosf(h) : 1.f - h2 * (.5f - h2 / 24.f);
	const float s = .5f * scale * (h > 0.f ? sinf(h)/h : 1.f - h2 * (1.f/6.f - h2/120.f));
	const float x = rotation[0]*s, y = rotation[1]*s, z = rotation[2]*s;
	const float w = q[0], a = q[1], b = q[2], d = q[3];
	q[0] = w*c - a*x - b*y - d*z;
	q[1] = a*c + w*x + b*z - d*y;
	q[2] = b*c + w*y + d*x - a*z;
	q[3] = d*c + w*z + a*y - b*x;
	const float inv = 1.f / sqrtf(sq(q[0]) + sq(q[1]) + sq(q[2]) + sq(q[3]));
	for (int i = 0; i < 4; ++i) { q[i] *= inv; }
}

void down_in_body(const float *q, float *down)
{
	const float w = q[0], x = q[1], y = q[2], z = q[3];
	down[0] = 2.f*(x*z - w*y);
	down[1] = 2.f*(y*z + w*x);
	down[2] = 1.f - 2.f*(sq(x) + sq(y));
}

bool recent(uint64_t time, uint64_t now, uint64_t limit)
{
	return time && now >= time && now - time <= limit;
}
} // namespace

void EkfLite::reset(const Config &config)
{
	cfg_ = config;
	reset_state();
}

void EkfLite::reset_state()
{
	state_ = {};
	for (auto &row : p_) { for (float &value : row) { value = 0.f; } }
	for (int i = 0; i < 3; ++i) {
		p_[kAngle+i][kAngle+i] = std::max(sq(cfg_.initial_angle), 1e-6f);
		p_[kGyroBias+i][kGyroBias+i] = std::max(sq(cfg_.initial_gyro_bias), 1e-6f);
		init_force_[i] = 0.f;
	}
	p_[kDown][kDown] = 4.f;
	p_[kSpeed][kSpeed] = 1.f;
	p_[kAccelBias][kAccelBias] = std::max(sq(cfg_.initial_accel_bias), 1e-6f);
	last_imu_ = last_mag_ = last_baro_ = last_gravity_ = accepted_mag_ = accepted_baro_ = 0;
	init_dt_ = gyro_speed_ = field_strength_ = mag_ratio_ = baro_ratio_ = 0.f;
}

bool EkfLite::predict(const SensorMsg &imu)
{
	const float dt = imu.dt;
	if (!(dt >= .0005f && dt <= .025f) || imu.time_us <= last_imu_ ||
	    !finite(imu.v) || !finite(imu.dvel) || dot(imu.v, imu.v) > 1.f) { return false; }
	const float force[3] = {imu.dvel[0]/dt, imu.dvel[1]/dt, imu.dvel[2]/dt};
	const float norm = length(force);
	if (!(norm <= 500.f)) { return false; }
	if (last_imu_ && imu.time_us - last_imu_ > imu_timeout_us) { reset_state(); }
	last_imu_ = imu.time_us;

	const bool clipped = imu.clip[0] || imu.clip[1] || imu.clip[2];
	gyro_speed_ = length(imu.v)/dt;
	float *q = state_.q;

	if (!state_.tilt_ok) {
		if (clipped || fabsf(norm - kG) > .6f || gyro_speed_ > .12f) {
			init_dt_ = 0.f;
			for (float &value : init_force_) { value = 0.f; }
			return false;
		}
		init_dt_ += dt;
		for (int i = 0; i < 3; ++i) { init_force_[i] += imu.dvel[i]; }
		if (init_dt_ < .15f) { return false; }
		const float roll = .5f * atan2f(-init_force_[1], -init_force_[2]);
		const float pitch = .5f * atan2f(init_force_[0], hypotf(init_force_[1], init_force_[2]));
		const float cr = cosf(roll), sr = sinf(roll), cp = cosf(pitch), sp = sinf(pitch);
		q[0] = cr*cp; q[1] = sr*cp; q[2] = cr*sp; q[3] = -sr*sp;
		state_.tilt_ok = true;
		return true;
	}

	float rotation[3];
	for (int i = 0; i < 3; ++i) { rotation[i] = imu.v[i] - state_.gyro_bias[i]*dt; }
	float midpoint[4] = {q[0], q[1], q[2], q[3]};
	rotate_body(midpoint, rotation, .5f);
	float down_body[3];
	down_in_body(midpoint, down_body);
	const float acceleration = clipped ? 0.f : dot(force, down_body) + kG - state_.down_accel_bias;
	if (accepted_baro_) {
		state_.down += dt * (state_.down_speed + .5f * acceleration * dt);
		state_.down_speed += acceleration * dt;
	}
	rotate_body(q, rotation);
	predict_covariance(rotation, force, down_body, dt, clipped);

	if (imu.at_rest && !clipped && fabsf(norm - kG) < .5f && gyro_speed_ < .1f &&
	    imu.time_us - last_gravity_ >= 20000) {
		gravity(force, norm);
		last_gravity_ = imu.time_us;
	}
	return true;
}

void EkfLite::predict_covariance(const float rotation[3], const float force[3],
                                 const float down_body[3], float dt, bool clipped)
{
	float vertical[3] = {};
	if (!clipped) { cross(force, down_body, vertical); }

	/* Apply the sparse transition F to one column. Each row of left is a
	 * column of F P, so transpose it when computing (F P) F^T.
	 * dtheta' = (I - [delta angle]x) dtheta - dt * gyro bias error. */
	const auto transition = [&](const float *in, float *out) {
		float turn[3];
		cross(rotation, in, turn);
		for (int i = 0; i < 3; ++i) {
			out[kAngle+i] = in[kAngle+i] - turn[i] - dt*in[kGyroBias+i];
			out[kGyroBias+i] = in[kGyroBias+i];
		}
		const float acceleration = dot(vertical, in) - (clipped ? 0.f : in[kAccelBias]);
		out[kDown] = in[kDown] + dt * (in[kSpeed] + .5f*dt*acceleration);
		out[kSpeed] = in[kSpeed] + dt*acceleration;
		out[kAccelBias] = in[kAccelBias];
	};
	Covariance left;
	for (int i = 0; i < n; ++i) { transition(p_[i], left[i]); }
	for (int i = 0; i < n; ++i) {
		float row[n], transformed[n];
		for (int j = 0; j < n; ++j) { row[j] = left[j][i]; }
		transition(row, transformed);
		for (int j = i; j < n; ++j) { p_[j][i] = p_[i][j] = transformed[j]; }
	}
	for (int i = 0; i < 3; ++i) {
		p_[kAngle+i][kAngle+i] += sq(cfg_.gyro_noise)*dt;
		p_[kGyroBias+i][kGyroBias+i] += sq(cfg_.gyro_walk)*dt;
	}
	const float accel_variance = sq(clipped ? 10.f : cfg_.accel_noise) * dt;
	p_[kDown][kDown] += accel_variance * sq(dt) / 3.f;
	p_[kSpeed][kDown] = (p_[kDown][kSpeed] += .5f*accel_variance*dt);
	p_[kSpeed][kSpeed] += accel_variance;
	p_[kAccelBias][kAccelBias] += sq(cfg_.accel_walk)*dt;
}

void EkfLite::inject(const float correction[n])
{
	rotate_body(state_.q, correction);
	for (int i = 0; i < 3; ++i) { state_.gyro_bias[i] += correction[kGyroBias+i]; }
	if (accepted_baro_) {
		state_.down += correction[kDown];
		state_.down_speed += correction[kSpeed];
		state_.down_accel_bias += correction[kAccelBias];
	}

	/* Transport covariance into the body tangent frame after attitude injection.
	 * First-order right-error reset Jacobian G = I - 0.5 * [dtheta]x. */
	float rows[3][n];
	for (int j = 0; j < n; ++j) {
		float delta[3];
		cross(correction, p_[j], delta);
		for (int i = 0; i < 3; ++i) { rows[i][j] = p_[i][j] - .5f*delta[i]; }
	}
	for (int i = 0; i < 3; ++i) {
		float delta[3];
		cross(correction, rows[i], delta);
		for (int j = i; j < n; ++j) {
			const float value = j < 3 ? rows[i][j] - .5f*delta[j] : rows[i][j];
			p_[i][j] = p_[j][i] = i == j ? std::max(value, 1e-9f) : value;
		}
	}
}

bool EkfLite::update(const float h[n], float residual, float variance, float gate, float &ratio)
{
	float ph[n] = {};
	float innovation_variance = variance;
	for (int j = 0; j < n; ++j) {
		if (h[j] == 0.f) { continue; }
		for (int i = 0; i < n; ++i) { ph[i] += p_[i][j]*h[j]; }
	}
	for (int i = 0; i < n; ++i) { innovation_variance += h[i]*ph[i]; }
	if (!(innovation_variance >= variance) || !std::isfinite(innovation_variance)) { return false; }
	ratio = sq(residual) / (sq(gate) * innovation_variance);
	if (!(ratio <= 1.f)) { return false; }

	float correction[n];
	const float reciprocal = 1.f / innovation_variance;
	for (int i = 0; i < n; ++i) {
		const float gain = ph[i] * reciprocal;
		correction[i] = gain * residual;
		for (int j = i; j < n; ++j) {
			const float value = p_[i][j] - gain*ph[j];
			p_[i][j] = p_[j][i] = i == j ? std::max(value, 1e-9f) : value;
		}
	}
	inject(correction);
	return true;
}

void EkfLite::gravity(const float force[3], float norm)
{
	const float measured[3] = {force[0]/norm, force[1]/norm, force[2]/norm};
	float down[3];
	down_in_body(state_.q, down);
	/* Choose a nonparallel axis and fuse the two observable components. */
	const float x_axis[3] = {1.f, 0.f, 0.f}, y_axis[3] = {0.f, 1.f, 0.f};
	float tangent[2][3];
	cross(down, fabsf(down[0]) < .8f ? x_axis : y_axis, tangent[0]);
	const float inv = 1.f / length(tangent[0]);
	for (float &value : tangent[0]) { value *= inv; }
	cross(down, tangent[0], tangent[1]);
	for (const auto &direction : tangent) {
		down_in_body(state_.q, down);
		const float predicted[3] = {-down[0], -down[1], -down[2]};
		float h[n] = {}, ratio = 0.f;
		cross(direction, predicted, h);
		update(h, dot(direction, measured) - dot(direction, predicted),
		       sq(cfg_.gravity_noise/kG), 3.f, ratio);
	}
}

void EkfLite::fuse_mag(const SensorMsg &mag)
{
	if (!cfg_.mag_enabled || !state_.tilt_ok || mag.time_us <= last_mag_ ||
	    !recent(mag.time_us, last_imu_, kAidAgeUs) || !finite(mag.v)) { return; }
	last_mag_ = mag.time_us;
	const float strength = length(mag.v);
	if (strength < .12f || strength > .8f ||
	    (field_strength_ > 0.f && fabsf(strength - field_strength_) > .3f*field_strength_)) {
		mag_ratio_ = 4.f;
		return;
	}
	const float *q = state_.q;
	const float w = q[0], x = q[1], y = q[2], z = q[3];
	const float north[3] = {1.f-2.f*(sq(y)+sq(z)), 2.f*(x*y-w*z), 2.f*(x*z+w*y)};
	const float east[3] = {2.f*(x*y+w*z), 1.f-2.f*(sq(x)+sq(z)), 2.f*(y*z-w*x)};
	const float mn = dot(north, mag.v), me = dot(east, mag.v);
	if (sq(mn) + sq(me) < sq(.07f)) { mag_ratio_ = 4.f; return; }

	const float error = remainderf(cfg_.declination - atan2f(me, mn), 2.f*kPi);
	float h[n] = {};
	down_in_body(q, h);
	if (!accepted_mag_) {
		float correction[n] = {};
		for (int i = 0; i < 3; ++i) { correction[i] = error*h[i]; }
		/* Initial alignment is a deterministic change of heading around NED down.
		 * It doesn't use the small-error covariance reset for a possible 180° turn. */
		rotate_body(state_.q, correction);
		mag_ratio_ = 0.f;
	} else {
		const float dt = (last_imu_ - mag.time_us)*1e-6f;
		if (!update(h, error, sq(cfg_.heading_noise) + sq(gyro_speed_*dt), cfg_.mag_gate, mag_ratio_)) { return; }
	}
	accepted_mag_ = mag.time_us;
	field_strength_ = field_strength_ ? .995f*field_strength_ + .005f*strength : strength;
}

void EkfLite::fuse_baro(uint64_t time_us, float down)
{
	if (!state_.tilt_ok || time_us <= last_baro_ || !recent(time_us, last_imu_, kAidAgeUs) ||
	    !std::isfinite(down)) { return; }
	last_baro_ = time_us;
	if (!accepted_baro_) {
		state_.down = down;
		for (unsigned i = kDown; i < n; ++i) {
			for (int j = 0; j < n; ++j) { p_[i][j] = p_[j][i] = 0.f; }
		}
		p_[kDown][kDown] = sq(cfg_.baro_noise);
		p_[kSpeed][kSpeed] = 1.f;
		p_[kAccelBias][kAccelBias] = std::max(sq(cfg_.initial_accel_bias), 1e-6f);
		baro_ratio_ = 0.f;
	} else {
		float h[n] = {};
		h[kDown] = 1.f;
		const float dt = (last_imu_ - time_us)*1e-6f;
		if (!update(h, down - state_.down, sq(cfg_.baro_noise) + sq(state_.down_speed*dt),
		            cfg_.baro_gate, baro_ratio_)) { return; }
	}
	accepted_baro_ = time_us;
}

bool EkfLite::healthy(uint64_t now) const
{
	return state_.tilt_ok && recent(last_imu_, now, imu_timeout_us);
}

bool EkfLite::using_mag(uint64_t now) const { return recent(accepted_mag_, now, kAidTimeoutUs); }
bool EkfLite::using_baro(uint64_t now) const { return recent(accepted_baro_, now, kAidTimeoutUs); }

float EkfLite::score(uint64_t now) const
{
	const float mag = recent(last_mag_, now, kAidTimeoutUs) ? std::min(mag_ratio_, 4.f) : 0.f;
	const float baro = recent(last_baro_, now, kAidTimeoutUs) ? std::min(baro_ratio_, 4.f) : 0.f;
	return std::max(mag, baro);
}

void EkfLite::attitude(float euler[3], float down_body[3]) const
{
	const float *q = state_.q;
	down_in_body(q, down_body);
	euler[0] = atan2f(down_body[1], down_body[2]);
	euler[1] = asinf(std::clamp(-down_body[0], -1.f, 1.f));
	euler[2] = atan2f(2.f*(q[0]*q[3] + q[1]*q[2]), 1.f - 2.f*(sq(q[2]) + sq(q[3])));
}
