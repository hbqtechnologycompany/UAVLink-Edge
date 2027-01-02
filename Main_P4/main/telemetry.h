#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
/** Gui ket qua uoc luong bang MAVLink v2 qua UDP. Goi sau khi khoi tao mang. */
esp_err_t telemetry_start(void);
#ifdef __cplusplus
}

struct MavStat {
	uint32_t id, sent, failed;
};
/* Thong ke theo loai goi (len server neu VPN da len, khong thi mang noi bo); tra ve so loai. */
int telemetry_stats(MavStat *out, int max, float *msg_per_s, float *bytes_per_s);
/* Goi MAVLink server gui xuong, theo loai (truong sent = so goi da nhan). */
int telemetry_down(MavStat *out, int max, uint32_t *total);
uint32_t telemetry_slow_sends();
#endif
