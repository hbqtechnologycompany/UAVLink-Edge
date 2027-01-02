#pragma once

#include <stddef.h>
#include <stdint.h>

enum class VehicleProfile : uint8_t { Quad, Hex, Rover };
const char *vehicle_profile_name(VehicleProfile profile);
uint8_t vehicle_mav_type(VehicleProfile profile);

struct PilotPreview {
	VehicleProfile profile;
	int16_t x, y, z, yaw; /* normalized per-mille; rover z is signed */
	uint32_t received, rejected;
	bool fresh;
};

/* Diagnostic-only link. No actuator interfaces or arming state. */
void control_preview_select(VehicleProfile profile);
void control_preview_link_down();
void control_preview_receive(const uint8_t *frame, size_t len, uint8_t target);
PilotPreview control_preview_status();
bool control_preview_selftest();
