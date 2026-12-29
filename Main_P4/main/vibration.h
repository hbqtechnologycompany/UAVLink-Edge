#pragma once

#include <stdint.h>

#include "esp_err.h"

/** IIS3DWB (gia toc ke rung dong, 26.7 kHz): chi dung de giam sat rung, khong vao EKF. */
esp_err_t vibration_start(void);

struct VibrationInfo {
	bool present;
	float rms[3];       /* m/s^2, phan xoay chieu, he truc than, cua so 0.5 s */
	float peak;         /* m/s^2, bien do xoay chieu lon nhat trong cua so */
	float mean[3];      /* m/s^2, thanh phan mot chieu */
	float rate_hz;
};
VibrationInfo vibration_info(void);
