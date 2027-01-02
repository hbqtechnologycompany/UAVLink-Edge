#pragma once

#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

/** Khoi dong task doc la ban IIS2MDC va hai ap ke BMP581, ICP-20100 qua I2C. */
esp_err_t env_sensors_start(QueueHandle_t mag, QueueHandle_t baro);

struct BaroInfo {
	bool bmp581_ok, icp201xx_ok, mag_ok;
	int active;             /* 0 = BMP581, 1 = ICP-20100, -1 = khong co */
	float pressure_pa[2];
	float temperature[2];
};
BaroInfo env_info();

struct EnvBusStats {
	uint32_t calls, failures, timeouts, max_us, last_us, retried, recovered;
	uint8_t last_reg;
	int last_error;
};
constexpr int kEnvDevices = 3; // IIS2MDC, BMP581, ICP-20100
EnvBusStats env_bus_stats(int index);

/* Thu thap la ban THO (chua hieu chuan, he truc than) cho hieu chuan. */
void mag_collect_start(float (*buf)[3], int capacity);
int mag_collect_stop();
