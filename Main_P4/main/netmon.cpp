#include "netmon.h"
#include "control_preview.h"

#include "camera.h"
#include "cloud.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip4.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/raw.h"
#include "lwip/tcpip.h"
#include "rtsp.h"
#include "telemetry.h"

namespace
{
constexpr int kRssiS = 2;
constexpr uint16_t kIcmpId = 0x5534;
constexpr size_t kPing = sizeof(icmp_echo_hdr) + 32;

struct Probe {
	uint32_t last_ms; /* lan tra loi gan nhat; 0 = giay vua roi khong tra loi */
	uint16_t seq;
	bool waiting, missed;
	int64_t sent_us;
	uint64_t reply_us;
	uint32_t reply_ms;
	uint32_t target;
	uint32_t got, lost, rtt_sum, rtt_max;
};
struct Acc {
	int rssi_sum, rssi_n, rssi_min;
	uint32_t drops, reason, offline_s;
	bool no_session; /* co luc chua noi server: loi gui MAVLink khi do khong tinh */
};
struct Totals {
	uint32_t mav_sent, mav_fail, tcp_bytes, tcp_fast, tcp_rto, skipped, connects;
};

Probe s_probe[2]; /* 0: router, 1: server qua VPN. Chi dung trong khoa lwIP */
raw_pcb *s_raw;
NetPoint *s_hist; /* PSRAM: RAM noi luc khoi dong rat chat */
uint32_t s_count;
Acc s_acc;
NetSec *s_sec; /* PSRAM */
uint32_t s_sec_count;
NetNow s_now;
int s_rssi;
Totals s_base;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t s_tcp_fast, s_tcp_rto; /* lwIP tang trong khoa cua no */

/* Goi trong lwIP khi co goi ICMP toi: do duoc dung thoi diem, khong can task cho. */
u8_t on_icmp(void *, raw_pcb *, pbuf *p, const ip_addr_t *from)
{
	const uint16_t ip_len = p->len >= sizeof(ip_hdr) ? IPH_HL_BYTES((const ip_hdr *)p->payload) : 0;
	if (!ip_len || p->len < ip_len + sizeof(icmp_echo_hdr)) { return 0; }
	const icmp_echo_hdr *e = (const icmp_echo_hdr *)((const uint8_t *)p->payload + ip_len);
	const uint16_t i = lwip_ntohs(e->id) - kIcmpId;
	if (ICMPH_TYPE(e) != ICMP_ER || i > 1) { return 0; }
	Probe &q = s_probe[i];
	if (q.waiting && ip_addr_get_ip4_u32(from) == q.target && lwip_ntohs(e->seqno) == q.seq) {
		q.reply_us = esp_timer_get_time();
		const uint32_t ms = (q.reply_us - q.sent_us) / 1000;
		q.reply_ms = ms;
		q.waiting = false;
		q.last_ms = ms ? ms : 1;
		q.got++;
		q.rtt_sum += ms;
		if (ms > q.rtt_max) { q.rtt_max = ms; }
	}
	pbuf_free(p);
	return 1;
}

/* Trong khoa lwIP. via = nullptr: di theo bang dinh tuyen (VPN). */
void probe_send(int i, uint32_t addr, netif *via)
{
	Probe &q = s_probe[i];
	const bool same_target = q.target == addr;
	q.missed = same_target && q.waiting && q.reply_us != 0;
	if (q.waiting) {
		q.lost++;
		q.waiting = false;
		q.last_ms = 0;
	}
	if (!same_target) {
		q.last_ms = q.reply_ms = 0;
		q.reply_us = 0;
		q.target = addr;
	}
	if (!addr) { return; }
	pbuf *p = pbuf_alloc(PBUF_IP, kPing, PBUF_RAM);
	if (!p) { return; }
	memset(p->payload, 0, kPing);
	icmp_echo_hdr *e = (icmp_echo_hdr *)p->payload;
	ICMPH_TYPE_SET(e, ICMP_ECHO);
	e->id = lwip_htons(kIcmpId + i);
	e->seqno = lwip_htons(++q.seq);
	e->chksum = inet_chksum(e, kPing);
	ip_addr_t to = {};
	ip_addr_set_ip4_u32(&to, addr);
	q.sent_us = esp_timer_get_time();
	q.waiting = true;
	if (via) { raw_sendto_if_src(s_raw, p, &to, via, netif_ip_addr4(via)); }
	else { raw_sendto(s_raw, p, &to); }
	pbuf_free(p);
}

void probe_tick()
{
	esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
	esp_netif_ip_info_t ip = {};
	if (!sta || esp_netif_get_ip_info(sta, &ip) != ESP_OK || !ip.ip.addr) { ip.gw.addr = 0; }
	uint32_t vpn = 0;
	uint16_t port;
	if (!cloud_vpn_target(&vpn, &port)) { vpn = 0; }

	LOCK_TCPIP_CORE();
	if (!s_raw) {
		s_raw = raw_new(IP_PROTO_ICMP);
		if (s_raw) { raw_recv(s_raw, on_icmp, nullptr); }
	}
	if (s_raw) {
		probe_send(0, ip.gw.addr, ip.gw.addr ? (netif *)esp_netif_get_netif_impl(sta) : nullptr);
		probe_send(1, vpn, nullptr);
	}
	UNLOCK_TCPIP_CORE();
}

ProbeStat probe_stat(const Probe &q)
{
	ProbeStat s = {};
	s.sent = q.got + q.lost;
	s.lost = q.lost;
	s.rtt_ms = q.got ? q.rtt_sum / q.got : 0;
	s.max_ms = q.rtt_max;
	return s;
}

Totals totals()
{
	Totals t = {};
	MavStat st[16];
	float rate, bps;
	const int n = telemetry_stats(st, 16, &rate, &bps);
	for (int i = 0; i < n; i++) {
		t.mav_sent += st[i].sent;
		t.mav_fail += st[i].failed;
	}
	const CameraInfo c = camera_info();
	t.skipped = c.skipped;
	t.connects = c.connects;
	t.tcp_bytes = rtsp_tcp_bytes();
	t.tcp_fast = s_tcp_fast;
	t.tcp_rto = s_tcp_rto;
	return t;
}

/* Chot diem dang do, bat dau dem lai. */
NetPoint make_point()
{
	NetPoint m = {};
	const Totals t = totals();
	LOCK_TCPIP_CORE();
	m.router = probe_stat(s_probe[0]);
	m.udp = probe_stat(s_probe[1]);
	for (Probe &q : s_probe) { q.got = q.lost = q.rtt_sum = q.rtt_max = 0; }
	UNLOCK_TCPIP_CORE();

	portENTER_CRITICAL(&s_lock);
	const Acc a = s_acc;
	const Totals b = s_base;
	s_acc = {};
	s_base = t;
	portEXIT_CRITICAL(&s_lock);

	m.up_s = esp_timer_get_time() / 1000000;
	if (a.rssi_n) {
		m.rssi_avg = a.rssi_sum / a.rssi_n;
		m.rssi_min = a.rssi_min;
	}
	m.drops = a.drops > 255 ? 255 : a.drops;
	m.reason = a.reason;
	m.offline_s = a.offline_s;
	const uint32_t sent = t.mav_sent - b.mav_sent, fail = t.mav_fail - b.mav_fail;
	m.mav_fail_pm = !a.no_session && sent + fail ? fail * 1000 / (sent + fail) : 0;
	m.tcp_seg = (t.tcp_bytes - b.tcp_bytes + TCP_MSS - 1) / TCP_MSS;
	m.tcp_fast = t.tcp_fast - b.tcp_fast;
	m.tcp_rto = t.tcp_rto - b.tcp_rto;
	m.skipped = t.skipped - b.skipped;
	m.reconnects = b.connects ? t.connects - b.connects : 0; /* lan noi dau tien khong phai noi lai */
	return m;
}

/* Mot giay: tru hai lan doc bo dem tong. */
void second_tick()
{
	static Totals last;
	static WifiQosPolicy policy;
	static uint32_t last_slow, last_skip;
	static uint32_t last_recv;
	const Totals t = totals();
	uint32_t recv = 0;
	MavStat none[1];
	telemetry_down(none, 1, &recv);
	float rate = 0.f, bps = 0.f;
	telemetry_stats(none, 1, &rate, &bps);

	NetNow n = {};
	n.video_kbps = (t.tcp_bytes - last.tcp_bytes) / 125;
	n.mav_up = t.mav_sent - last.mav_sent;
	n.mav_down = recv - last_recv;
	n.mav_sent = t.mav_sent;
	n.mav_fail = t.mav_fail;
	n.mav_recv = recv;
	n.sec.up_kbps = n.video_kbps + (uint32_t)(bps / 125.f);
	n.sec.rssi = s_rssi;
	const auto cam = camera_info();
	esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
	const bool wifi = sta && esp_netif_is_netif_up(sta) && esp_netif_get_default_netif() == sta;
	LOCK_TCPIP_CORE();
	n.sec.ping_ms = s_probe[0].last_ms;
	n.vpn_ms = s_probe[1].last_ms;
	n.router_missed = s_probe[0].missed;
	n.vpn_missed = s_probe[1].missed;
	UNLOCK_TCPIP_CORE();
	n.sec.bad = !s_rssi || !n.sec.ping_ms;
	n.mav_send_slow = telemetry_slow_sends();
	const bool busy = cam.streaming && (t.skipped - last_skip >= 3 ||
	                  (cam.target_fps && cam.send_ms * cam.target_fps >= 700.f));
	const bool stalled = t.tcp_rto != last.tcp_rto ||
	                     (cam.streaming && cam.stream_fps < 20 && cam.stream_fps < cam.target_fps - 2);
	const auto profile = control_preview_status().profile;
	const bool drone = profile == VehicleProfile::Quad || profile == VehicleProfile::Hex;
	n.qos = policy.update({wifi, n.sec.ping_ms, n.vpn_ms, n.router_missed, n.vpn_missed, t.mav_fail - last.mav_fail,
	                       n.mav_send_slow - last_slow, busy, stalled, drone});
	last_slow = n.mav_send_slow;
	last_skip = t.skipped;
	last = t;
	last_recv = recv;

	portENTER_CRITICAL(&s_lock);
	s_now = n;
	/* Truoc khi vao mang lan dau thi chua goi la chap chon. */
	if (s_sec && (s_sec_count || !n.sec.bad)) { s_sec[s_sec_count++ % kNetSecs] = n.sec; }
	portEXIT_CRITICAL(&s_lock);
}

bool is_video(const tcp_pcb *pcb) { return pcb->remote_port == kRtspPort || pcb->local_port == kRtspPort; }
} // namespace

