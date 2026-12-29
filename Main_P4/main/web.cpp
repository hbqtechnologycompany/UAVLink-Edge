#include "web.h"

#include <math.h>

#include <cmath>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ble_app.h"
#include "camera.h"
#include "cloud.h"
#include "cmdout.h"
#include "console.h"
#include "env_sensors.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "estimator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "imu.h"
#include "lwip/sockets.h"
#include "net_eth.h"
#include "net_wifi.h"
#include "netmon.h"
#include "orient.h"
#include "settings.h"
#include "telemetry.h"
#include "vibration.h"

/*
 * Web server mot task. Moi trang la file tinh da nen gzip trong flash, gui thang tu flash.
 * So lieu truc tiep: mot luong /api/live moi may (Server-Sent Events), board tu day: IMU 10 lan/giay
 * (bang nhip MAVLink len server), trang thai 1 lan/giay, chat luong mang 10 giay/lan.
 * Toi da kMaxDevices may xem cung luc; may im lang qua kIdleUs thi mat cho va bi dong socket.
 */

/* Trang da nen (CMakeLists.txt tao luc build). */
#define ASSET(sym, file) \
	extern const char sym##_start[] asm("_binary_" file "_start"); \
	extern const char sym##_end[] asm("_binary_" file "_end");
ASSET(index_html, "index_html_gz")
ASSET(camera_html, "camera_html_gz")
ASSET(imu_html, "imu_html_gz")
ASSET(connect_html, "connect_html_gz")
ASSET(tokens_html, "tokens_html_gz")
ASSET(settings_html, "settings_html_gz")
ASSET(log_html, "log_html_gz")
ASSET(orient_html, "orient_html_gz")
ASSET(logo_png, "logo_png")

