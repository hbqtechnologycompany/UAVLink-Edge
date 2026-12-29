#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Phia companion cua hop dong "Pilot UI - Gimbal va Object Tracking": nhan QCC_CAMERA_CONTROL (#42996)
 * tu Router va tra QCC_CAMERA_STATUS (#42997), component 100.
 *
 * Board CHUA co gimbal va bo bam doi tuong: capabilities = 0, goc va khung = NaN, lenh chinh goc / bam
 * tra result = 3 (unavailable). Khi co phan cung, chi can sua camctl.cpp.
 */
constexpr uint32_t kCamControlId = 42996, kCamStatusId = 42997;
constexpr size_t kCamFrameMax = 52;

/* Status dinh ky cua MainCam (1 Hz). Tra ve so byte, out >= kCamFrameMax. */
size_t camctl_status(uint8_t *out, uint8_t sysid);

/* Mot khung #42996 da nhan. Tra ve so byte cau tra loi (0 = bo qua: sai checksum, khong phai cho minh). */
size_t camctl_command(const uint8_t *frame, size_t len, uint8_t sysid, uint8_t *out);