/* lwIP goi hai ham nay moi khi TCP phai gui lai (CMake: -Wl,--wrap). Chi dem ket noi video. */
extern "C" {
void __real_tcp_rexmit_fast(struct tcp_pcb *pcb);
err_t __real_tcp_rexmit_rto_prepare(struct tcp_pcb *pcb);

void __wrap_tcp_rexmit_fast(struct tcp_pcb *pcb)
{
	const uint8_t before = pcb->nrtx;
	__real_tcp_rexmit_fast(pcb);
	if (pcb->nrtx != before && is_video(pcb)) { s_tcp_fast = s_tcp_fast + 1; }
}

err_t __wrap_tcp_rexmit_rto_prepare(struct tcp_pcb *pcb)
{
	const err_t err = __real_tcp_rexmit_rto_prepare(pcb);
	if (err == ERR_OK && is_video(pcb)) { s_tcp_rto = s_tcp_rto + 1; }
	return err;
}
}

void netmon_disconnected(int reason)
{
	portENTER_CRITICAL(&s_lock);
	s_rssi = 0;
	s_now.sec.rssi = 0;
	s_now.sec.bad = true;
	s_acc.drops++;
	s_acc.reason = reason;
	portEXIT_CRITICAL(&s_lock);
}

void netmon_tick()
{
	static uint32_t n;
	if (!s_hist) { s_hist = (NetPoint *)heap_caps_calloc(kNetPoints, sizeof(NetPoint), MALLOC_CAP_SPIRAM); }
	if (!s_sec) { s_sec = (NetSec *)heap_caps_calloc(kNetSecs, sizeof(NetSec), MALLOC_CAP_SPIRAM); }
	probe_tick();
	second_tick(); // QoS and current counters remain available even without the history buffer.
	if (!cloud_online()) { s_acc.no_session = true; }
	if (++n % kNetPointS == 0 && s_hist) {
		const NetPoint m = make_point();
		portENTER_CRITICAL(&s_lock);
		s_hist[s_count++ % kNetPoints] = m;
		portEXIT_CRITICAL(&s_lock);
	}
	if (n % kRssiS != 0) { return; }
	wifi_ap_record_t ap = {};
	const bool linked = esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.rssi != 0;
	s_rssi = linked ? ap.rssi : 0;
	portENTER_CRITICAL(&s_lock);
	if (linked) {
		s_acc.rssi_sum += ap.rssi;
		s_acc.rssi_min = s_acc.rssi_n && s_acc.rssi_min < ap.rssi ? s_acc.rssi_min : ap.rssi;
		s_acc.rssi_n++;
	} else {
		s_acc.offline_s += kRssiS;
	}
	portEXIT_CRITICAL(&s_lock);
}