namespace
{
static const char *TAG = "web";
constexpr int kMaxDevices = 3;
constexpr int kMaxSockets = 7; /* trinh duyet mo vai ket noi moi may; day thi dong cai cu nhat */
constexpr int64_t kIdleUs = 30 * 1000000LL;
constexpr size_t kOutSize = 4096;
constexpr size_t kApiSize = 24 * 1024;
constexpr int kPushMs = 100;

struct Page {
	const char *uri, *start, *end, *type;
	bool gzip;
};
constexpr char kHtml[] = "text/html; charset=utf-8";
#define PAGE(uri, sym, type, gz) {uri, sym##_start, sym##_end, type, gz}
const Page kPages[] = {
	PAGE("/", index_html, kHtml, true),
	PAGE("/index.html", index_html, kHtml, true),
	PAGE("/camera.html", camera_html, kHtml, true),
	PAGE("/imu.html", imu_html, kHtml, true),
	PAGE("/connect.html", connect_html, kHtml, true),
	PAGE("/tokens.html", tokens_html, kHtml, true),
	PAGE("/settings.html", settings_html, kHtml, true),
	PAGE("/log.html", log_html, kHtml, true),
	PAGE("/orient.html", orient_html, kHtml, true),
	PAGE("/logo.png", logo_png, "image/png", false),
};

httpd_handle_t s_server;
int s_viewers;
char *s_json; /* PSRAM; chi task httpd dung */

/* ---------- lenh: mot lenh mot luc, ket qua chep vao s_out ---------- */
struct Command {
	httpd_req_t *req;
	char line[240];
};
Command s_cmd;
SemaphoreHandle_t s_cmd_lock;
char *s_out; /* PSRAM */
size_t s_out_len;
volatile TaskHandle_t s_cmd_task;

/* Nhat ky gan nhat cho trang MAVLink Monitor: vong dem trong PSRAM. */
constexpr int kLogLines = 80;
struct LogLine {
	char text[168];
};
LogLine *s_log;
uint32_t s_log_n;
SemaphoreHandle_t s_log_lock;
vprintf_like_t s_log_next;

int log_hook(const char *fmt, va_list ap)
{
	/* Khong doi khoa: thieu mot dong tren web con hon la chan task dang ghi log. */
	if (!xPortInIsrContext() && xSemaphoreTake(s_log_lock, 0)) {
		va_list copy;
		va_copy(copy, ap);
		char *t = s_log[s_log_n % kLogLines].text;
		vsnprintf(t, sizeof(LogLine), fmt, copy);
		va_end(copy);
		if (strchr("IWE", t[0]) && t[1] == ' ' && t[2] == '(') { s_log_n++; }
		xSemaphoreGive(s_log_lock);
	}
	return s_log_next(fmt, ap);
}

/* ---------- gioi han so may xem (chi chay trong task httpd nen khong can khoa) ---------- */
struct Device {
	uint32_t ip;
	int64_t seen;
};
Device s_dev[kMaxDevices];

uint32_t peer_ip(int fd)
{
	sockaddr_storage a = {};
	socklen_t len = sizeof(a);
	if (getpeername(fd, (sockaddr *)&a, &len) != 0) { return 0; }
	if (a.ss_family == AF_INET) { return ((sockaddr_in *)&a)->sin_addr.s_addr; }
#if CONFIG_LWIP_IPV6
	uint32_t v4;
	memcpy(&v4, (const uint8_t *)&((sockaddr_in6 *)&a)->sin6_addr + 12, 4); /* ::ffff:a.b.c.d */
	return v4;
#else
	return 0;
#endif
}

/* Gui tra loi bang hai lan ghi (tieu de, noi dung). httpd_resp_send ghi tung dong tieu de thanh tung goi
 * nho, moi goi cho ben kia xac nhan: cham gap 5 lan. */
bool send_all(httpd_req_t *req, const char *p, size_t len)
{
	while (len) {
		const int n = httpd_send(req, p, len);
		if (n <= 0) { return false; }
		p += n;
		len -= n;
	}
	return true;
}

esp_err_t reply(httpd_req_t *req, const char *status, const char *type, const char *extra, const char *body, size_t len)
{
	char head[320];
	const int n = snprintf(head, sizeof(head), "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%s\r\n", status,
	                       type, (unsigned)len, extra);
	return send_all(req, head, n) && send_all(req, body, len) ? ESP_OK : ESP_FAIL;
}

bool admit(httpd_req_t *req)
{
	const uint32_t ip = peer_ip(httpd_req_to_sockfd(req));
	const int64_t now = esp_timer_get_time();
	Device *slot = nullptr;
	for (Device &d : s_dev) {
		if (d.ip == ip) { slot = &d; break; }
		if (!slot && (!d.ip || now - d.seen > kIdleUs)) { slot = &d; }
	}
	if (!slot || !ip) { return false; }
	slot->ip = ip;
	slot->seen = now;
	return true;
}

esp_err_t busy(httpd_req_t *req)
{
	static const char kText[] =
	    "<!DOCTYPE html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
	    "<meta http-equiv=refresh content=10><p style='font:16px sans-serif;padding:24px'>"
	    "Đã có 3 thiết bị đang xem board này. Đóng bớt một thiết bị, trang sẽ tự vào sau tối đa 30 giây.";
	reply(req, "503 Service Unavailable", kHtml, "Connection: close\r\n", kText, sizeof(kText) - 1);
	return ESP_FAIL; /* httpd dong socket ngay */
}

template <esp_err_t (*Handler)(httpd_req_t *)>
esp_err_t guarded(httpd_req_t *req)
{
	return admit(req) ? Handler(req) : busy(req);
}

/* Bo may im lang va dong moi socket cua no. */
void sweep(void *)
{
	const int64_t now = esp_timer_get_time();
	int used = 0;
	for (Device &d : s_dev) {
		if (d.ip && now - d.seen > kIdleUs) { d = {}; }
		used += d.ip != 0;
	}
	s_viewers = used;
	int fds[kMaxSockets];
	size_t n = kMaxSockets;
	if (httpd_get_client_list(s_server, &n, fds) != ESP_OK) { return; }
	for (size_t i = 0; i < n; i++) {
		const uint32_t ip = peer_ip(fds[i]);
		bool keep = false;
		for (const Device &d : s_dev) { keep |= d.ip && d.ip == ip; }
		if (!keep) { httpd_sess_trigger_close(s_server, fds[i]); }
	}
}

/* ---------- JSON ---------- */

/* Chuoi trong JSON: thoat dau nhay, gach cheo nguoc va ky tu dieu khien. */
const char *js(const char *s, char *out, size_t cap)
{
	size_t n = 0;
	for (; *s && n + 7 < cap; s++) {
		const unsigned char c = *s;
		if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = c; }
		else if (c < 0x20) { n += snprintf(out + n, cap - n, "\\u%04x", c); }
		else { out[n++] = c; }
	}
	out[n] = '\0';
	return out;
}

