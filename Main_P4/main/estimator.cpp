/*
 * Hai instance (moi IMU mot instance, dung chung la ban va ap ke) va bo chon
 * instance theo do tuoi mau, tinh trang va ti so innovation.
 */
#include "estimator.h"

#include <algorithm>
#include <atomic>
#include <math.h>
#include <new>

#include "ekf_lite.h"
#include "env_sensors.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "imu.h"
#include "sdkconfig.h"
#if !CONFIG_UAVLINK_EKF_LITE
#include "modules/ekf2/EKF/ekf.h"
#endif
#include "sensor_data.h"
#include "settings.h"
#include "vibration.h"

#if CONFIG_UAVLINK_EKF_LITE
static constexpr char TAG[] = "ekf_lite";
static constexpr size_t kStackSize = 8192;
#else
static constexpr char TAG[] = "ekf2";
static constexpr size_t kStackSize = 24576;
#endif

namespace
{
using namespace estimator;

constexpr int64_t kImuTimeoutUs = 100000;
constexpr float kSwitchThreshold = 0.2f;    /* nhu EKF2_SEL_ERR_RED */
constexpr int64_t kSwitchHoldUs = 10000000;
constexpr float kRadPerDeg = (float)M_PI / 180.f;
float s_relative_score = 0.f;
uint64_t s_last_switch = 0;

struct Instance {
#if CONFIG_UAVLINK_EKF_LITE
	EkfLite ekf;
#else
	Ekf ekf; /* chi task ekf2 duoc dung */
#endif
	uint64_t last_imu = 0;
};

QueueHandle_t s_queue, s_mag_queue, s_baro_queue;
Instance s_inst[kImuCount];
EstimatorState s_state;
EstimatorState s_work; /* Chi task estimator truy cap; doc qua ban sao s_state. */
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> s_reset_request;
std::atomic<int> s_log_period{5};

constexpr unsigned kBucketUs = 25, kBuckets = 200;
struct Timing {
	uint64_t total = 0;
	uint32_t max = 0, bins[kBuckets] = {};
	void add(uint32_t us)
	{
		total += us;
		if (us > max) { max = us; }
		bins[std::min<uint32_t>(us/kBucketUs, kBuckets-1)]++;
	}
	uint32_t p99(uint32_t count) const
	{
		const uint32_t target = count - count/100;
		uint32_t seen = 0;
		for (unsigned i = 0; count && i < kBuckets; ++i) {
			if ((seen += bins[i]) >= target) { return i == kBuckets-1 ? max : (i+1)*kBucketUs; }
		}
		return 0;
	}
};

struct Perf {
	Timing work, age;
	uint32_t processed = 0, published = 0, late = 0;
	uint32_t wait_max = 0, input_late = 0, last_late_s = 0;
};
Perf s_perf[kImuCount];
std::atomic<uint32_t> s_stale[kImuCount];
portMUX_TYPE s_perf_lock = portMUX_INITIALIZER_UNLOCKED;

void record_timing(const SensorMsg &msg, uint64_t started, bool published)
{
	const uint64_t ended = esp_timer_get_time();
	portENTER_CRITICAL(&s_perf_lock);
	Perf &perf = s_perf[msg.instance];
	const uint32_t wait = started >= msg.time_us ? started - msg.time_us : 0;
	perf.wait_max = std::max(perf.wait_max, wait);
	perf.input_late += wait > 5000;
	perf.work.add(ended - started);
	++perf.processed;
	if (published) {
		const uint32_t age = ended >= msg.time_us ? ended - msg.time_us : 0;
		perf.age.add(age);
		++perf.published;
		perf.late += age > 5000;
		if (age > 5000) { perf.last_late_s = ended / 1000000; }
	}
	portEXIT_CRITICAL(&s_perf_lock);
}

void commit_state()
{
	portENTER_CRITICAL(&s_lock);
	s_state = s_work;
	portEXIT_CRITICAL(&s_lock);
}

#if CONFIG_UAVLINK_EKF_LITE
SensorMsg s_mag, s_baro;
bool s_has_baro_origin;
float s_baro_origin;

void reset_filter(Instance &in)
{
	parameters p{};
	settings_apply_ekf_params(p);
	EkfLite::Config config{};
	config.gyro_noise = p.ekf2_gyr_noise;
	config.accel_noise = p.ekf2_acc_noise;
	config.gyro_walk = p.ekf2_gyr_b_noise;
	config.accel_walk = p.ekf2_acc_b_noise;
	config.initial_angle = p.ekf2_angerr_init;
	config.initial_gyro_bias = p.ekf2_gbias_init;
	config.initial_accel_bias = p.ekf2_abias_init;
	config.gravity_noise = p.ekf2_grav_noise;
	config.heading_noise = p.ekf2_head_noise;
	config.mag_gate = p.ekf2_mag_gate;
	config.baro_noise = p.ekf2_baro_noise;
	config.baro_gate = p.ekf2_baro_gate;
	config.declination = p.ekf2_mag_decl * kRadPerDeg;
	config.mag_enabled = p.ekf2_mag_type != static_cast<int>(MagFuseType::NONE);
	in.ekf.reset(config);
	in.last_imu = 0;
}

bool healthy(int i, uint64_t now) { return s_inst[i].ekf.healthy(now); }
float score(int i, uint64_t now) { return s_inst[i].ekf.score(now); }

void get_down(int i, float down[3])
{
	float euler[3];
	s_inst[i].ekf.attitude(euler, down);
}

#else

void configure_params(Ekf &ekf)
{
	parameters *p = ekf.getParamHandle();
	p->ekf2_hgt_ref = static_cast<int32_t>(HeightSensor::BARO); /* khong co GPS */
	p->ekf2_imu_ctrl = static_cast<int32_t>(ImuCtrl::GyroBias)
	                   | static_cast<int32_t>(ImuCtrl::AccelBias)
	                   | static_cast<int32_t>(ImuCtrl::GravityVector);
	settings_apply_ekf_params(*p);
	ekf.updateParameters();
}

void reset_filter(Instance &in)
{
	/* Ekf::reset() is private. Destruct frees its history before reinitializing. */
	in.ekf.~Ekf();
	new (&in.ekf) Ekf();
	configure_params(in.ekf);
	in.last_imu = 0;
}

bool healthy(int i, uint64_t now)
{
	Instance &in = s_inst[i];
	return in.last_imu != 0 && now - in.last_imu < kImuTimeoutUs && in.ekf.attitude_valid()
	       && in.ekf.fault_status().value == 0;
}

float score(int i, uint64_t)
{
	Ekf &e = s_inst[i].ekf;
	return std::max(0.f, std::max(e.getHeadingInnovationTestRatio(), e.getVerticalPositionInnovationTestRatio()));
}

void get_down(int i, float down[3])
{
	const Dcmf dcm(s_inst[i].ekf.getQuaternion());
	for (int j = 0; j < 3; ++j) { down[j] = dcm(2, j); }
}
#endif

bool select(uint64_t now, float dt)
{
	const int p = s_work.primary, o = 1 - p;
	const bool hp = healthy(p, now), ho = healthy(o, now);
	const float sp = score(p, now), so = score(o, now);

	s_work.healthy_mask = (hp ? 1 << p : 0) | (ho ? 1 << o : 0);
	s_work.test_ratio[p] = sp;
	s_work.test_ratio[o] = so;

	if (hp && ho) {
		float a[3], b[3];
		get_down(0, a);
		get_down(1, b);
		s_work.tilt_diff = acosf(std::clamp(a[0]*b[0] + a[1]*b[1] + a[2]*b[2], -1.f, 1.f));
		s_relative_score = std::clamp(s_relative_score + (sp - so) * dt, -1.f, 1.f);
	} else {
		s_relative_score = 0.f;
		s_work.tilt_diff = 0.f;
	}

	const bool failed = !hp && ho;
	const bool better = ho && s_relative_score > kSwitchThreshold && now - s_last_switch > kSwitchHoldUs;
	if (failed || better) {
		s_work.primary = o;
		s_work.switches++;
		s_last_switch = now;
		s_relative_score = 0.f;
	}
	return failed || better;
}

void publish(const SensorMsg &msg)
{
#if CONFIG_UAVLINK_EKF_LITE
	const auto &e = s_inst[s_work.primary].ekf;
	const auto &out = e.output();
	float down_body[3];
	e.attitude(s_work.rpy, down_body);
	for (int i = 0; i < 4; ++i) { s_work.q[i] = out.q[i]; }
	for (int i = 0; i < 3; ++i) {
		const float bias = down_body[i]*out.down_accel_bias;
		s_work.gyro_bias[i] = out.gyro_bias[i];
		s_work.accel_bias[i] = bias;
		s_work.rate[i] = msg.v[i]/msg.dt - out.gyro_bias[i];
		s_work.accel[i] = msg.dvel[i]/msg.dt - bias;
	}
	s_work.pos[2] = out.down;
	s_work.vel[2] = out.down_speed;
	s_work.tilt_ok = out.tilt_ok;
	s_work.yaw_ok = s_work.mag_used = e.using_mag(msg.time_us);
	s_work.baro_used = e.using_baro(msg.time_us);
	s_work.at_rest = msg.at_rest;
#else
	Ekf &e = s_inst[s_work.primary].ekf;
	const Quatf q = e.getQuaternion();
	const matrix::Eulerf euler(q);
	const Vector3f pos = e.getPosition(), vel = e.getVelocity();
	const Vector3f gb = e.getGyroBias(), ab = e.getAccelBias();
	const auto &f = e.control_status_flags();

	for (int i = 0; i < 4; i++) { s_work.q[i] = q(i); }
	s_work.rpy[0] = euler.phi();
	s_work.rpy[1] = euler.theta();
	s_work.rpy[2] = euler.psi();
	for (int i = 0; i < 3; i++) {
		s_work.rate[i] = msg.v[i] / msg.dt - gb(i);
		s_work.accel[i] = msg.dvel[i] / msg.dt - ab(i);
		s_work.gyro_bias[i] = gb(i);
		s_work.accel_bias[i] = ab(i);
		s_work.pos[i] = pos(i);
		s_work.vel[i] = vel(i);
	}
	s_work.tilt_ok = f.tilt_align;
	s_work.yaw_ok = f.yaw_align;
	s_work.mag_used = f.mag_hdg || f.mag_3D;
	s_work.baro_used = f.baro_hgt;
	s_work.at_rest = f.vehicle_at_rest;
#endif
	s_work.time_us = msg.time_us;
	s_work.temperature = msg.aux[0];
	commit_state();
}

void print_state()
{
	const EstimatorState s = estimator_state();
	ESP_LOGI(TAG, "EKF%d rpy %.1f %.1f %.1f deg | cao %.2f m vz %.2f | tilt %d yaw %d mag %d baro %d rest %d",
	         s.primary, (double)s.rpy[0]/kRadPerDeg, (double)s.rpy[1]/kRadPerDeg,
	         (double)s.rpy[2]/kRadPerDeg, (double)-s.pos[2], (double)s.vel[2],
	         (int)s.tilt_ok, (int)s.yaw_ok, (int)s.mag_used, (int)s.baro_used, (int)s.at_rest);
}

#if CONFIG_UAVLINK_SIM_SENSORS
/* Dung yen, nam ngang, mui huong Bac, tu truong gan dung tai Viet Nam, co nhieu nho. */
void sim_task(void *arg)
{
	auto noise = [](float amp) { return amp * ((int)(esp_random() % 2001) - 1000) / 1000.f; };
	TickType_t wake = xTaskGetTickCount();
	for (uint32_t n = 0;; n++) {
		vTaskDelayUntil(&wake, pdMS_TO_TICKS(5));
		const uint64_t now = esp_timer_get_time();

		for (int k = 0; k < kImuCount; k++) {
			SensorMsg msg = {};
			msg.type = SensorType::Imu;
			msg.instance = k;
			msg.time_us = now;
			msg.dt = 0.005f;
			for (int i = 0; i < 3; i++) {
				msg.v[i] = noise(0.002f) * msg.dt;
				msg.dvel[i] = noise(0.03f) * msg.dt;
			}
			msg.dvel[2] += -9.80665f * msg.dt; /* FRD: dung yen thi az = -g */
			msg.aux[0] = 30.f;
			msg.at_rest = true;
			xQueueSend(s_queue, &msg, 0);
		}

		if (n % 4 == 0) { /* 50 Hz */
			SensorMsg mag = {};
			mag.type = SensorType::Mag;
			mag.time_us = now;
			mag.v[0] = 0.39f + noise(0.003f);
			mag.v[1] = noise(0.003f);
			mag.v[2] = 0.18f + noise(0.003f);
			xQueueOverwrite(s_mag_queue, &mag);

			SensorMsg baro = {};
			baro.type = SensorType::Baro;
			baro.time_us = now;
			baro.v[0] = 10.f + noise(0.1f);
			baro.aux[0] = 101205.f;
			xQueueOverwrite(s_baro_queue, &baro);
		}
	}
}
#endif

bool read_aiding()
{
	SensorMsg msg;
	bool changed = false;
	if (xQueueReceive(s_mag_queue, &msg, 0) == pdTRUE) {
#if CONFIG_UAVLINK_EKF_LITE
		s_mag = msg;
#else
		magSample mag{};
		mag.time_us = msg.time_us;
		mag.mag = Vector3f(msg.v[0], msg.v[1], msg.v[2]);
		for (auto &in : s_inst) { in.ekf.setMagData(mag); }
#endif
		for (int i = 0; i < 3; i++) { s_work.mag[i] = msg.v[i]; }
		changed = true;
	}
	if (xQueueReceive(s_baro_queue, &msg, 0) == pdTRUE && std::isfinite(msg.v[0])) {
#if CONFIG_UAVLINK_EKF_LITE
		if (!s_has_baro_origin) {
			s_baro_origin = msg.v[0];
			s_has_baro_origin = true;
		}
		s_baro = msg;
#else
		baroSample baro{};
		baro.time_us = msg.time_us;
		baro.hgt = msg.v[0];
		for (auto &in : s_inst) { in.ekf.setBaroData(baro); }
#endif
		s_work.pressure_alt = msg.v[0];
		s_work.pressure_pa = msg.aux[0];
		changed = true;
	}
	return changed;
}

void task(void *arg)
{
	SensorMsg msg;
	uint64_t last_select = 0;
	for (;;) {
		if (s_reset_request.exchange(false)) {
			for (auto &in : s_inst) { reset_filter(in); }
			s_work = {};
			s_relative_score = 0.f;
			s_last_switch = 0;
			commit_state();
#if CONFIG_UAVLINK_EKF_LITE
			s_mag = s_baro = {};
			s_has_baro_origin = false;
#endif
		}
		const bool received = xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(20)) == pdTRUE;
		const uint64_t started = esp_timer_get_time();
		bool changed = read_aiding();
		const bool valid = received && msg.instance < kImuCount && msg.dt > 0.f;
		if (!valid || started > msg.time_us + 20000) {
			if (valid) { ++s_stale[msg.instance]; }
			if (s_work.time_us && started > s_work.time_us + kImuTimeoutUs && s_work.healthy_mask) {
				s_work.healthy_mask = 0;
				s_work.tilt_ok = s_work.yaw_ok = s_work.mag_used = s_work.baro_used = false;
				changed = true;
			}
			if (changed) { commit_state(); }
			continue;
		}
		Instance &in = s_inst[msg.instance];
		bool ready = true;
#if CONFIG_UAVLINK_EKF_LITE
		ready = in.ekf.predict(msg);
		if (ready) {
			in.ekf.fuse_mag(s_mag);
			in.ekf.fuse_baro(s_baro.time_us, s_baro_origin - s_baro.v[0]);
		}
#else
		imuSample imu{};
		imu.time_us = msg.time_us;
		imu.delta_ang = Vector3f(msg.v[0], msg.v[1], msg.v[2]);
		imu.delta_vel = Vector3f(msg.dvel[0], msg.dvel[1], msg.dvel[2]);
		imu.delta_ang_dt = msg.dt;
		imu.delta_vel_dt = msg.dt;
		for (int i = 0; i < 3; i++) { imu.delta_vel_clipping[i] = msg.clip[i]; }

		in.ekf.set_in_air_status(false); /* chua co logic cat/ha canh */
		in.ekf.set_vehicle_at_rest(msg.at_rest);
		in.ekf.setIMUData(imu);
		in.ekf.update();
#endif
		const uint64_t now = esp_timer_get_time();
		if (ready) { in.last_imu = now; }

		const bool check = now - last_select >= 100000 ||
		                   (!healthy(s_work.primary, now) && healthy(1 - s_work.primary, now));
		if (check) {
			if (select(now, last_select ? (now - last_select) * 1e-6f : .1f)) {
				/* Do not present the old lane's attitude as the new lane's. */
				s_work.tilt_ok = s_work.yaw_ok = s_work.mag_used = s_work.baro_used = false;
			}
			last_select = now;
		}
		const bool published = ready && msg.instance == s_work.primary && msg.time_us > s_work.time_us;
		if (published) { publish(msg); }
		else if (check || changed) { commit_state(); }
		record_timing(msg, started, published);
	}
}
} // namespace

