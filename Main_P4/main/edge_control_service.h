#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
esp_err_t edge_control_start(void);
#ifdef __cplusplus
}

#include "edge_safety.h"

struct EdgeStatus {
	EdgeOutput output;
	EdgeBudget budget;
	uint32_t bench_frames;
	uint32_t stack_free;
	bool bench_active;
	bool io_model_ready;
};

struct EdgeEvent {
	uint32_t uptime_ms, work_us, gap_us;
	VehicleProfile profile;
	EdgeMode mode;
	EdgeStop reason;
	uint16_t index;
	bool replay;
};

constexpr unsigned kEdgeEventCount = 8;
unsigned edge_control_events(EdgeEvent (&out)[kEdgeEventCount]);
bool edge_control_request(EdgeCommand command);
EdgeStatus edge_control_status();
#endif