double f(float v) { return std::isfinite(v) ? (double)v : 0.0; }

size_t state_json(char *json, size_t kJson)
{
	const NetNow net = netmon_now();
	const CloudKey key = cloud_key();
	char k2[220], k3[80], k4[200];
	MavStat unused[1];
	float rate, bps;
	telemetry_stats(unused, 1, &rate, &bps); /* httpd chi co mot task */
	const EstimatorState s = estimator_state();
	const bool live = s.time_us != 0 && (uint64_t)esp_timer_get_time() - s.time_us < 500000;
	const CameraInfo cam = camera_info();
	const BaroInfo baro = env_info();
	const CloudInfo cloud = cloud_info();

	char ssid[33], pass[65], url[160];
	settings_get_wifi(ssid, sizeof(ssid), pass, sizeof(pass));
	settings_get_cam_url(url, sizeof(url));
	if (url[0] == '\0') { cloud_camera_url(url, sizeof(url)); }
	esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
	esp_netif_ip_info_t ip = {};
	if (sta) { esp_netif_get_ip_info(sta, &ip); }
	wifi_ap_record_t ap = {};
	const int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;

	char e1[200], e2[400], e3[200], e4[100];
	const double d = 180.0 / M_PI;
	const int n = snprintf(
	    json, kJson,
	    "{\"uptime\":%lld,\"ram\":%u,"
	    "\"imu\":{\"live\":%s,\"rpy\":[%.2f,%.2f,%.2f],\"gyro\":[%.3f,%.3f,%.3f],\"accel\":[%.3f,%.3f,%.3f],"
	    "\"mag\":[%.4f,%.4f,%.4f],\"alt\":%.2f,\"press\":%.1f,\"temp\":%.1f},"
	    "\"chips\":[\"%s\",\"%s\"],"
	    "\"sensors\":{\"IMU0\":%d,\"IMU1\":%d,\"IIS3DWB\":%d,\"La bàn\":%d,\"BMP581\":%d,\"ICP20100\":%d},"
	    "\"cam\":{\"ok\":%d,\"w\":%d,\"h\":%d,\"cap\":%.1f,\"fps\":%.1f,\"kbps\":%.0f,\"sendms\":%.1f,"
	    "\"skipped\":%u,\"push\":\"%s\",\"pushing\":%d,\"bitrate\":%d},"
	    "\"wifi\":{\"ssid\":\"%s\",\"ip\":\"" IPSTR "\",\"rssi\":%d,\"err\":\"%s\"},\"eth\":\"%s\","
	    "\"server\":{\"state\":\"%s\",\"host\":\"%s\",\"uuid\":\"%s\",\"on\":%d,\"registered\":%d,\"vpn\":\"%s\"},"
	    "\"key\":{\"has\":%d,\"status\":\"%s\",\"created\":%llu,\"expires\":%llu,\"user\":\"%s\",\"msg\":\"%s\"},"
	    "\"mav\":{\"rate\":%.1f,\"bps\":%.0f},\"viewers\":%d,"
	    "\"net\":{\"up\":%u,\"video\":%u,\"mav\":%u,\"down\":%u,\"sent\":%u,\"fail\":%u,\"recv\":%u,\"rssi\":%d,\"ping\":%u,\"bad\":%u}}",
	    esp_timer_get_time() / 1000000, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
	    live ? "true" : "false", f(s.rpy[0]) * d, f(s.rpy[1]) * d, f(s.rpy[2]) * d, f(s.rate[0]) * d,
	    f(s.rate[1]) * d, f(s.rate[2]) * d, f(s.accel[0]), f(s.accel[1]), f(s.accel[2]), f(s.mag[0]), f(s.mag[1]),
	    f(s.mag[2]), f(s.pressure_alt), f(s.pressure_pa) / 100.0, f(s.temperature),
	    imu_info(0).present ? imu_info(0).name : "", imu_info(1).present ? imu_info(1).name : "", imu_info(0).present,
	    imu_info(1).present, vibration_info().present, baro.mag_ok, baro.bmp581_ok, baro.icp201xx_ok, cam.present,
	    cam.width, cam.height, f(cam.capture_fps), f(cam.stream_fps), f(cam.kbps), f(cam.send_ms),
	    (unsigned)cam.skipped, js(url, e2, sizeof(e2)), cam.streaming, settings_get_cam_kbps(),
	    js(ssid, e1, sizeof(e1)), IP2STR(&ip.ip), rssi, js(net_wifi_last_error(), k4, sizeof(k4)), net_eth_ip(), js(cloud.state, e3, sizeof(e3)), js(cloud.host, e4, sizeof(e4)),
	    cloud.uuid, cloud.enabled, cloud.registered, cloud.vpn_ip, key.key[0] != '\0', key.status,
	    (unsigned long long)key.created, (unsigned long long)key.expires, js(key.user, k3, sizeof(k3)),
	    js(key.message, k2, sizeof(k2)), f(rate), f(bps), s_viewers, net.sec.up_kbps,
	    net.video_kbps, net.mav_up, net.mav_down, (unsigned)net.mav_sent, (unsigned)net.mav_fail, (unsigned)net.mav_recv,
	    net.sec.rssi, net.sec.ping_ms, net.sec.bad);
	return n < (int)kJson ? n : kJson - 1;
}

