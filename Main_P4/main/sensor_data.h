#pragma once

#include <stdint.h>

/* Mau cam bien da doi ve he truc than FRD (x truoc, y phai, z xuong). */
enum class SensorType : uint8_t { Imu, Mag, Baro };

constexpr int kImuCount = 2;

struct SensorMsg {
	SensorType type;
	uint8_t instance; /* Imu: 0 = CS1, 1 = CS2 */
	uint64_t time_us;
	float v[3];      /* Imu: delta angle (rad); Mag: Gauss; Baro: v[0] = do cao ap suat (m) */
	float dvel[3];   /* Imu: delta velocity (m/s) */
	float dt;        /* Imu: chu ky tich phan (s) */
	float aux[2];    /* Imu: aux[0] = nhiet do (degC); Baro: aux[0] = ap suat (Pa), aux[1] = nhiet do */
	bool clip[3];    /* Imu: gia toc ke bao hoa */
	bool at_rest;    /* Imu: dang dung yen */
};
