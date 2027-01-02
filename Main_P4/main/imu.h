#pragma once

#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sensor_data.h"

/** Khoi dong task doc FIFO hai IMU, day SensorMsg (Imu) cua tung chip vao queue o 200 Hz. */
esp_err_t imu_start(QueueHandle_t queue);

struct ImuInfo {
	bool present;
	const char *name;
	float rate_hz;        /* tan so mau do duoc */
	float vibration[3];   /* m/s^2, loc thong cao roi lay trung binh tri tuyet doi */
	uint32_t clipping;    /* so mau gia toc bao hoa */
	uint32_t errors;      /* loi truyen / tran FIFO */
};
ImuInfo imu_info(int instance);
void imu_fifo_stats(int index, uint32_t &bad, uint32_t &faults, uint8_t &header);
uint32_t imu_queue_drops(int instance);

/* Thu thap du lieu THO (chua hieu chuan) cho hieu chuan. */
struct ImuStats {
	uint32_t n;
	double gyro_sum[3], gyro_sq[3];
	double accel_sum[3], accel_sq[3];
};
void imu_collect_start();
void imu_collect_stop(ImuStats out[kImuCount]);