/* Noi vao cuoi bo dem, cat neu het cho. */
void put(char *out, size_t cap, size_t &at, const char *s)
{
	const size_t n = strnlen(s, cap - 1 - at);
	memcpy(out + at, s, n);
	at += n;
	out[at] = '\0';
}

/* Du lieu cho MAVLink Monitor: thong ke goi, phien dang nhap, nhat ky. */
size_t status_json(char *out, size_t cap)
{
	size_t at = 0;
	char b[400], e[340], line[sizeof(LogLine)];
	MavStat st[16];
	float rate, bps;
	const int n = telemetry_stats(st, 16, &rate, &bps);
	const CloudInfo c = cloud_info();
	snprintf(b, sizeof(b), "{\"uptime_ms\":%lld,\"rate\":%.1f,\"bps\":%.0f,\"expires\":%llu,\"refresh\":%u,\"packets\":[",
	         esp_timer_get_time() / 1000, f(rate), f(bps), (unsigned long long)c.session_expires, c.refresh_s);
	put(out, cap, at, b);
	for (int i = 0; i < n; i++) {
		snprintf(b, sizeof(b), "%s[%u,%u,%u]", i ? "," : "", (unsigned)st[i].id, (unsigned)st[i].sent, (unsigned)st[i].failed);
		put(out, cap, at, b);
	}
	put(out, cap, at, "],\"down\":[");
	uint32_t total;
	const int nd = telemetry_down(st, 16, &total);
	for (int i = 0; i < nd; i++) {
		snprintf(b, sizeof(b), "%s[%u,%u]", i ? "," : "", (unsigned)st[i].id, (unsigned)st[i].sent);
		put(out, cap, at, b);
	}
	put(out, cap, at, "],\"logs\":[");
	const uint32_t end = s_log ? s_log_n : 0;
	const uint32_t first = end > kLogLines - 1 ? end - (kLogLines - 1) : 0;
	for (uint32_t i = first; i < end; i++) {
		xSemaphoreTake(s_log_lock, portMAX_DELAY);
		memcpy(line, s_log[i % kLogLines].text, sizeof(line));
		xSemaphoreGive(s_log_lock);
		line[strcspn(line, "\r\n")] = '\0';
		snprintf(b, sizeof(b), "%s\"%s\"", i == first ? "" : ",", js(line, e, sizeof(e)));
		put(out, cap, at, b);
	}
	put(out, cap, at, "]}");
	return at;
}

