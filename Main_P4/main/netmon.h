#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Do ba chang rieng biet, moi 10 giay mot diem, giu 30 phut:
 *  - Wi-Fi : song va ping toi router (ICMP).
 *  - UDP   : ping toi server qua VPN. WireGuard dong moi goi vao mot goi UDP, dung duong MAVLink di.
 *  - TCP   : ket noi day video. TCP khong mat du lieu, goi roi duoc gui lai: dem so lan gui lai.
 * Khong co task rieng: gui tu task "net", nhan ngay trong lwIP.
 */
#ifdef __cplusplus
#include "wifi_qos.h"

struct ProbeStat {
	uint16_t sent, lost;  /* mat = khong tra loi trong 1 giay */
	uint16_t rtt_ms, max_ms;
};
struct NetPoint {
	uint32_t up_s;        /* thoi diem chot, giay tu luc khoi dong */
	int8_t rssi_avg;      /* 0 = khong do duoc (mat ket noi) */
	int8_t rssi_min;
	uint8_t drops;        /* so lan roi Wi-Fi */
	uint8_t reason;       /* ma ly do lan roi cuoi */
	uint8_t offline_s;
	ProbeStat router, udp;
	uint16_t mav_fail_pm; /* goi MAVLink khong gui di duoc, phan nghin */
	uint32_t tcp_seg;     /* so goi TCP cua video */
	uint16_t tcp_fast;    /* gui lai nhanh: ben kia bao thieu goi */
	uint16_t tcp_rto;     /* gui lai vi het gio cho: nang hon, video khung lai */
	uint16_t skipped;     /* khung video bo vi mang cham */
	uint8_t reconnects;   /* so lan phai noi lai video */
};
/* Toc do tung giay, giu 5 phut: bieu do thoi gian thuc. */
struct NetSec {
	uint16_t up_kbps;     /* tong gui len: video + MAVLink */
	uint16_t ping_ms;     /* toi router; 0 = khong tra loi */
	int8_t rssi;          /* 0 = khong co song */
	uint8_t bad;          /* giay nay Wi-Fi mat ket noi hoac router khong tra loi */
};
struct NetNow {
	NetSec sec;
	uint16_t video_kbps, mav_up, mav_down; /* mav_*: goi/giay */
	uint32_t mav_sent, mav_fail, mav_recv; /* tong tu luc bat */
	WifiQos qos;
	uint32_t mav_send_slow;
	uint32_t vpn_ms;
	bool router_missed, vpn_missed;
};
constexpr int kNetSecs = 300;
int netmon_seconds(NetSec *out, int max); /* cu truoc */
NetNow netmon_now();
struct VpnProbe { uint64_t reply_us; uint32_t rtt_ms; };
VpnProbe netmon_vpn_probe();

constexpr int kNetPointS = 10;
constexpr int kNetPoints = 180;
/* Chep lich su (cu truoc) vao out, tra ve so phan tu. */
int netmon_read(NetPoint *out, int max);
uint32_t netmon_count(); /* tong so diem da chot: tang la co diem moi */

extern "C" {
#endif
/* Task "net" goi. */
void netmon_tick(void); /* moi giay mot lan */
void netmon_disconnected(int reason);
#ifdef __cplusplus
}
#endif
