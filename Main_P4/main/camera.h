#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
/** Khoi dong OV5647 (MIPI-CSI) -> ISP -> H.264 phan cung -> RTSP. */
esp_err_t camera_start(void);
#ifdef __cplusplus
}
#include "video_adapt.h"

struct CameraInfo {
	bool present;
	bool streaming;
	int width, height;
	float capture_fps, stream_fps;
	float kbps;
	uint32_t frames, errors, connects;
	uint32_t tx_errors, encode_errors;
	float send_ms;    /* thoi gian gui trung binh mot khung */
	uint32_t skipped; /* khung bo vi mang gui khong kip */
	float encoded_fps;
	int target_fps, active_kbps;
	bool can_scale, scaled, isp_crop, hd;
	VideoMode mode;
};
CameraInfo camera_info();
bool camera_set_mode(VideoMode mode);
/* Goi sau khi doi URL: ngat va ket noi lai. */
void camera_restart_stream();
#endif