/* Mot diem do ba chang; thu tu cot: xem KEYS trong web/index.html. */
size_t point_json(char *b, size_t cap, const NetPoint &m)
{
	return snprintf(b, cap, "[%u,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]", (unsigned)m.up_s, m.rssi_avg,
	                m.rssi_min, m.drops, m.reason, m.offline_s, m.router.sent, m.router.lost, m.router.rtt_ms,
	                m.router.max_ms, m.udp.sent, m.udp.lost, m.udp.rtt_ms, m.udp.max_ms, m.mav_fail_pm,
	                (unsigned)m.tcp_seg, m.tcp_fast, m.tcp_rto, m.skipped, m.reconnects);
}

size_t net_json(char *out, size_t cap)
{
	static NetPoint *hist; /* PSRAM */
	if (!hist) { hist = (NetPoint *)heap_caps_malloc(kNetPoints * sizeof(NetPoint), MALLOC_CAP_SPIRAM); }
	if (!hist) { return 0; }
	const int count = netmon_read(hist, kNetPoints);
	size_t at = 0;
	char b[200];
	snprintf(b, sizeof(b), "{\"uptime_s\":%lld,\"restarts\":%u,\"m\":[", esp_timer_get_time() / 1000000,
	         (unsigned)net_wifi_restart_count());
	put(out, cap, at, b);
	for (int i = 0; i < count; i++) {
		if (i) { put(out, cap, at, ","); }
		point_json(b, sizeof(b), hist[i]);
		put(out, cap, at, b);
	}
	put(out, cap, at, "],\"s\":[");
	static NetSec *sec; /* PSRAM */
	if (!sec) { sec = (NetSec *)heap_caps_malloc(kNetSecs * sizeof(NetSec), MALLOC_CAP_SPIRAM); }
	const int secs = sec ? netmon_seconds(sec, kNetSecs) : 0;
	for (int i = 0; i < secs; i++) {
		snprintf(b, sizeof(b), "%s[%u,%d,%u,%u]", i ? "," : "", sec[i].up_kbps, sec[i].rssi, sec[i].ping_ms, sec[i].bad);
		put(out, cap, at, b);
	}
	put(out, cap, at, "]}");
	return at;
}

/* Ma truy cap day du: de rieng, trang web khac khong doc duoc (thieu header la tu choi). */
size_t key_json(char *out, size_t cap)
{
	const CloudKey k = cloud_key();
	char e1[200], e2[220], e3[80];
	return snprintf(out, cap,
	                "{\"value\":\"%s\",\"status\":\"%s\",\"created\":%llu,\"expires\":%llu,\"user\":\"%s\",\"msg\":\"%s\"}",
	                js(k.key, e1, sizeof(e1)), k.status, (unsigned long long)k.created, (unsigned long long)k.expires,
	                js(k.user, e3, sizeof(e3)), js(k.message, e2, sizeof(e2)));
}

template <size_t (*Build)(char *, size_t)>
esp_err_t get_json(httpd_req_t *req)
{
	return reply(req, "200 OK", "application/json", "Cache-Control: no-store\r\n", s_json, Build(s_json, kApiSize));
}

/* ---------- luong truc tiep ---------- */
struct Stream {
	int fd;       /* 0 = trong */
	bool fast;    /* trang can IMU 10 Hz */
	int stuck;    /* so lan lien tiep khong ghi duoc */
};
Stream s_stream[kMaxDevices];
esp_timer_handle_t s_push_timer;
volatile bool s_push_queued;