EstimatorState estimator_state()
{
	portENTER_CRITICAL(&s_lock);
	const EstimatorState s = s_state;
	portEXIT_CRITICAL(&s_lock);
	return s;
}

void estimator_request_reset() { s_reset_request = true; }
void estimator_set_log_period(int seconds) { s_log_period = seconds; }
void estimator_diagnostics_tick(uint64_t now)
{
	static uint64_t last_print = 0;
	const int period = s_log_period.load();
	if (period > 0 && now - last_print >= period*1000000ULL) {
		last_print = now;
		if (estimator_state().time_us) { print_state(); }
	}
}
uint32_t estimator_stale_drops(int instance) { return s_stale[instance].load(); }

const char *estimator_backend() { return TAG; }

EstimatorPerf estimator_perf(int instance)
{
	portENTER_CRITICAL(&s_perf_lock);
	const Perf &p = s_perf[instance];
	const EstimatorPerf result = {
		p.processed, p.published, p.late,
		p.processed ? (uint32_t)(p.work.total/p.processed) : 0, p.work.p99(p.processed), p.work.max,
		p.published ? (uint32_t)(p.age.total/p.published) : 0, p.age.p99(p.published), p.age.max,
		p.wait_max, p.input_late, p.last_late_s,
	};
	portEXIT_CRITICAL(&s_perf_lock);
	return result;
}

