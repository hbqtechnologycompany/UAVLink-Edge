#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
/** Khoi dong cam bien va hai instance EKF. */
esp_err_t estimator_start(void);
#ifdef __cplusplus
}

/* Ket qua cua instance EKF dang duoc chon. */
struct EstimatorState {
	uint64_t time_us;       /* 0 = chua co du lieu */
	int primary;            /* instance dang chon (0/1) */
	uint8_t healthy_mask;
	uint32_t switches;
	float q[4];             /* than -> NED, w x y z */
	float rpy[3];           /* rad */
	float rate[3];          /* rad/s, da tru bias */
	float accel[3];         /* m/s^2, he than */
	float gyro_bias[3], accel_bias[3];
	float pos[3], vel[3];   /* NED cuc bo, m va m/s */
	float mag[3];           /* Gauss, da hieu chuan */
	float pressure_alt;     /* m, khi quyen tieu chuan */
	float pressure_pa;
	float temperature;
	bool tilt_ok, yaw_ok, mag_used, baro_used, at_rest;
	float test_ratio[2];    /* diem loi cua tung instance */
	float tilt_diff;        /* rad, lech goc nghieng giua hai instance */
};
EstimatorState estimator_state();

/* Nap lai tham so va khoi tao lai EKF (sau khi hieu chuan hoac doi tham so). */
void estimator_request_reset();
void estimator_set_log_period(int seconds);
void estimator_diagnostics_tick(uint64_t now);
uint32_t estimator_stale_drops(int instance);

struct EstimatorPerf {
	uint32_t processed, published, late_over_5ms;
	uint32_t work_mean, work_p99, work_max; /* us: dequeue -> finish */
	uint32_t age_mean, age_p99, age_max;    /* us: timestamp IMU -> publish */
	uint32_t wait_max, input_late, last_late_s; /* FIFO time -> dequeue, before EKF work */
};
const char *estimator_backend();
EstimatorPerf estimator_perf(int instance);
#endif