size_t imu_event(char *b, size_t cap)
{
	const EstimatorState s = estimator_state();
	const bool live = s.time_us != 0 && (uint64_t)esp_timer_get_time() - s.time_us < 500000;
	const double d = 180.0 / M_PI;
	char o[192];
	orient_json(o, sizeof(o));
	return snprintf(b, cap,
	                "event: i\ndata: {\"or\":%s,\"a\":[%.2f,%.2f,%.2f],\"live\":%s,\"rpy\":[%.2f,%.2f,%.2f],\"alt\":%.2f,\"press\":%.1f,\"temp\":%.1f}\n\n",
	                o, f(s.accel[0]), f(s.accel[1]), f(s.accel[2]), live ? "true" : "false", f(s.rpy[0]) * d, f(s.rpy[1]) * d, f(s.rpy[2]) * d, f(s.pressure_alt),
	                f(s.pressure_pa) / 100.0, f(s.temperature));
}

/* Khong bao gio cho: may nhan khong kip thi bo lan nay, ket lau thi dong (trinh duyet tu noi lai). */
void push_to(Stream &st, const char *p, size_t len)
{
	const int n = httpd_socket_send(s_server, st.fd, p, len, MSG_DONTWAIT);
	if (n == (int)len) {
		st.stuck = 0;
		const uint32_t ip = peer_ip(st.fd);
		for (Device &d : s_dev) {
			if (d.ip == ip) { d.seen = esp_timer_get_time(); }
		}
		httpd_sess_update_lru_counter(s_server, st.fd);
	} else if (n > 0 || ++st.stuck > 30) {
		httpd_sess_trigger_close(s_server, st.fd);
		st = {};
	}
}

/* Chay trong task httpd, 10 lan/giay khi co nguoi xem. */
void push(void *)
{
	static int n;
	static uint32_t sent_points;
	s_push_queued = false;
	const bool second = ++n % (1000 / kPushMs) == 0;
	const uint32_t points = netmon_count();
	size_t len = imu_event(s_json, kApiSize);
	const size_t fast = len;
	if (second) {
		len += snprintf(s_json + len, kApiSize - len, "event: s\ndata: ");
		len += state_json(s_json + len, kApiSize - len - 4);
		len += snprintf(s_json + len, kApiSize - len, "\n\n");
	}
	if (points != sent_points) {
		sent_points = points;
		static NetPoint last[1];
		if (netmon_read(last, 1) == 1) {
			len += snprintf(s_json + len, kApiSize - len, "event: n\ndata: {\"uptime_s\":%lld,\"p\":", esp_timer_get_time() / 1000000);
			len += point_json(s_json + len, kApiSize - len, last[0]);
			len += snprintf(s_json + len, kApiSize - len, "}\n\n");
		}
	}
	for (Stream &st : s_stream) {
		if (!st.fd) { continue; }
		if (st.fast) { push_to(st, s_json, len); }
		else if (len > fast) { push_to(st, s_json + fast, len - fast); }
	}
}

void push_timer(void *)
{
	for (const Stream &st : s_stream) {
		if (st.fd && !s_push_queued) {
			s_push_queued = httpd_queue_work(s_server, push, nullptr) == ESP_OK;
			return;
		}
	}
}

esp_err_t get_live(httpd_req_t *req)
{
	const int fd = httpd_req_to_sockfd(req);
	Stream *slot = nullptr;
	for (Stream &st : s_stream) {
		if (st.fd == fd || (!slot && !st.fd)) { slot = &st; }
	}
	if (!slot) { return busy(req); }
	static const char kHead[] = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n\r\nretry: 2000\n\n";
	if (!send_all(req, kHead, sizeof(kHead) - 1)) { return ESP_FAIL; }
	/* Trang thai ngay lap tuc, khong doi nhip sau. */
	size_t len = snprintf(s_json, kApiSize, "event: s\ndata: ");
	len += state_json(s_json + len, kApiSize - len - 4);
	len += snprintf(s_json + len, kApiSize - len, "\n\n");
	if (!send_all(req, s_json, len)) { return ESP_FAIL; }
	*slot = {fd, strchr(req->uri, '?') != nullptr, 0};
	return ESP_OK;
}

