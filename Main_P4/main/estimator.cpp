/*
 * Hai instance EKF2 (moi IMU mot instance, dung chung la ban va ap ke) va bo chon
 * instance theo ti so kiem tra innovation, tuong tu EKF2Selector cua PX4.
 */
#include "estimator.h"

#include <math.h>
#include <new>

#include "env_sensors.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "imu.h"
#include "modules/ekf2/EKF/ekf.h"
#include "sdkconfig.h"
#include "sensor_data.h"
#include "settings.h"
#include "vibration.h"

static const char *TAG = "ekf2";

namespace
{
using namespace estimator;

constexpr int64_t kImuTimeoutUs = 100000;
constexpr float kSwitchThreshold = 0.2f;    /* nhu EKF2_SEL_ERR_RED */
constexpr int64_t kSwitchHoldUs = 10000000;

struct Instance {
	Ekf ekf; /* chi task ekf2 duoc dung */
	int64_t last_imu = 0;
};

QueueHandle_t s_queue;
Instance s_inst[kImuCount];
EstimatorState s_state;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
volatile bool s_reset_request;
volatile int s_log_period = 5;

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

bool healthy(int i, int64_t now)
{
	Instance &in = s_inst[i];
	return in.last_imu != 0 && now - in.last_imu < kImuTimeoutUs && in.ekf.attitude_valid()
	       && in.ekf.fault_status().value == 0;
}

float score(int i)
{
	Ekf &e = s_inst[i].ekf;
	return math::max(0.f, math::max(e.getHeadingInnovationTestRatio(), e.getVerticalPositionInnovationTestRatio()));
}

void select(int64_t now, float dt)
{
	static float relative = 0.f;
	static int64_t last_switch = 0;
	const int p = s_state.primary, o = 1 - p;
	const bool hp = healthy(p, now), ho = healthy(o, now);
	const float sp = score(p), so = score(o);

	s_state.healthy_mask = (healthy(0, now) ? 1 : 0) | (healthy(1, now) ? 2 : 0);
	s_state.test_ratio[p] = sp;
	s_state.test_ratio[o] = so;

	if (hp && ho) {
		const Dcmf a(s_inst[0].ekf.getQuaternion()), b(s_inst[1].ekf.getQuaternion());
		const Vector3f za(a(2, 0), a(2, 1), a(2, 2)), zb(b(2, 0), b(2, 1), b(2, 2));
		s_state.tilt_diff = acosf(math::constrain(za.dot(zb), -1.f, 1.f));
		relative = math::constrain(relative + (sp - so) * dt, -1.f, 1.f);
		static int64_t warned = 0;
		if (s_state.tilt_diff > math::radians(5.f) && now - warned > 5000000) {
			warned = now;
			ESP_LOGW(TAG, "hai IMU lech nhau %.1f deg", (double)math::degrees(s_state.tilt_diff));
		}
	} else {
		relative = 0.f;
	}

	const bool failed = !hp && ho;
	const bool better = ho && relative > kSwitchThreshold && now - last_switch > kSwitchHoldUs;
	if (failed || better) {
		ESP_LOGW(TAG, "chuyen sang EKF %d (%s)", o, failed ? "instance cu loi" : "it loi hon");
		s_state.primary = o;
		s_state.switches++;
		last_switch = now;
		relative = 0.f;
	}
}

void publish(const SensorMsg &msg)
{
	Ekf &e = s_inst[s_state.primary].ekf;
	const Quatf q = e.getQuaternion();
	const matrix::Eulerf euler(q);
	const Vector3f pos = e.getPosition(), vel = e.getVelocity();
	const Vector3f gb = e.getGyroBias(), ab = e.getAccelBias();
	const auto &f = e.control_status_flags();

	portENTER_CRITICAL(&s_lock);
	s_state.time_us = msg.time_us;
	for (int i = 0; i < 4; i++) { s_state.q[i] = q(i); }
	s_state.rpy[0] = euler.phi();
	s_state.rpy[1] = euler.theta();
	s_state.rpy[2] = euler.psi();
	for (int i = 0; i < 3; i++) {
		s_state.rate[i] = msg.v[i] / msg.dt - gb(i);
		s_state.accel[i] = msg.dvel[i] / msg.dt - ab(i);
		s_state.gyro_bias[i] = gb(i);
		s_state.accel_bias[i] = ab(i);
		s_state.pos[i] = pos(i);
		s_state.vel[i] = vel(i);
	}
	s_state.temperature = msg.aux[0];
	s_state.tilt_ok = f.tilt_align;
	s_state.yaw_ok = f.yaw_align;
	s_state.mag_used = f.mag_hdg || f.mag_3D;
	s_state.baro_used = f.baro_hgt;
	s_state.at_rest = f.vehicle_at_rest;
	portEXIT_CRITICAL(&s_lock);
}

void print_state()
{
	const EstimatorState s = estimator_state();
	ESP_LOGI(TAG, "EKF%d rpy %.1f %.1f %.1f deg | cao %.2f m vz %.2f | tilt %d yaw %d mag %d baro %d rest %d",
	         s.primary, (double)math::degrees(s.rpy[0]), (double)math::degrees(s.rpy[1]),
	         (double)math::degrees(s.rpy[2]), (double)-s.pos[2], (double)s.vel[2],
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
			xQueueSend(s_queue, &mag, 0);

			SensorMsg baro = {};
			baro.type = SensorType::Baro;
			baro.time_us = now;
			baro.v[0] = 10.f + noise(0.1f);
			baro.aux[0] = 101205.f;
			xQueueSend(s_queue, &baro, 0);
		}
	}
}
#endif

