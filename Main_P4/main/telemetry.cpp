#include "telemetry.h"

#include <algorithm>
#include <fcntl.h>
#include "camctl.h"

#include <math.h>
#include <string.h>

#include "cloud.h"
#include "control_preview.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "estimator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gnss.h"
#include "imu.h"
#include "lwip/sockets.h"
#include "mission_service.h"
#include "netmon.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
#include "mavlink/common/mavlink.h"
#pragma GCC diagnostic pop
#include "sdkconfig.h"
#include "settings.h"
#include "vibration.h"

static const char *TAG = "telemetry";

namespace
{
int s_sock = -1;

constexpr int kMaxTypes = 16;
MavStat s_stat[kMaxTypes];
int s_types;
MavStat s_down[kMaxTypes]; /* sent = so goi da nhan */
int s_down_types;
uint32_t s_down_count;
uint32_t s_count, s_bytes;
uint32_t s_slow_sends;
float s_msg_rate, s_byte_rate;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

void count(uint32_t id, size_t len, bool ok, int64_t started)
{
	const bool slow = esp_timer_get_time() - started >= 6000;
	portENTER_CRITICAL(&s_lock);
	int i = 0;
	while (i < s_types && s_stat[i].id != id) { i++; }
	if (i == s_types && s_types < kMaxTypes) { s_stat[s_types++] = {id, 0, 0}; }
	if (i < s_types) { (ok ? s_stat[i].sent : s_stat[i].failed)++; }
	if (slow) { ++s_slow_sends; }
	if (ok) {
		s_count++;
		s_bytes += len;
	}
	portEXIT_CRITICAL(&s_lock);
}

bool tx(const uint8_t *buf, size_t len, const sockaddr_in &to)
{
	return sendto(s_sock, buf, len, MSG_DONTWAIT, (const sockaddr *)&to, sizeof(to)) == (int)len;
}

/* Goi da dong khung san (status camera). */
void send_to_server(uint32_t id, const uint8_t *buf, size_t len)
{
	sockaddr_in to = {};
	to.sin_family = AF_INET;
	uint16_t port;
	if (!len || !cloud_vpn_target(&to.sin_addr.s_addr, &port)) { return; }
	to.sin_port = htons(port);
	const int64_t started = esp_timer_get_time();
	count(id, len, tx(buf, len, to), started);
}

/*
 * Drain server MAVLink with a bounded budget. Dispatch outside the statistics lock.
 */
void receive()
{
	static uint8_t buf[600];
	uint32_t server;
	uint16_t port;
	if (!cloud_vpn_target(&server, &port)) { server = 0; }
	const bool online = cloud_online();
	if (!online) { control_preview_link_down(); }
	for (int i = 0; i < 16; i++) { /* moi luot co gioi han: khong de ben kia giu task */
		sockaddr_in from = {};
		socklen_t from_len = sizeof(from);
		const int n = recvfrom(s_sock, buf, sizeof(buf), MSG_DONTWAIT, (sockaddr *)&from, &from_len);
		if (n <= 0) { return; }
		if (!server || from.sin_addr.s_addr != server) { continue; }
		const uint8_t *command = nullptr;
		size_t command_len = 0;
		const uint8_t *manual = nullptr;
		size_t manual_len = 0;
		for (int at = 0; at < n;) {
			uint32_t id;
			int len;
			if (buf[at] == 0xFD && at + 12 <= n) {
				id = buf[at + 7] | buf[at + 8] << 8 | buf[at + 9] << 16;
				len = 12 + buf[at + 1] + (buf[at + 2] & 1 ? 13 : 0);
			} else if (buf[at] == 0xFE && at + 8 <= n) {
				id = buf[at + 5];
				len = 8 + buf[at + 1];
			} else {
				break;
			}
			if (len > n - at) { break; }
			portENTER_CRITICAL(&s_lock);
			int k = 0;
			while (k < s_down_types && s_down[k].id != id) { k++; }
			if (k == s_down_types && s_down_types < kMaxTypes) { s_down[s_down_types++] = {id, 0, 0}; }
			if (k < s_down_types) { s_down[k].sent++; }
			s_down_count++;
			portEXIT_CRITICAL(&s_lock);
			if (id == kCamControlId) {
				command = buf + at;
				command_len = len;
			} else if (id == MAVLINK_MSG_ID_MANUAL_CONTROL) {
				manual = buf + at;
				manual_len = len;
			} else if (online) {
				mission_enqueue(buf + at, len);
			}
			at += len;
		}
		if (manual && cloud_online()) { control_preview_receive(manual, manual_len, CONFIG_UAVLINK_MAV_SYSID); }
		if (command) {
			uint8_t out[kCamFrameMax];
			send_to_server(kCamStatusId, out, camctl_command(command, command_len, CONFIG_UAVLINK_MAV_SYSID, out));
		}
	}
}

void send_mission_replies(uint8_t sys, uint8_t comp)
{
	mavlink_message_t m;
	for (unsigned i = 0; i < 2 && mission_pop(m); ++i) {
		if (!cloud_online()) { continue; }
		const auto *entry = mavlink_get_msg_entry(m.msgid);
		if (!entry) { continue; }
		// Finalize on the same MAVLink TX channel as the heartbeat and sensor frames.
		mavlink_finalize_message(&m, sys, comp, entry->min_msg_len, entry->max_msg_len, entry->crc_extra);
		uint8_t frame[MAVLINK_MAX_PACKET_LEN];
		const uint16_t len = mavlink_msg_to_send_buffer(frame, &m);
		send_to_server(m.msgid, frame, len);
	}
}

/* Gui toi dich da cau hinh, hoac broadcast theo subnet tren tung giao dien dang co IP. */
void send(const mavlink_message_t &msg)
{
	uint8_t buf[MAVLINK_MAX_PACKET_LEN];
	const uint16_t len = mavlink_msg_to_send_buffer(buf, &msg);
	char host[40];
	uint16_t port;
	settings_get_output(host, sizeof(host), &port);

	sockaddr_in to = {};
	to.sin_family = AF_INET;
	to.sin_port = htons(port);
	/* Cung mot socket voi SESSION_HEARTBEAT: server nhan dien thiet bi theo IP:cong nguon. */
	sockaddr_in vpn = {};
	vpn.sin_family = AF_INET;
	uint16_t vpn_port;
	if (cloud_vpn_target(&vpn.sin_addr.s_addr, &vpn_port)) {
		vpn.sin_port = htons(vpn_port);
		const int64_t started = esp_timer_get_time();
		count(msg.msgid, len, tx(buf, len, vpn), started);
	}
	const bool local = vpn.sin_port == 0; /* chua co VPN: dem goi ra mang noi bo; chua co mang thi khong tinh la loi */
	const int64_t started = esp_timer_get_time();
	bool ok = false;
	if (host[0] != '\0') {
		if (!inet_aton(host, &to.sin_addr)) { return; }
		if (!local && to.sin_addr.s_addr == vpn.sin_addr.s_addr && to.sin_port == vpn.sin_port) { return; }
		ok = tx(buf, len, to);
		if (local) { count(msg.msgid, len, ok, started); }
		return;
	}
	const char *const interfaces[] = {"WIFI_STA_DEF", "ETH_DEF"};
	bool attempted = false;
	for (const char *key : interfaces) {
		esp_netif_t *n = esp_netif_get_handle_from_ifkey(key);
		esp_netif_ip_info_t ip;
		if (!n || !esp_netif_is_netif_up(n) || esp_netif_get_ip_info(n, &ip) != ESP_OK || ip.ip.addr == 0
		    || ip.netmask.addr == 0) {
			continue;
		}
		attempted = true;
		to.sin_addr.s_addr = ip.ip.addr | ~ip.netmask.addr;
		if (tx(buf, len, to)) { ok = true; }
	}
	if (local && attempted) { count(msg.msgid, len, ok, started); }
}

void send_keepalive(uint8_t sys, uint8_t comp)
{
	sockaddr_in to = {};
	to.sin_family = AF_INET;
	uint16_t port;
	uint8_t buf[64];
	if (!cloud_vpn_target(&to.sin_addr.s_addr, &port)) { return; }
	const size_t len = cloud_keepalive(buf, sys, comp);
	to.sin_port = htons(port);
	if (len) {
		const int64_t started = esp_timer_get_time();
		count(42999, len, tx(buf, len, to), started);
	}
}

void task(void *arg)
{
	const uint8_t sys = CONFIG_UAVLINK_MAV_SYSID;
	const uint8_t comp = MAV_COMP_ID_AUTOPILOT1; /* GCS chi coi la may bay khi la autopilot */
	mavlink_message_t m;
	TickType_t wake = xTaskGetTickCount();
	MavRate rate = MavRate::High;

	for (uint32_t n = 0;; n++) {
		if (!xTaskDelayUntil(&wake, pdMS_TO_TICKS(kMavTickMs))) { wake = xTaskGetTickCount(); }
		if (n % 2 == 0) { /* Keep the receive poll at 50 Hz. */
			receive();
			send_mission_replies(sys, comp);
		}
		const unsigned phase = n % kMavTicksPerSecond;
		if (phase == 0) { rate = netmon_now().qos.rate; }
		if (phase == 20) { send_keepalive(sys, comp); }
		if (phase == 40) {
			uint8_t out[kCamFrameMax];
			send_to_server(kCamStatusId, out, camctl_status(out, sys));
		}
		if (n % (2 * kMavTicksPerSecond) == 2 * kMavTicksPerSecond - 1) {
			portENTER_CRITICAL(&s_lock);
			s_msg_rate = s_count / 2.f;
			s_byte_rate = s_bytes / 2.f;
			s_count = s_bytes = 0;
			portEXIT_CRITICAL(&s_lock);
		}
		const int slot = mav_sensor_slot(rate, phase);
		const bool gps_due = phase % (kMavTicksPerSecond / 2) == 8;
		if (slot < 0 && !gps_due && phase != 0 && phase != 50) { continue; }
		const EstimatorState s = estimator_state();
		const bool valid = s.time_us != 0 && (uint64_t)esp_timer_get_time() - s.time_us < 200000;
		const uint32_t ms = s.time_us / 1000;
		if (phase == 0) {
			const auto profile = control_preview_status().profile;
			mavlink_msg_heartbeat_pack(sys, comp, &m, vehicle_mav_type(profile), MAV_AUTOPILOT_PX4, 0, 0,
			                           valid && s.tilt_ok ? MAV_STATE_ACTIVE : MAV_STATE_BOOT);
			send(m);
			/* Chi bao cam bien that co; khong co pin nen de gia tri "khong biet". */
			const uint32_t sensors = MAV_SYS_STATUS_SENSOR_3D_GYRO | MAV_SYS_STATUS_SENSOR_3D_ACCEL |
			                         MAV_SYS_STATUS_SENSOR_3D_MAG | MAV_SYS_STATUS_SENSOR_ABSOLUTE_PRESSURE;
			mavlink_msg_sys_status_pack(sys, comp, &m, sensors, sensors, valid ? sensors : 0, 0, UINT16_MAX, -1,
			                            -1, 0, 0, 0, 0, 0, 0, 0, 0, 0);
			send(m);
		}
		if (!valid) { continue; }

		/* Spread sensor messages over separate slots. Pack only when due
		 * so a rate change does not create artificial MAVLink sequence gaps. */
		switch (slot) {
		case 0:
			mavlink_msg_attitude_pack(sys, comp, &m, ms, s.rpy[0], s.rpy[1], s.rpy[2], s.rate[0], s.rate[1], s.rate[2]);
			send(m);
			break;
		case 1: {
			const float offset_q[4] = {};
			mavlink_msg_attitude_quaternion_pack(sys, comp, &m, ms, s.q[0], s.q[1], s.q[2], s.q[3],
			                                     s.rate[0], s.rate[1], s.rate[2], offset_q);
			send(m);
			break;
		}
		case 2:
			/* fields_updated: accel, gyro, mag, ap suat, do cao ap suat, nhiet do. */
			mavlink_msg_highres_imu_pack(sys, comp, &m, s.time_us, s.accel[0], s.accel[1], s.accel[2],
			                             s.rate[0], s.rate[1], s.rate[2], s.mag[0], s.mag[1], s.mag[2],
			                             s.pressure_pa / 100.f, 0.f, s.pressure_alt, s.temperature,
			                             0x1BFF, s.primary);
			send(m);
			break;
		case 3: {
			const float alt = -s.pos[2];
			mavlink_msg_altitude_pack(sys, comp, &m, s.time_us, s.pressure_alt, s.pressure_alt, alt, alt, NAN, NAN);
			send(m);
			break;
		}
		}
		if (gps_due && s.tilt_ok) { // GPS telemetry at 2 Hz, outside the EKF task
			const auto gps = gnss_info();
			if (gps.nav.valid && gps.estimate == EstimatePhase::Navigation) {
				const auto &nav = gps.nav;
				const uint16_t yaw = s.yaw_ok
					? uint16_t(lroundf(s.rpy[2]*18000.f/(float)M_PI + 36000.f) % 36000)
					: UINT16_MAX;
				const auto speed_cms = [](float v) { return int16_t(std::clamp(lroundf(v*100.f), -32768L, 32767L)); };
				const int32_t relative_mm = s.baro_used ? lroundf(-s.pos[2]*1000.f) : INT32_MAX;
				mavlink_msg_global_position_int_pack(sys, comp, &m, ms, nav.lat, nav.lon, nav.fix.altitude_mm,
				                                    relative_mm, speed_cms(nav.vn), speed_cms(nav.ve),
				                                    speed_cms(s.baro_used ? s.vel[2] : nav.fix.vd), yaw);
				send(m);
				if (s.baro_used) {
					mavlink_msg_local_position_ned_pack(sys, comp, &m, ms, nav.north, nav.east,
					                                   s.pos[2], nav.vn, nav.ve, s.vel[2]);
					send(m);
				}
			}
		}
		if (phase == 50) { /* 1 Hz */
			const ImuInfo a = imu_info(0), b = imu_info(1);
			const auto &imu = s.primary == 0 ? a : b;
			mavlink_msg_vibration_pack(sys, comp, &m, s.time_us, imu.vibration[0], imu.vibration[1],
			                           imu.vibration[2], a.clipping, b.clipping, 0);
			send(m);
			const VibrationInfo v = vibration_info();
			if (v.present) {
				const float rms = sqrtf(v.rms[0] * v.rms[0] + v.rms[1] * v.rms[1] + v.rms[2] * v.rms[2]);
				mavlink_msg_named_value_float_pack(sys, comp, &m, ms, "iisRMS", rms);
				send(m);
			}
		}
	}
}
} // namespace