esp_err_t on_open(httpd_handle_t, int fd)
{
	const int yes = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
	return ESP_OK;
}

void on_close(httpd_handle_t, int fd)
{
	for (Stream &st : s_stream) {
		if (st.fd == fd) { st = {}; }
	}
	close(fd);
}

/* Header rieng: trang web khac khong goi thay nguoi dung duoc (CORS chan truoc). */
bool own_page(httpd_req_t *req) { return httpd_req_get_hdr_value_len(req, "X-UAVLink") != 0; }

esp_err_t get_key(httpd_req_t *req)
{
	if (!own_page(req)) { return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "thieu header"); }
	return get_json<key_json>(req);
}

/* ---------- lenh ---------- */

void run_command(httpd_req_t *req)
{
	s_out_len = 0;
	s_out[0] = '\0';
	s_cmd_task = xTaskGetCurrentTaskHandle();
	console_web(s_cmd.line);
	s_cmd_task = nullptr;
	reply(req, "200 OK", "text/plain; charset=utf-8", "Cache-Control: no-store\r\n", s_out, s_out_len);
}

/* Hieu chuan keo dai toi 60 s: chay trong task tam roi tu xoa, web van tra loi binh thuong. */
void long_command(void *)
{
	run_command(s_cmd.req);
	httpd_req_async_handler_complete(s_cmd.req);
	xSemaphoreGive(s_cmd_lock);
	vTaskDelete(nullptr);
}

esp_err_t post_cmd(httpd_req_t *req)
{
	if (!own_page(req)) { return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "thieu header"); }
	if (req->content_len == 0 || req->content_len >= sizeof(s_cmd.line)) {
		return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "lenh qua dai");
	}
	if (!xSemaphoreTake(s_cmd_lock, 0)) { return httpd_resp_sendstr(req, "Dang chay lenh khac, thu lai sau"); }
	size_t got = 0;
	while (got < req->content_len) {
		const int r = httpd_req_recv(req, s_cmd.line + got, req->content_len - got);
		if (r <= 0) {
			xSemaphoreGive(s_cmd_lock);
			return ESP_FAIL;
		}
		got += r;
	}
	s_cmd.line[got] = '\0';

	if (strcmp(s_cmd.line, "reboot") == 0) {
		httpd_resp_sendstr(req, "Dang khoi dong lai");
		vTaskDelay(pdMS_TO_TICKS(300));
		esp_restart();
	}
	if ((strncmp(s_cmd.line, "cal ", 4) == 0 || strncmp(s_cmd.line, "orient ", 7) == 0) && httpd_req_async_handler_begin(req, &s_cmd.req) == ESP_OK) {
		if (xTaskCreatePinnedToCore(long_command, "cal", 6144, nullptr, 2, nullptr, 0) == pdPASS) { return ESP_OK; }
		httpd_resp_sendstr(s_cmd.req, "het RAM");
		httpd_req_async_handler_complete(s_cmd.req);
	} else {
		run_command(req);
	}
	xSemaphoreGive(s_cmd_lock);
	return ESP_OK;
}

esp_err_t get_page(httpd_req_t *req)
{
	const size_t len = strcspn(req->uri, "?#");
	for (const Page &p : kPages) {
		if (strlen(p.uri) != len || strncmp(p.uri, req->uri, len) != 0) { continue; }
		/* ETag theo ban firmware: trinh duyet da co trang thi chi tra 304, khong gui lai. */
		static char etag[20];
		if (!etag[0]) {
			char sha[17];
			esp_app_get_elf_sha256(sha, sizeof(sha));
			snprintf(etag, sizeof(etag), "\"%s\"", sha);
		}
		char have[24] = "", extra[120];
		snprintf(extra, sizeof(extra), "ETag: %s\r\nCache-Control: %s\r\n%s", etag, p.gzip ? "no-cache" : "max-age=604800",
		         p.gzip ? "Content-Encoding: gzip\r\n" : "");
		if (httpd_req_get_hdr_value_str(req, "If-None-Match", have, sizeof(have)) == ESP_OK && !strcmp(have, etag)) {
			return reply(req, "304 Not Modified", p.type, extra, "", 0);
		}
		return reply(req, "200 OK", p.type, extra, p.start, p.end - p.start);
	}
	/* Dia chi trang cu (dashboard.html, mavlink.html...) hoac go sai: ve trang chu. */
	if (len > 5 && strncmp(req->uri + len - 5, ".html", 5) == 0) {
		httpd_resp_set_status(req, "302 Found");
		httpd_resp_set_hdr(req, "Location", "/");
		return httpd_resp_send(req, nullptr, 0);
	}
	return httpd_resp_send_404(req);
}
} // namespace

