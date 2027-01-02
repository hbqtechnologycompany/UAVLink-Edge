#include "cloud.h"

#include <atomic>
#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "camera.h"
#include "cloud_fsm.h"
#include "cmdout.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wireguard.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/dns.h"
#include "lwip/netif.h"
#include "lwip/ip4.h"
#include "lwip/tcpip.h"
#include "nvs.h"
#include "netmon.h"
#include "sodium.h"
#include "rtsp.h"
#include "tbinfo.h"

static const char *TAG = "cloud";

namespace
{
constexpr char kNs[] = "cloud";
constexpr uint16_t kAuthPort = 5770;
constexpr uint16_t kVpnMavPort = 14550;
constexpr char kVpnServer[] = "10.8.0.1";

enum Msg : uint8_t {
	AUTH_INIT = 0x01, AUTH_CHALLENGE = 0x02, AUTH_RESPONSE = 0x03, AUTH_ACK = 0x04,
	SESSION_REFRESH = 0x12, SESSION_REFRESH_ACK = 0x13,
	REGISTER_INIT = 0xA0, REGISTER_CHALLENGE = 0xA1, REGISTER_RESPONSE = 0xA2, REGISTER_ACK = 0xA3,
	VPN_REQUEST = 0xB0, VPN_ACK = 0xB1,
	KEY_REQUEST = 0x20, KEY_RESPONSE = 0x21, KEY_STATUS = 0x24, KEY_STATUS_RESP = 0x25,
	KEY_DELETE = 0x26, KEY_DELETE_ACK = 0x27,
};

struct Config {
	char host[64];
	char uuid[40];
	char shared[96]; /* shared_secret chung cua doi bay */
	char secret[96]; /* khoa rieng cap khi dang ky */
	uint8_t wg_key[32];
	bool has_key;
	uint8_t enabled;
} s_cfg;

struct Session {
	char token[96];
	uint8_t token_bin[32];
	uint64_t expires;
	uint16_t interval;
	bool valid;
} s_sess;

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
char s_state[128] = "Đang tắt";
std::atomic<bool> s_online, s_vpn_up, s_register, s_reload;
std::atomic<bool> s_tb_refresh{true};
CloudFsm::Phase s_phase = CloudFsm::Phase::Disabled;
uint32_t s_retries, s_retry_seconds, s_probe_rtt, s_probe_age = UINT32_MAX;
uint32_t s_refresh_count;
CloudKey s_key;                 /* ma truy cap co thoi han */
std::atomic<int> s_key_request; /* -2 xem, -1 xoa, >0 tao: so gio */
char s_vpn_ip[20];

wireguard_config_t s_wg_cfg;
wireguard_ctx_t s_wg_ctx;
bool s_wg_running;
struct netif *s_wg_via; /* cong mang duong ham dang di qua */
char s_wg_priv[48], s_wg_peer[48], s_wg_endpoint[64];
uint16_t s_wg_port;

void state(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void state(const char *fmt, ...)
{
	char tmp[sizeof(s_state)];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (strcmp(tmp, s_state) != 0) { ESP_LOGI(TAG, "%s", tmp); }
	portENTER_CRITICAL(&s_lock);
	memcpy(s_state, tmp, sizeof(s_state));
	portEXIT_CRITICAL(&s_lock);
}

/* ---------- NVS ---------- */

void load()
{
	Config cfg = {};
	nvs_handle_t h;
	if (nvs_open(kNs, NVS_READONLY, &h) == ESP_OK) {
		auto str = [h](const char *key, char *out, size_t cap) {
			if (nvs_get_str(h, key, out, &cap) != ESP_OK) { out[0] = '\0'; }
		};
		str("host", cfg.host, sizeof(cfg.host));
		str("uuid", cfg.uuid, sizeof(cfg.uuid));
		str("shared", cfg.shared, sizeof(cfg.shared));
		str("secret", cfg.secret, sizeof(cfg.secret));
		size_t n = sizeof(cfg.wg_key);
		cfg.has_key = nvs_get_blob(h, "wgkey", cfg.wg_key, &n) == ESP_OK && n == sizeof(cfg.wg_key);
		nvs_get_u8(h, "on", &cfg.enabled);
		nvs_close(h);
	}
	portENTER_CRITICAL(&s_lock);
	s_cfg = cfg;
	portEXIT_CRITICAL(&s_lock);
}

esp_err_t save_str(const char *key, const char *value)
{
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNs, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_str(h, key, value);
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

esp_err_t save_on(uint8_t on)
{
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNs, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_u8(h, "on", on);
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

void ensure_wg_key()
{
	if (s_cfg.has_key) { return; }
	esp_fill_random(s_cfg.wg_key, sizeof(s_cfg.wg_key));
	s_cfg.wg_key[0] &= 248;
	s_cfg.wg_key[31] = (s_cfg.wg_key[31] & 127) | 64;
	nvs_handle_t h;
	if (nvs_open(kNs, NVS_READWRITE, &h) == ESP_OK) {
		s_cfg.has_key = nvs_set_blob(h, "wgkey", s_cfg.wg_key, sizeof(s_cfg.wg_key)) == ESP_OK
		                && nvs_commit(h) == ESP_OK;
		nvs_close(h);
	}
}

/* ---------- goi tin TCP ---------- */

struct Writer {
	uint8_t buf[512];
	size_t len = 0;
	void u8(uint8_t v) { if (len < sizeof(buf)) { buf[len++] = v; } }
	void u16(uint16_t v) { u8(v & 0xFF); u8(v >> 8); }
	void u64(uint64_t v) { for (int i = 0; i < 8; i++) { u8((uint8_t)(v >> (8 * i))); } }
	void bytes(const void *p, size_t n)
	{
		u16((uint16_t)n);
		for (size_t i = 0; i < n; i++) { u8(((const uint8_t *)p)[i]); }
	}
	void str(const char *s) { bytes(s, strlen(s)); }
	bool send_to(int fd) const { return send(fd, buf, len, 0) == (int)len; }
};

/* Doc tung truong tu socket, khong phu thuoc goi TCP bi cat hay ghep. */
struct Reader {
	int fd;
	bool ok = true;
	int64_t deadline = esp_timer_get_time() + 6000000;
	void raw(void *out, size_t n)
	{
		uint8_t *p = (uint8_t *)out;
		while (ok && n > 0) {
			const int64_t left = deadline - esp_timer_get_time();
			if (left <= 0) { ok = false; break; }
			timeval wait{long(left/1000000), long(left%1000000)};
			fd_set readable;
			FD_ZERO(&readable);
			FD_SET(fd, &readable);
			if (select(fd+1, &readable, nullptr, nullptr, &wait) <= 0) { ok = false; break; }
			const int r = recv(fd, p, n, MSG_DONTWAIT);
			if (r <= 0) { ok = false; break; }
			p += r;
			n -= r;
		}
		if (!ok) { memset(p, 0, n); }
	}
	uint8_t u8() { uint8_t v = 0; raw(&v, 1); return v; }
	uint16_t u16() { uint8_t b[2] = {}; raw(b, 2); return b[0] | (b[1] << 8); }
	uint64_t u64()
	{
		uint8_t b[8] = {};
		raw(b, 8);
		uint64_t v = 0;
		for (int i = 7; i >= 0; i--) { v = (v << 8) | b[i]; }
		return v;
	}
	size_t bytes(void *out, size_t cap)
	{
		const size_t n = u16();
		if (n > cap) { ok = false; return 0; }
		raw(out, n);
		return ok ? n : 0;
	}
	void str(char *out, size_t cap)
	{
		const size_t n = bytes(out, cap - 1);
		out[n] = '\0';
	}
	bool expect(uint8_t type)
	{
		const uint8_t t = u8();
		if (ok && t != type) {
			ESP_LOGW(TAG, "goi la 0x%02x (cho 0x%02x)", t, type);
			ok = false;
		}
		return ok;
	}
};

int tcp_connect(const char *host)
{
	sockaddr_in to = {};
	to.sin_family = AF_INET;
	to.sin_port = htons(kAuthPort);
	if (!inet_aton(host, &to.sin_addr)) { return -1; }
	const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (fd < 0) { return -1; }
	const timeval tv = {4, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) { close(fd); return -1; }
	int rc = connect(fd, (sockaddr *)&to, sizeof(to));
	if (rc != 0 && errno == EINPROGRESS) {
		fd_set writable;
		FD_ZERO(&writable);
		FD_SET(fd, &writable);
		timeval wait{4, 0};
		int error = 0;
		socklen_t size = sizeof(error);
		rc = select(fd+1, nullptr, &writable, nullptr, &wait) == 1 &&
		     getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0 ? 0 : -1;
	}
	if (rc != 0 || fcntl(fd, F_SETFL, 0) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* HMAC-SHA256(key, "uuid:noncehex:timestamp"). */
void sign(const char *key, const uint8_t *nonce, size_t nonce_len, uint64_t ts, uint8_t mac[32])
{
	char msg[256];
	int n = snprintf(msg, sizeof(msg), "%s:", s_cfg.uuid);
	for (size_t i = 0; i < nonce_len && n < (int)sizeof(msg) - 32; i++) {
		n += snprintf(msg + n, sizeof(msg) - n, "%02x", nonce[i]);
	}
	n += snprintf(msg + n, sizeof(msg) - n, ":%llu", (unsigned long long)ts);
	/* Ban libsodium rut gon khong co crypto_auth_hmacsha256: tu ghep HMAC (RFC 2104). */
	uint8_t block[64] = {};
	const size_t key_len = strlen(key);
	if (key_len > sizeof(block)) {
		crypto_hash_sha256(block, (const uint8_t *)key, key_len);
	} else {
		memcpy(block, key, key_len);
	}
	uint8_t inner[32];
	crypto_hash_sha256_state st;
	for (auto &b : block) { b ^= 0x36; }
	crypto_hash_sha256_init(&st);
	crypto_hash_sha256_update(&st, block, sizeof(block));
	crypto_hash_sha256_update(&st, (const uint8_t *)msg, n);
	crypto_hash_sha256_final(&st, inner);
	for (auto &b : block) { b ^= 0x36 ^ 0x5c; }
	crypto_hash_sha256_init(&st);
	crypto_hash_sha256_update(&st, block, sizeof(block));
	crypto_hash_sha256_update(&st, inner, sizeof(inner));
	crypto_hash_sha256_final(&st, mac);
}

/* Dang ky mot lan: server tra ve khoa rieng cua thiet bi. */
bool do_register()
{
	state("Đang đăng ký với %s", s_cfg.host);
	const int fd = tcp_connect(s_cfg.host);
	if (fd < 0) { state("Lỗi đăng ký: không nối được server"); return false; }

	bool done = false;
	Writer init;
	init.u8(REGISTER_INIT);
	init.str(s_cfg.uuid);
	Reader r{fd};
	uint8_t nonce[64];
	if (init.send_to(fd) && r.expect(REGISTER_CHALLENGE)) {
		const size_t n = r.bytes(nonce, sizeof(nonce));
		r.u16(); /* timeout */
		const uint64_t ts = (uint64_t)time(nullptr);
		uint8_t mac[32];
		sign(s_cfg.shared, nonce, n, ts, mac);
		Writer resp;
		resp.u8(REGISTER_RESPONSE);
		resp.str(s_cfg.uuid);
		resp.bytes(mac, sizeof(mac));
		resp.u64(ts);
		if (r.ok && resp.send_to(fd) && r.expect(REGISTER_ACK)) {
			const uint8_t result = r.u8();
			if (result != 0) {
				state("Lỗi đăng ký: server từ chối (mã %u)", r.u8());
			} else {
				char secret[sizeof(s_cfg.secret)];
				r.str(secret, sizeof(secret));
				if (r.ok && secret[0] && save_str("secret", secret) == ESP_OK) {
					portENTER_CRITICAL(&s_lock);
					strlcpy(s_cfg.secret, secret, sizeof(s_cfg.secret));
					portEXIT_CRITICAL(&s_lock);
					state("Đăng ký thành công");
					done = true;
				} else if (r.ok && secret[0]) {
					state("Lỗi đăng ký: không lưu được khóa thiết bị");
				} else if (r.ok) {
					state("Lỗi đăng ký: khóa thiết bị rỗng");
				}
			}
		}
	}
	if (!done && !r.ok) { state("Lỗi đăng ký: server trả lời sai"); }
	close(fd);
	return done;
}

bool set_token(const char *token, uint64_t expires, uint16_t interval)
{
	uint8_t bin[32];
	size_t n = 0;
	if (sodium_hex2bin(bin, sizeof(bin), token, strlen(token), nullptr, &n, nullptr) != 0 || n != sizeof(bin)) {
		return false;
	}
	portENTER_CRITICAL(&s_lock);
	strlcpy(s_sess.token, token, sizeof(s_sess.token));
	memcpy(s_sess.token_bin, bin, sizeof(bin));
	s_sess.expires = expires;
	s_sess.interval = interval;
	s_sess.valid = true;
	portEXIT_CRITICAL(&s_lock);
	return true;
}

/* Tra ve socket da xac thuc (giu mo de lam moi phien), -1 neu loi. */
int authenticate()
{
	state("Đang xác thực với %s", s_cfg.host);
	const int fd = tcp_connect(s_cfg.host);
	if (fd < 0) { state("Không nối được server %s", s_cfg.host); return -1; }

	Writer init;
	init.u8(AUTH_INIT);
	init.str(s_cfg.uuid);
	Reader r{fd};
	uint8_t nonce[64];
	if (init.send_to(fd) && r.expect(AUTH_CHALLENGE)) {
		const size_t n = r.bytes(nonce, sizeof(nonce));
		r.u16();

		/* Khoa xac thuc = hex(SHA256(shared + secret)). */
		char both[sizeof(s_cfg.shared) + sizeof(s_cfg.secret)];
		char key[65];
		snprintf(both, sizeof(both), "%s%s", s_cfg.shared, s_cfg.secret);
		uint8_t hash[32];
		crypto_hash_sha256(hash, (const uint8_t *)both, strlen(both));
		sodium_bin2hex(key, sizeof(key), hash, sizeof(hash));

		const uint64_t ts = (uint64_t)time(nullptr);
		uint8_t mac[32];
		sign(key, nonce, n, ts, mac);

		sockaddr_in me = {};
		socklen_t me_len = sizeof(me);
		getsockname(fd, (sockaddr *)&me, &me_len);
		Writer resp;
		resp.u8(AUTH_RESPONSE);
		resp.str(s_cfg.uuid);
		resp.bytes(mac, sizeof(mac));
		resp.u64(ts);
		resp.str(inet_ntoa(me.sin_addr));
		if (r.ok && resp.send_to(fd) && r.expect(AUTH_ACK)) {
			if (r.u8() != 0) {
				state("Server từ chối xác thực (mã %u)", r.u8());
			} else {
				char token[sizeof(s_sess.token)];
				r.str(token, sizeof(token));
				const uint64_t expires = r.u64();
				const uint16_t interval = r.u16();
				if (r.ok && set_token(token, expires, interval)) { return fd; }
				state("Mã phiên không hợp lệ");
			}
		}
	}
	close(fd);
	return -1;
}

/*
 * Router tu day thong bao (0x30 nguoi xem vao, 0x31 roi di) bat cu luc nao. Chung nam cho
 * trong socket, phai doc bo truoc khi hoi, neu khong se bi tuong la goi tra loi.
 */
void drain_notices(int fd)
{
	uint8_t junk[128];
	int n;
	while ((n = recv(fd, junk, sizeof(junk), MSG_DONTWAIT)) > 0) {
		ESP_LOGI(TAG, "thong bao tu server 0x%02x (%d byte)", junk[0], n);
	}
}

bool refresh(int fd)
{
	drain_notices(fd);
	Writer w;
	w.u8(SESSION_REFRESH);
	w.str(s_sess.token);
	w.str(s_cfg.uuid);
	Reader r{fd};
	if (!w.send_to(fd) || !r.expect(SESSION_REFRESH_ACK) || r.u8() != 0) { return false; }
	const uint64_t expires = r.u64();
	const uint16_t interval = r.u16();
	if (!r.ok || expires <= (uint64_t)time(nullptr)) { return false; }
	portENTER_CRITICAL(&s_lock);
	s_sess.expires = expires;
	s_sess.interval = interval;
	++s_refresh_count;
	portEXIT_CRITICAL(&s_lock);
	return true;
}

/* ---------- WireGuard ---------- */

void vpn_stop()
{
	s_vpn_up = false;
	if (!s_wg_running) { return; }
	LOCK_TCPIP_CORE();
	esp_wireguard_disconnect(&s_wg_ctx);
	UNLOCK_TCPIP_CORE();
	s_wg_running = false;
}

/* Xin server cap dia chi VPN roi dung duong ham. Chi luu luong toi 10.8.0.0/16 di qua VPN. */
bool vpn_start(int fd)
{
	ensure_wg_key();
	uint8_t pub[32];
	char pub64[48];
	crypto_scalarmult_base(pub, s_cfg.wg_key);
	sodium_bin2base64(pub64, sizeof(pub64), pub, sizeof(pub), sodium_base64_VARIANT_ORIGINAL);

	Writer w;
	w.u8(VPN_REQUEST);
	w.str(s_cfg.uuid);
	w.str(s_sess.token);
	w.str(pub64);
	Reader r{fd};
	if (!w.send_to(fd) || !r.expect(VPN_ACK)) { state("Lỗi VPN: server không trả lời"); return false; }
	if (r.u8() != 0) { state("Server từ chối cấp VPN (mã 0x%02x)", r.u8()); return false; }
	char ip[32], peer[sizeof(s_wg_peer)], endpoint[sizeof(s_wg_endpoint)];
	r.str(ip, sizeof(ip));
	r.str(peer, sizeof(peer));
	r.str(endpoint, sizeof(endpoint));
	if (!r.ok) { state("Lỗi VPN: gói trả về không hợp lệ"); return false; }
	char *slash = strchr(ip, '/');
	if (slash) { *slash = '\0'; }
	char *colon = strrchr(endpoint, ':');
	const int port = colon ? atoi(colon + 1) : 51820;
	if (colon) { *colon = '\0'; }

	if (s_wg_running && strcmp(ip, s_vpn_ip) == 0 && strcmp(peer, s_wg_peer) == 0
	    && strcmp(endpoint, s_wg_endpoint) == 0 && port == s_wg_port && s_wg_via == netif_default) {
		s_vpn_up = true;
		return true;
	}
	vpn_stop();
	portENTER_CRITICAL(&s_lock);
	strlcpy(s_vpn_ip, ip, sizeof(s_vpn_ip));
	portEXIT_CRITICAL(&s_lock);
	strlcpy(s_wg_peer, peer, sizeof(s_wg_peer));
	strlcpy(s_wg_endpoint, endpoint, sizeof(s_wg_endpoint));
	s_wg_port = port;
	sodium_bin2base64(s_wg_priv, sizeof(s_wg_priv), s_cfg.wg_key, sizeof(s_cfg.wg_key),
	                  sodium_base64_VARIANT_ORIGINAL);

	s_wg_cfg = {};
	s_wg_cfg.private_key = s_wg_priv;
	s_wg_cfg.public_key = s_wg_peer;
	s_wg_cfg.address = s_vpn_ip;
	/* lwIP chon duong theo netmask cua netif (khong theo allowed_ip). Server o 10.8.0.1 con
	 * thiet bi duoc cap 10.8.1.x: /24 lam goi di ra Wi-Fi va mat, phai la /16. */
	s_wg_cfg.netmask = "255.255.0.0";
	s_wg_cfg.endpoint = s_wg_endpoint;
	s_wg_cfg.port = s_wg_port;
	s_wg_cfg.persistent_keepalive = 15;
	s_wg_ctx = {};

	LOCK_TCPIP_CORE();
	s_wg_via = netif_default;
	esp_err_t err = esp_wireguard_init(&s_wg_cfg, &s_wg_ctx);
	if (err == ESP_OK) { err = esp_wireguard_connect(&s_wg_ctx); }
	if (err == ESP_OK) {
		err = esp_wireguard_add_allowed_ip(&s_wg_ctx, "10.8.0.0", "255.255.0.0");
		if (err != ESP_OK) { esp_wireguard_disconnect(&s_wg_ctx); }
	}
	UNLOCK_TCPIP_CORE();
	if (err != ESP_OK) { state("Lỗi WireGuard: %s", esp_err_to_name(err)); return false; }
	s_wg_running = true;
	s_vpn_up = true;
	return true;
}

bool peer_up()
{
	if (!s_wg_running) { return false; }
	LOCK_TCPIP_CORE();
	const esp_err_t err = esp_wireguard_peer_is_up(&s_wg_ctx);
	UNLOCK_TCPIP_CORE();
	return err == ESP_OK;
}

/* ---------- ma truy cap co thoi han ---------- */

void key_set(const CloudKey &k)
{
	portENTER_CRITICAL(&s_lock);
	s_key = k;
	portEXIT_CRITICAL(&s_lock);
}

/* Goi tra loi cua server co ban kem 2 byte do dai o dau, nen doc ca goi roi moi tach (nhu ban CM5). */
void key_run(int fd, int op, int hours)
{
	CloudKey k = cloud_key();
	Writer w;
	w.u8(op == 1 ? KEY_REQUEST : op == 2 ? KEY_STATUS : KEY_DELETE);
	w.str(s_cfg.uuid);
	w.str(s_sess.token);
	if (op == 1) { w.u16((uint16_t)hours); }

	uint8_t buf[512];
	drain_notices(fd);
	const int n = w.send_to(fd) ? recv(fd, buf, sizeof(buf), 0) : -1;
	const uint8_t want = op == 1 ? KEY_RESPONSE : op == 2 ? KEY_STATUS_RESP : KEY_DELETE_ACK;
	int p = n >= 3 && buf[0] != want && buf[2] == want ? 2 : 0;
	if (n <= p || buf[p] != want) {
		snprintf(k.message, sizeof(k.message), "Server không trả lời yêu cầu mã");
		key_set(k);
		return;
	}
	p++;
	auto u8 = [&]() -> uint8_t { return p < n ? buf[p++] : 0; };
	auto u64 = [&]() -> uint64_t {
		uint64_t v = 0;
		for (int i = 0; i < 8; i++) { v |= (uint64_t)u8() << (8 * i); }
		return v;
	};
	auto str = [&](char *out, size_t cap) {
		size_t len = u8();
		len |= (size_t)u8() << 8;
		size_t o = 0;
		for (size_t i = 0; i < len && p < n; i++, p++) {
			if (o + 1 < cap) { out[o++] = (char)buf[p]; }
		}
		out[o] = '\0';
	};

	CloudKey r = {};
	if (op == 2) {
		const bool has = u8() == 1;
		str(r.status, sizeof(r.status));
		str(r.key, sizeof(r.key));
		if (has) {
			r.created = u64();
			r.expires = u64();
			str(r.user, sizeof(r.user));
			/* ID tai khoan nguoi dung: che ngay tai board, khong gui ban day du ra web. */
			if (strlen(r.user) > 8) { strlcpy(r.user + 8, "-••••", sizeof(r.user) - 8); }
		}
		snprintf(r.message, sizeof(r.message), has ? "Đã cập nhật" : "Chưa có mã nào đang hoạt động");
	} else {
		const uint8_t result = u8(), code = u8();
		if (result != 0) {
			snprintf(k.message, sizeof(k.message), "Server từ chối (mã lỗi 0x%02x). Nếu đã có mã, hãy xoá mã cũ trước", code);
			key_set(k);
			return;
		}
		if (op == 1) {
			str(r.key, sizeof(r.key));
			r.expires = u64();
			r.created = time(nullptr);
			strlcpy(r.status, "pending", sizeof(r.status));
			snprintf(r.message, sizeof(r.message), "Đã tạo mã mới");
		} else {
			snprintf(r.message, sizeof(r.message), "Đã xoá mã");
		}
	}
	key_set(r);
}

/* ---------- task ---------- */

bool have_ip()
{
	for (esp_netif_t *n = esp_netif_next_unsafe(nullptr); n; n = esp_netif_next_unsafe(n)) {
		esp_netif_ip_info_t ip;
		if (esp_netif_is_netif_up(n) && esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0) { return true; }
	}
	return false;
}

/* Cong kia (Wi-Fi dang thu xin IP) co the xoa DNS ma cong dang dung da nhan: trong thi dat lai. */
void ensure_dns()
{
	LOCK_TCPIP_CORE();
	if (ip_addr_isany(dns_getserver(0)) && netif_default && !ip4_addr_isany(netif_ip4_gw(netif_default))) {
		ip_addr_t dns = {};
		ip_addr_copy_from_ip4(dns, *netif_ip4_gw(netif_default));
		dns_setserver(0, &dns);
		IP_ADDR4(&dns, 8, 8, 8, 8);
		dns_setserver(1, &dns);
	}
	UNLOCK_TCPIP_CORE();
}

/* HMAC va bat tay WireGuard deu can gio thuc. */
bool have_time()
{
	static bool started = false;
	if (time(nullptr) > 1750000000) { return true; }
	ensure_dns();
	if (!started) {
		/* Nhieu may chu: co mang chan hoac khong toi duoc pool.ntp.org. */
		esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
			3, ESP_SNTP_SERVER_LIST("time.google.com", "time.cloudflare.com", "pool.ntp.org"));
		started = esp_netif_sntp_init(&cfg) == ESP_OK;
	}
	return time(nullptr) > 1750000000;
}

void end_session(int &fd)
{
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
	portENTER_CRITICAL(&s_lock);
	s_sess.valid = false;
	portEXIT_CRITICAL(&s_lock);
}

using Phase = CloudFsm::Phase;
using Action = CloudFsm::Action;

const char *phase_name(Phase phase)
{
	switch (phase) {
	case Phase::Disabled: return "disabled";
	case Phase::Config: return "config";
	case Phase::Link: return "link";
	case Phase::Clock: return "clock";
	case Phase::Registration: return "registration";
	case Phase::Retry: return "backoff";
	case Phase::Auth: return "auth";
	case Phase::Tunnel: return "handshake";
	case Phase::Online: return "online";
	case Phase::Degraded: return "degraded";
	}
	return "unknown";
}

void publish_link(const CloudFsm &fsm, uint64_t now, uint32_t age, uint32_t rtt)
{
	const auto phase = fsm.phase();
	switch (phase) {
	case Phase::Disabled: state("Đang tắt"); break;
	case Phase::Config: state("Chưa cấu hình"); break;
	case Phase::Link: state("Chờ có mạng"); break;
	case Phase::Clock: state("Chờ đồng bộ giờ từ Internet"); break;
	case Phase::Registration:
		if (!s_register && !s_cfg.secret[0] && strncmp(s_state, "Lỗi đăng ký", strlen("Lỗi đăng ký"))) {
			state("Chưa đăng ký");
		}
		break;
	case Phase::Online: state("Đã kết nối"); break;
	case Phase::Degraded: state("Đường truyền suy giảm"); break;
	case Phase::Tunnel: state("Đã xác thực, chờ bắt tay VPN"); break;
	default: break; // retain the last protocol result during backoff
	}
	portENTER_CRITICAL(&s_lock);
	s_phase = phase;
	s_retries = fsm.failures();
	s_retry_seconds = fsm.retry_seconds(now);
	s_probe_age = age;
	s_probe_rtt = rtt;
	portEXIT_CRITICAL(&s_lock);
}

uint64_t refresh_at()
{
	const uint64_t now = time(nullptr);
	const uint64_t until = s_sess.expires > now + 5 ? s_sess.expires - now - 5 : 1;
	const auto seconds = std::clamp<uint64_t>(s_sess.interval ? s_sess.interval : 30, 1, until);
	return esp_timer_get_time()/1000 + seconds*1000;
}

struct Route {
	netif *via;
	uint32_t addr;
	bool operator==(const Route &other) const { return via == other.via && addr == other.addr; }
};

Route route()
{
	LOCK_TCPIP_CORE();
	auto *n = netif_default;
	Route result = {n, n && netif_is_up(n) && netif_is_link_up(n) ? ip4_addr_get_u32(netif_ip4_addr(n)) : 0};
	UNLOCK_TCPIP_CORE();
	return result;
}

bool tcp_open(int fd)
{
	uint8_t byte;
	const int rc = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
	return rc > 0 || (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

void task(void *)
{
	CloudFsm fsm;
	int fd = -1;
	uint64_t next_refresh = 0, tunnel_us = 0;
	Route connected_route = {};
	const auto close_link = [&] {
		s_online = false;
		end_session(fd);
		vpn_stop();
		connected_route = {};
	};
	const auto retry = [&] {
		close_link();
		fsm.retry(esp_timer_get_time()/1000, esp_random() % 501);
	};

	for (;;) {
		vTaskDelay(pdMS_TO_TICKS(500));
		if (s_reload.exchange(false)) {
			close_link();
			load();
			s_tb_refresh = true;
			fsm.reset();
			camera_restart_stream();
		}
		const auto current = route();
		if (fd >= 0 && !tcp_open(fd)) {
			state("Mất TCP, đang kết nối lại");
			retry();
		}

		const bool changed = fd >= 0 && !(current == connected_route);
		const bool peer = fd >= 0 && !changed && peer_up();
		const auto now_us = uint64_t(esp_timer_get_time());
		const uint64_t now = now_us/1000;
		const VpnProbe probe = fd >= 0 ? netmon_vpn_probe() : VpnProbe{};
		const uint32_t age = probe.reply_us > tunnel_us && probe.reply_us <= now_us
		                     ? (now_us - probe.reply_us)/1000 : UINT32_MAX;
		const bool registered = s_cfg.secret[0] != 0;
		const bool want_register = s_register.load();
		const bool configured = s_cfg.host[0] && s_cfg.uuid[0] && s_cfg.shared[0];
		const bool clock_ok = current.addr && (s_cfg.enabled || want_register) && configured && have_time();
		const auto action = fsm.step({
			now, s_cfg.enabled != 0, configured, registered, want_register, current.addr != 0,
			clock_ok, changed, fd >= 0, now >= next_refresh, peer, age, probe.rtt_ms
		});
		switch (action) {
		case Action::Close:
			state(changed ? "Đổi đường mạng, đang kết nối lại" : "Mất đường truyền server, đang kết nối lại");
			retry();
			if (changed) { camera_restart_stream(); }
			break;
		case Action::Register:
			close_link();
			if (s_register.exchange(false) && do_register()) { fsm.reset(); }
			else { fsm.retry(esp_timer_get_time()/1000, 0); }
			break;
		case Action::Authenticate:
			fd = authenticate();
			if (fd < 0 || !vpn_start(fd)) { retry(); break; }
			tunnel_us = esp_timer_get_time();
			// Keep the registration key and renew the new session on every connection.
			if (!refresh(fd)) {
				state("Không gia hạn được phiên mới, đang kết nối lại");
				retry();
				break;
			}
			connected_route = current;
			next_refresh = refresh_at();
			fsm.authenticated(tunnel_us/1000);
			{
				int empty = 0;
				s_key_request.compare_exchange_strong(empty, -2);
			}
			break;
		case Action::Refresh:
			if (!refresh(fd)) {
				state("Mất phiên, đang xác thực lại");
				retry();
			} else { next_refresh = refresh_at(); }
			break;
		case Action::Idle:
			if (fd >= 0) {
				const int request = s_key_request.exchange(0);
				if (request) { key_run(fd, request > 0 ? 1 : request == -1 ? 3 : 2, request); }
			}
			break;
		}
		const auto phase = fsm.phase();
		s_online = fd >= 0 && peer && (phase == Phase::Online || phase == Phase::Degraded);
		publish_link(fsm, now, age, age == UINT32_MAX ? 0 : probe.rtt_ms);
	}
}

void thingsboard_task(void *)
{
	for (;;) {
		if (s_tb_refresh.exchange(false)) { tbinfo_refresh(); }
		vTaskDelay(pdMS_TO_TICKS(1000));
		if (have_ip()) { tbinfo_run(); }
	}
}

/* CRC X25 cua MAVLink. */
uint16_t crc_add(uint16_t crc, uint8_t b)
{
	uint8_t t = b ^ (uint8_t)crc;
	t ^= t << 4;
	return (crc >> 8) ^ (t << 8) ^ (t << 3) ^ (t >> 4);
}

/* CRC_EXTRA cua MAVLINK_KEEP_ALIVE theo dung cach gomavlib tinh (truong theo thu tu tren day). */
uint8_t keepalive_crc_extra()
{
	uint16_t crc = 0xFFFF;
	auto add = [&crc](const char *s) {
		while (*s) { crc = crc_add(crc, (uint8_t)*s++); }
	};
	add("MAVLINK_KEEP_ALIVE ");
	add("uint32_t expires_at ");
	add("uint16_t sequence ");
	add("uint8_t token ");
	crc = crc_add(crc, 32);
	add("uint8_t pixhawk_connected ");
	return (crc & 0xFF) ^ (crc >> 8);
}

void generate_uuid(char out[37])
{
	uint8_t b[16];
	esp_fill_random(b, sizeof(b));
	b[6] = (b[6] & 0x0F) | 0x40;
	b[8] = (b[8] & 0x3F) | 0x80;
	snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3],
	         b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
} // namespace

namespace
{
/* libsodium mac dinh tim /dev/urandom (khong co tren ESP-IDF) roi abort: dung bo sinh so cua chip. */
const char *rng_name() { return "esp_random"; }
void rng_fill(void *const buf, const size_t size) { esp_fill_random(buf, size); }
randombytes_implementation s_rng = {rng_name, esp_random, nullptr, nullptr, rng_fill, nullptr};
} // namespace

esp_err_t cloud_start(void)
{
	if (randombytes_set_implementation(&s_rng) != 0 || sodium_init() < 0) { return ESP_FAIL; }
	load();
	if (xTaskCreatePinnedToCore(task, "cloud", 8192, nullptr, 4, nullptr, 0) != pdPASS) { return ESP_ERR_NO_MEM; }
	if (xTaskCreatePinnedToCore(thingsboard_task, "thingsboard", 6144, nullptr, 2, nullptr, 0) != pdPASS) {
		ESP_LOGW(TAG, "khong tao duoc task ThingsBoard");
	}
	return ESP_OK;
}

CloudInfo cloud_info()
{
	CloudInfo i = {};
	portENTER_CRITICAL(&s_lock);
	memcpy(i.state, s_state, sizeof(i.state));
	i.session_expires = s_sess.valid ? s_sess.expires : 0;
	i.refresh_s = s_sess.valid ? s_sess.interval : 0;
	i.refresh_count = s_refresh_count;
	i.phase = phase_name(s_phase);
	i.retries = s_retries;
	i.retry_seconds = s_retry_seconds;
	i.vpn_rtt_ms = s_probe_rtt;
	i.vpn_probe_age_ms = s_probe_age;
	strlcpy(i.host, s_cfg.host, sizeof(i.host));
	strlcpy(i.uuid, s_cfg.uuid, sizeof(i.uuid));
	if (s_vpn_up) { strlcpy(i.vpn_ip, s_vpn_ip, sizeof(i.vpn_ip)); }
	i.enabled = s_cfg.enabled;
	i.registered = s_cfg.secret[0] != '\0';
	portEXIT_CRITICAL(&s_lock);
	return i;
}

CloudKey cloud_key()
{
	portENTER_CRITICAL(&s_lock);
	const CloudKey k = s_key;
	portEXIT_CRITICAL(&s_lock);
	return k;
}

#define printf con_printf /* ket qua hien ca tren web */

int cloud_command(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "status";
	if (strcmp(what, "status") == 0) {
		char st[sizeof(s_state)];
		portENTER_CRITICAL(&s_lock);
		memcpy(st, s_state, sizeof(st));
		portEXIT_CRITICAL(&s_lock);
		printf("server: %s\n", st);
		const auto info = cloud_info();
		printf("phase %s | retry %u | backoff %u s | VPN RTT %u ms\n",
		       info.phase, (unsigned)info.retries, (unsigned)info.retry_seconds, (unsigned)info.vpn_rtt_ms);
		printf("host %s | uuid %s | %s | %s | vpn %s\n", info.host[0] ? info.host : "-",
		       info.uuid[0] ? info.uuid : "-", info.enabled ? "bat" : "tat",
		       info.registered ? "da dang ky" : "chua dang ky", info.vpn_ip[0] ? info.vpn_ip : "-");
		return 0;
	}
	if (strcmp(what, "reconnect") == 0 && argc == 2) {
		s_reload = true;
		printf("Dang khoi tao lai phien server\n");
		return 0;
	}
	if (strcmp(what, "set") == 0 && argc == 5) {
		in_addr a;
		char uuid[40];
		if (strcmp(argv[3], "new") == 0) { generate_uuid(uuid); }
		else if (strlen(argv[3]) == 36) { strlcpy(uuid, argv[3], sizeof(uuid)); }
		else { printf("uuid phai dai 36 ky tu, hoac 'new'\n"); return 1; }
		if (!inet_aton(argv[2], &a) || strlen(argv[2]) >= sizeof(s_cfg.host) || strlen(argv[4]) >= sizeof(s_cfg.shared)) {
			printf("host phai la dia chi IPv4; shared_secret toi da %u ky tu\n", (unsigned)sizeof(s_cfg.shared) - 1);
			return 1;
		}
		esp_err_t err = ESP_OK;
		const auto info = cloud_info();
		if (strcmp(uuid, info.uuid) != 0 || strcmp(argv[2], info.host) != 0) { err = save_str("secret", ""); }
		if (err == ESP_OK) { err = save_str("host", argv[2]); }
		if (err == ESP_OK) { err = save_str("uuid", uuid); }
		if (err == ESP_OK) { err = save_str("shared", argv[4]); }
		s_reload = true;
		printf("%s uuid %s\n", esp_err_to_name(err), uuid);
		return err != ESP_OK;
	}
	if (strcmp(what, "register") == 0 && argc == 2) {
		s_register = true;
		printf("Dang gui yeu cau dang ky, xem ket qua bang lenh: server\n");
		return 0;
	}
	if (strcmp(what, "key") == 0 && argc == 3) {
		if (!cloud_info().session_expires) { printf("Chua ket noi server\n"); return 1; }
		const int hours = atoi(argv[2]);
		s_key_request = hours > 0 ? std::min(hours, 720) : strcmp(argv[2], "delete") == 0 ? -1 : -2;
		printf("Dang gui yeu cau ma truy cap\n");
		return 0;
	}
	if ((strcmp(what, "on") == 0 || strcmp(what, "off") == 0) && argc == 2) {
		const esp_err_t err = save_on(strcmp(what, "on") == 0);
		s_reload = true;
		printf("%s\n", esp_err_to_name(err));
		return err != ESP_OK;
	}
	printf("server | server set <ip> <uuid|new> <shared_secret> | server register | server on | server off | server reconnect | server key <so gio|show|delete>\n");
	return 1;
}

bool cloud_online() { return s_online.load(); }

bool cloud_vpn_target(uint32_t *addr, uint16_t *port)
{
	if (!s_vpn_up) { return false; }
	*addr = inet_addr(kVpnServer);
	*port = kVpnMavPort;
	return true;
}

size_t cloud_keepalive(uint8_t *buf, uint8_t sysid, uint8_t compid)
{
	static uint16_t sequence;
	static uint8_t mav_seq;
	static const uint8_t extra = keepalive_crc_extra();

	/* expires_at(4) sequence(2) 0 token(32): server doc token tu byte 7, giong ban CM5 ("shifted"). */
	uint8_t p[39] = {};
	portENTER_CRITICAL(&s_lock);
	const bool valid = s_sess.valid;
	const uint32_t expires = (uint32_t)s_sess.expires;
	memcpy(p + 7, s_sess.token_bin, 32);
	portEXIT_CRITICAL(&s_lock);
	if (!valid) { return 0; }
	memcpy(p, &expires, 4);
	memcpy(p + 4, &sequence, 2);
	sequence++;

	size_t len = sizeof(p);
	while (len > 1 && p[len - 1] == 0) { len--; } /* MAVLink v2 cat byte 0 cuoi */
	const uint32_t id = 42999;
	const uint8_t head[10] = {0xFD, (uint8_t)len, 0, 0, mav_seq++, sysid, compid,
	                          (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(id >> 16)};
	memcpy(buf, head, sizeof(head));
	memcpy(buf + 10, p, len);
	uint16_t crc = 0xFFFF;
	for (size_t i = 1; i < 10 + len; i++) { crc = crc_add(crc, buf[i]); }
	crc = crc_add(crc, extra);
	buf[10 + len] = crc & 0xFF;
	buf[11 + len] = crc >> 8;
	return 12 + len;
}

bool cloud_camera_url(char *url, size_t len)
{
	const auto info = cloud_info();
	if (!info.enabled || !info.host[0] || !info.uuid[0] || !info.registered) { return false; }
	snprintf(url, len, "rtsp://%s:%u/%s/cam0", info.host, kRtspPort, info.uuid);
	return true;
}