esp_err_t estimator_start(void)
{
	s_queue = xQueueCreate(12, sizeof(SensorMsg));
	s_mag_queue = xQueueCreate(1, sizeof(SensorMsg));
	s_baro_queue = xQueueCreate(1, sizeof(SensorMsg));
	ESP_RETURN_ON_FALSE(s_queue && s_mag_queue && s_baro_queue, ESP_ERR_NO_MEM, TAG, "queue");
	for (auto &in : s_inst) { reset_filter(in); }

	ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(task, TAG, kStackSize, nullptr, configMAX_PRIORITIES - 2, nullptr, 1) == pdPASS,
	                    ESP_ERR_NO_MEM, TAG, "task");
#if CONFIG_UAVLINK_SIM_SENSORS
	ESP_LOGW(TAG, "DANG DUNG DU LIEU CAM BIEN GIA LAP");
	return xTaskCreatePinnedToCore(sim_task, "sim", 4096, nullptr, 12, nullptr, 1) == pdPASS
	       ? ESP_OK : ESP_ERR_NO_MEM;
#else
	/* Thieu la ban/ap ke thi van uoc luong duoc tu the; thieu IMU thi khong. */
	esp_err_t err = env_sensors_start(s_mag_queue, s_baro_queue);
	if (err != ESP_OK) {
		ESP_LOGW(TAG, "cam bien I2C: %s", esp_err_to_name(err));
	}
	err = vibration_start();
	if (err != ESP_OK) {
		ESP_LOGW(TAG, "IIS3DWB: %s", esp_err_to_name(err));
	}
	return imu_start(s_queue);
#endif
}
