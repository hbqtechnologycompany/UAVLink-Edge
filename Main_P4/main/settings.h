#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "modules/ekf2/EKF/common.h"
#include "sensor_data.h"

/* Hieu chuan: gia_tri = (tho - offset) * scale, tinh trong he truc than. */
struct Calibration {
	float gyro_off[kImuCount][3];     /* rad/s */
	float accel_off[kImuCount][3];    /* m/s^2 */
	float accel_scale[kImuCount][3];
	float mag_off[3];                 /* Gauss */
	float mag_scale[3];
};

#include "settings_c.h"

Calibration settings_get_cal();
esp_err_t settings_set_cal(const Calibration &cal); /* ap dung ngay va luu NVS */
esp_err_t settings_clear_cal();

/* Tham so EKF2: ghi de gia tri mac dinh bang gia tri da luu. */
void settings_apply_ekf_params(estimator::parameters &p);
esp_err_t settings_set_param(const char *name, float value);
esp_err_t settings_reset_params();
void settings_print_params();

/* Camera: dia chi RTSP (rong = khong phat) va bitrate. */
void settings_get_cam_url(char *url, size_t len);
int settings_get_cam_kbps();
esp_err_t settings_set_cam_url(const char *url);
esp_err_t settings_set_cam_kbps(int kbps);

/* Dich MAVLink: chuoi rong = broadcast tren moi giao dien mang dang len. */
void settings_get_output(char *host, size_t len, uint16_t *port);
esp_err_t settings_set_output(const char *host, uint16_t port);
