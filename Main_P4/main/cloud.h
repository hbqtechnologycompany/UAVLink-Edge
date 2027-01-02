#pragma once

/*
 * Ket noi server doi bay, cung giao thuc voi Pi_CM5_DroneBridgeService:
 * dang ky mot lan -> xac thuc HMAC qua TCP -> xin cau hinh WireGuard -> MAVLink qua VPN
 * kem SESSION_HEARTBEAT (42999); video RTSP day thang len server (khong qua VPN).
 */

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t cloud_start(void);

/* Lenh console "server ..."; tra ve 0 neu thanh cong. */
int cloud_command(int argc, char **argv);

/* VPN da len: tra ve true va dia chi server trong VPN (IPv4, thu tu mang) + cong. */
bool cloud_vpn_target(uint32_t *addr, uint16_t *port);

/* Dang giu phien va VPN da bat tay. */
bool cloud_online(void);

/* Goi SESSION_HEARTBEAT da dong khung MAVLink v2; tra ve 0 neu chua co phien. buf >= 64 byte. */
size_t cloud_keepalive(uint8_t *buf, uint8_t sysid, uint8_t compid);

/* URL RTSP de day video len server; false neu chua bat server. */
bool cloud_camera_url(char *url, size_t len);

#ifdef __cplusplus
}

struct CloudInfo {
	char state[128], host[64], uuid[40], vpn_ip[20];
	bool enabled, registered;
	uint64_t session_expires; /* giay Unix, 0 neu chua co phien */
	uint16_t refresh_s;
	uint32_t refresh_count;
	const char *phase;
	uint32_t retries, retry_seconds, vpn_rtt_ms, vpn_probe_age_ms;
};
struct CloudKey {
	char key[128];
	char status[16];
	char message[160];
	char user[48];             /* nguoi dang dung ma */
	uint64_t created, expires; /* giay Unix */
};
CloudKey cloud_key();

CloudInfo cloud_info();
#endif
