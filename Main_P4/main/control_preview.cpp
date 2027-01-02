#include "control_preview.h"

#include "cloud.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
#include "mavlink/common/mavlink.h"
#pragma GCC diagnostic pop

namespace
{
constexpr uint8_t kRouterSystem = 255, kRouterComponent = 173;
constexpr int64_t kInputTimeoutUs = 250000;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
PilotPreview s_input{};
int64_t s_rx_us;

bool axes(const mavlink_manual_control_t &in, VehicleProfile profile, PilotPreview &out)
{
	const auto axis = [](int n) { return n >= -1000 && n <= 1000; };
	if (!axis(in.x) || !axis(in.y) || !axis(in.r) || in.z < 0 || in.z > 1000) { return false; }
	out.x = in.x;
	out.y = in.y;
	out.yaw = in.r;
	// QCC sends unsigned throttle with the PX4 heartbeat identity.
	out.z = profile == VehicleProfile::Rover ? 2 * in.z - 1000 : in.z;
	return true;
}

bool decode(const uint8_t *frame, size_t len, uint8_t target, mavlink_manual_control_t &axes)
{
	if (len < 12 || frame[0] != MAVLINK_STX ||
	    frame[5] != kRouterSystem || frame[6] != kRouterComponent ||
	    frame[7] != MAVLINK_MSG_ID_MANUAL_CONTROL || frame[8] || frame[9]) { return false; }
	mavlink_message_t message{}, packet{};
	mavlink_status_t parser{}, status{};
	for (size_t i = 0; i < len; ++i) {
		const auto result = mavlink_frame_char_buffer(&message, &parser, frame[i], &packet, &status);
		if (result == MAVLINK_FRAMING_OK && i + 1 == len) {
			mavlink_msg_manual_control_decode(&packet, &axes);
			return packet.msgid == MAVLINK_MSG_ID_MANUAL_CONTROL && axes.target == target;
		}
	}
	return false;
}
}

const char *vehicle_profile_name(VehicleProfile profile)
{
	switch (profile) {
	case VehicleProfile::Rover: return "rover";
	case VehicleProfile::Hex: return "hex";
	default: return "quad";
	}
}

uint8_t vehicle_mav_type(VehicleProfile profile)
{
	switch (profile) {
	case VehicleProfile::Rover: return MAV_TYPE_GROUND_ROVER;
	case VehicleProfile::Hex: return MAV_TYPE_HEXAROTOR;
	default: return MAV_TYPE_QUADROTOR;
	}
}

void control_preview_select(VehicleProfile profile)
{
	portENTER_CRITICAL(&s_lock);
	s_input = {};
	s_input.profile = profile;
	s_rx_us = 0;
	portEXIT_CRITICAL(&s_lock);
}

void control_preview_link_down()
{
	portENTER_CRITICAL(&s_lock);
	s_rx_us = 0;
	portEXIT_CRITICAL(&s_lock);
}

void control_preview_receive(const uint8_t *frame, size_t len, uint8_t target)
{
	mavlink_manual_control_t input{};
	const bool valid = decode(frame, len, target, input);
	const int64_t now = esp_timer_get_time();
	portENTER_CRITICAL(&s_lock);
	if (valid && axes(input, s_input.profile, s_input)) {
		++s_input.received;
		s_rx_us = now;
	} else {
		++s_input.rejected;
	}
	portEXIT_CRITICAL(&s_lock);
}

PilotPreview control_preview_status()
{
	portENTER_CRITICAL(&s_lock);
	auto result = s_input;
	const auto last = s_rx_us;
	portEXIT_CRITICAL(&s_lock);
	result.fresh = cloud_online() && last && esp_timer_get_time() - last <= kInputTimeoutUs;
	if (!result.fresh) { result.x = result.y = result.z = result.yaw = 0; }
	return result;
}

bool control_preview_selftest()
{
	constexpr uint8_t target = 42;
	mavlink_message_t m{};
	// Use our own TX status so the console does not race telemetry's MAVLink sequence.
	mavlink_status_t tx{};
	uint8_t frame[MAVLINK_MAX_PACKET_LEN];
	mavlink_msg_manual_control_pack_status(kRouterSystem, kRouterComponent, &tx, &m, target,
	                                      -123, 456, 500, -100, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	const auto len = mavlink_msg_to_send_buffer(frame, &m);
	mavlink_manual_control_t in{};
	PilotPreview out{};
	if (!decode(frame, len, target, in) || decode(frame, len, target + 1, in)) { return false; }
	frame[len - 1] ^= 1;
	if (decode(frame, len, target, in)) { return false; }
	if (!axes(in, VehicleProfile::Quad, out) || out.x != -123 || out.y != 456 || out.z != 500 || out.yaw != -100 ||
	    !axes(in, VehicleProfile::Hex, out) || out.z != 500 ||
	    !axes(in, VehicleProfile::Rover, out) || out.z != 0) { return false; }
	in.z = 1001;
	return !axes(in, VehicleProfile::Rover, out);
}