int telemetry_stats(MavStat *out, int max, float *msg_per_s, float *bytes_per_s)
{
	portENTER_CRITICAL(&s_lock);
	const int n = s_types < max ? s_types : max;
	for (int i = 0; i < n; i++) { out[i] = s_stat[i]; }
	*msg_per_s = s_msg_rate;
	*bytes_per_s = s_byte_rate;
	portEXIT_CRITICAL(&s_lock);
	return n;
}

int telemetry_down(MavStat *out, int max, uint32_t *total)
{
	portENTER_CRITICAL(&s_lock);
	const int n = s_down_types < max ? s_down_types : max;
	for (int i = 0; i < n; i++) { out[i] = s_down[i]; }
	*total = s_down_count;
	portEXIT_CRITICAL(&s_lock);
	return n;
}

uint32_t telemetry_slow_sends()
{
	portENTER_CRITICAL(&s_lock);
	const uint32_t slow = s_slow_sends;
	portEXIT_CRITICAL(&s_lock);
	return slow;
}

esp_err_t telemetry_start(void)
{
	s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s_sock < 0) { return ESP_FAIL; }
	const int flags = fcntl(s_sock, F_GETFL, 0);
	if (flags < 0 || fcntl(s_sock, F_SETFL, flags | O_NONBLOCK) < 0) {
		close(s_sock);
		s_sock = -1;
		return ESP_FAIL;
	}
	const int yes = 1;
	setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
	/* Direct Wi-Fi packets can use WMM VI. VPN packets use the tunnel's outer TOS. */
	const int tos = 4 << 5;
	if (setsockopt(s_sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0) {
		ESP_LOGW(TAG, "IP_TOS unavailable for MAVLink");
	}
	ESP_LOGI(TAG, "MAVLink UDP, sysid %d", CONFIG_UAVLINK_MAV_SYSID);
	const esp_err_t mission_err = mission_start();
	if (mission_err != ESP_OK) { ESP_LOGW(TAG, "Mission: %s", esp_err_to_name(mission_err)); }
	return xTaskCreatePinnedToCore(task, "telemetry", 6144, nullptr, 6, nullptr, 0) == pdPASS ? ESP_OK
	       : ESP_ERR_NO_MEM;
}