int con_printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (s_cmd_task && xTaskGetCurrentTaskHandle() == s_cmd_task && s_out_len < kOutSize - 1) {
		va_list copy;
		va_copy(copy, ap);
		const int n = vsnprintf(s_out + s_out_len, kOutSize - s_out_len, fmt, copy);
		va_end(copy);
		if (n > 0) { s_out_len += (size_t)n < kOutSize - s_out_len ? (size_t)n : kOutSize - s_out_len - 1; }
	}
	const int n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

void web_log_start(void)
{
	s_log = (LogLine *)heap_caps_calloc(kLogLines, sizeof(LogLine), MALLOC_CAP_SPIRAM);
	s_log_lock = xSemaphoreCreateMutex();
	if (s_log && s_log_lock) { s_log_next = esp_log_set_vprintf(log_hook); }
}

void web_tick(void)
{
	static int n;
	if (s_server && ++n % 5 == 0) { httpd_queue_work(s_server, sweep, nullptr); }
}

esp_err_t web_start(void)
{
	ble_app_start();
	s_out = (char *)heap_caps_malloc(kOutSize, MALLOC_CAP_SPIRAM);
	s_json = (char *)heap_caps_malloc(kApiSize, MALLOC_CAP_SPIRAM);
	s_cmd_lock = xSemaphoreCreateBinary();
	if (!s_out || !s_json || !s_cmd_lock) { return ESP_ERR_NO_MEM; }
	xSemaphoreGive(s_cmd_lock);

	httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
	cfg.stack_size = 8192;
	cfg.task_priority = 3; /* duoi server, MAVLink va video: nguoi xem web khong lam cham viec chinh */
	cfg.open_fn = on_open;
	cfg.close_fn = on_close;
	cfg.max_open_sockets = kMaxSockets;
	cfg.lru_purge_enable = true;
	cfg.recv_wait_timeout = 3;
	cfg.send_wait_timeout = 3;
	cfg.uri_match_fn = httpd_uri_match_wildcard;
	httpd_handle_t server = nullptr;
	const esp_err_t err = httpd_start(&server, &cfg);
	if (err != ESP_OK) { return err; }
	const httpd_uri_t uris[] = {
		{"/api/state", HTTP_GET, guarded<get_json<state_json>>, nullptr},
		{"/api/live", HTTP_GET, guarded<get_live>, nullptr},
		{"/api/net", HTTP_GET, guarded<get_json<net_json>>, nullptr},
		{"/api/log", HTTP_GET, guarded<get_json<status_json>>, nullptr},
		{"/api/key", HTTP_GET, guarded<get_key>, nullptr},
		{"/api/cmd", HTTP_POST, guarded<post_cmd>, nullptr},
		{"/*", HTTP_GET, guarded<get_page>, nullptr},
	};
	for (const httpd_uri_t &u : uris) { httpd_register_uri_handler(server, &u); }
	s_server = server;
	esp_timer_create_args_t timer = {};
	timer.callback = push_timer;
	timer.name = "web_push";
	if (esp_timer_create(&timer, &s_push_timer) == ESP_OK) { esp_timer_start_periodic(s_push_timer, kPushMs * 1000); }
	ESP_LOGI(TAG, "web san sang, toi da %d thiet bi", kMaxDevices);
	return ESP_OK;
}