int netmon_read(NetPoint *out, int max)
{
	if (max < 1 || !s_hist) { return 0; }
	portENTER_CRITICAL(&s_lock);
	uint32_t have = s_count < kNetPoints ? s_count : kNetPoints;
	if (have > (uint32_t)max) { have = max; }
	for (uint32_t i = 0; i < have; i++) { out[i] = s_hist[(s_count - have + i) % kNetPoints]; }
	portEXIT_CRITICAL(&s_lock);
	return have;
}

uint32_t netmon_count() { return s_count; }

int netmon_seconds(NetSec *out, int max)
{
	if (!s_sec) { return 0; }
	portENTER_CRITICAL(&s_lock);
	uint32_t have = s_sec_count < kNetSecs ? s_sec_count : kNetSecs;
	if (have > (uint32_t)max) { have = max; }
	for (uint32_t i = 0; i < have; i++) { out[i] = s_sec[(s_sec_count - have + i) % kNetSecs]; }
	portEXIT_CRITICAL(&s_lock);
	return have;
}

NetNow netmon_now()
{
	portENTER_CRITICAL(&s_lock);
	const NetNow n = s_now;
	portEXIT_CRITICAL(&s_lock);
	return n;
}

VpnProbe netmon_vpn_probe()
{
	LOCK_TCPIP_CORE();
	const VpnProbe result = {s_probe[1].reply_us, s_probe[1].reply_ms};
	UNLOCK_TCPIP_CORE();
	return result;
}
