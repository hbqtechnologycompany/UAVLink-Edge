#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
esp_err_t gnss_start(void);
#ifdef __cplusplus
}

#include "gnss_nav.h"

struct GnssInfo {
	GnssNav nav;
	EstimatePhase estimate;
	GnssFix receiver[2];
	uint8_t mode, uart_mask;
};
GnssInfo gnss_info();
const char *estimate_phase_name(EstimatePhase phase);
#endif