void task(void *arg)
{
	SensorMsg msg;
	int64_t last_print = 0, last_select = 0;
	bool warned_no_data = false;

	for (;;) {
		if (s_reset_request) {
			s_reset_request = false;
			for (auto &in : s_inst) {
				/* Ekf::reset() la private: huy roi tao lai, bo dem duoc giai phong trong destructor. */
				in.ekf.~Ekf();
				new (&in.ekf) Ekf();
				configure_params(in.ekf);
				in.last_imu = 0;
			}
			ESP_LOGI(TAG, "khoi tao lai EKF");
		}
		if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
			if (!warned_no_data) { ESP_LOGW(TAG, "khong co du lieu cam bien (chua lap module IMU?)"); }
			warned_no_data = true;
			continue;
		}
		warned_no_data = false;

		if (msg.type == SensorType::Mag) {
			magSample mag{};
			mag.time_us = msg.time_us;
			mag.mag = Vector3f(msg.v[0], msg.v[1], msg.v[2]);
			for (auto &in : s_inst) { in.ekf.setMagData(mag); }
			portENTER_CRITICAL(&s_lock);
			for (int i = 0; i < 3; i++) { s_state.mag[i] = msg.v[i]; }
			portEXIT_CRITICAL(&s_lock);

		} else if (msg.type == SensorType::Baro) {
			baroSample baro{};
			baro.time_us = msg.time_us;
			baro.hgt = msg.v[0];
			for (auto &in : s_inst) { in.ekf.setBaroData(baro); }
			portENTER_CRITICAL(&s_lock);
			s_state.pressure_alt = msg.v[0];
			s_state.pressure_pa = msg.aux[0];
			portEXIT_CRITICAL(&s_lock);

		} else if (msg.instance < kImuCount && msg.dt > 0.f) {
			Instance &in = s_inst[msg.instance];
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
			in.last_imu = esp_timer_get_time();

			const int64_t now = in.last_imu;
			if (now - last_select > 100000) {
				select(now, last_select ? (now - last_select) * 1e-6f : 0.1f);
				last_select = now;
			}
			if (msg.instance == s_state.primary) { publish(msg); }

			if (s_log_period > 0 && now - last_print > s_log_period * 1000000LL) {
				last_print = now;
				print_state();
			}
		}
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

esp_err_t estimator_start(void)
{
	s_queue = xQueueCreate(128, sizeof(SensorMsg));
	ESP_RETURN_ON_FALSE(s_queue, ESP_ERR_NO_MEM, TAG, "queue");
	for (auto &in : s_inst) { configure_params(in.ekf); }

	ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(task, "ekf2", 24576, nullptr, 10, nullptr, 0) == pdPASS,
	                    ESP_ERR_NO_MEM, TAG, "task");
#if CONFIG_UAVLINK_SIM_SENSORS
	ESP_LOGW(TAG, "DANG DUNG DU LIEU CAM BIEN GIA LAP");
	return xTaskCreatePinnedToCore(sim_task, "sim", 4096, nullptr, 12, nullptr, 1) == pdPASS
	       ? ESP_OK : ESP_ERR_NO_MEM;
#else
	/* Thieu la ban/ap ke thi van uoc luong duoc tu the; thieu IMU thi khong. */
	esp_err_t err = env_sensors_start(s_queue);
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
