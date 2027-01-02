#include "rtsp.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "netmon.h"

static const char *TAG = "rtsp";

namespace
{
constexpr size_t kMaxPayload = 1400;
volatile uint32_t s_tcp_bytes;

/* Tim start code Annex-B tiep theo tu `from`; tra ve vi tri va do dai start code. */
size_t find_start(const uint8_t *d, size_t len, size_t from, size_t *sc_len)
{
	for (size_t i = from; i + 3 <= len; i++) {
		if (d[i] == 0 && d[i + 1] == 0) {
			if (d[i + 2] == 1) { *sc_len = 3; return i; }
			if (i + 4 <= len && d[i + 2] == 0 && d[i + 3] == 1) { *sc_len = 4; return i; }
		}
	}
	*sc_len = 0;
	return len;
}
} // namespace

uint32_t rtsp_tcp_bytes() { return s_tcp_bytes; }

esp_err_t RtspPublisher::write_all(const uint8_t *data, size_t len)
{
	int waits = 0;
	const auto qos = netmon_now().qos;
	const bool pace = _send_deadline_us && qos.active;
	const size_t burst = qos.rate == MavRate::Low ? 1460 : qos.rate == MavRate::Medium ? 2920 : 5840;
	while (len > 0) {
		if (_send_deadline_us && esp_timer_get_time() >= _send_deadline_us) { return ESP_ERR_TIMEOUT; }
		const size_t chunk = pace && len > burst ? burst : len;
		const int n = send(_sock, data, chunk, _send_deadline_us ? MSG_DONTWAIT : 0);
		if (_send_deadline_us && n < 0 && (errno == EWOULDBLOCK || errno == EAGAIN ||
		                                  errno == ENOMEM || errno == ENOBUFS)) {
			vTaskDelay(1);
			continue;
		}
		/* Het buffer tam thoi: cho, nhung khong qua 1 giay (truoc day lap mai, giu task). */
		if (n < 0 && (errno == ENOMEM || errno == ENOBUFS) && ++waits < 200) {
			vTaskDelay(pdMS_TO_TICKS(5));
			continue;
		}
		if (n <= 0) {
			ESP_LOGW(TAG, "TCP send: errno %d", errno);
			return ESP_FAIL;
		}
		data += n;
		len -= n;
		s_tcp_bytes = s_tcp_bytes + n;
		if (pace && len) { vTaskDelay(1); }
	}
	return ESP_OK;
}

/* Doc bo RTCP de cua so TCP khong day; khi lam server thi tra loi keepalive/TEARDOWN. */
bool RtspPublisher::drain()
{
	char tmp[512];
	int n;
	while ((n = recv(_sock, tmp, sizeof(tmp) - 1, MSG_DONTWAIT)) > 0) {
		if (!_server || tmp[0] == '$') { continue; }
		tmp[n] = '\0';
		bool playing = true;
		if (strstr(tmp, "RTSP/1.0") && (!serve_request(tmp, &playing) || !playing)) { return false; }
	}
	if (n == 0) { ESP_LOGW(TAG, "ben kia dong ket noi"); }
	return n != 0; /* 0: ben kia da dong ket noi */
}

/* Tra loi mot yeu cau cua nguoi xem. false = loi hoac ket thuc phien. */
bool RtspPublisher::serve_request(char *req, bool *playing)
{
	char method[16] = {}, url[160] = {};
	if (sscanf(req, "%15s %159s", method, url) != 2) { return false; }
	const char *c = strcasestr(req, "CSeq:");
	const int cseq = c ? atoi(c + 5) : 0;

	char extra[320] = "", body[320] = "";
	const char *status = "200 OK";

	if (strcmp(method, "OPTIONS") == 0) {
		snprintf(extra, sizeof(extra), "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n");
	} else if (strcmp(method, "DESCRIBE") == 0) {
		snprintf(body, sizeof(body),
		         "v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\ns=uavlink-p4\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\na=control:*\r\n"
		         "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=fmtp:96 packetization-mode=1\r\n"
		         "a=control:streamid=0\r\n");
		snprintf(extra, sizeof(extra), "Content-Base: %s/\r\nContent-Type: application/sdp\r\nContent-Length: %u\r\n",
		         url, (unsigned)strlen(body));
	} else if (strcmp(method, "SETUP") == 0) {
		const char *transport = strcasestr(req, "Transport:");
		const char *port = transport ? strstr(transport, "client_port=") : nullptr;
		if (transport && strstr(transport, "RTP/AVP/TCP")) {
			snprintf(extra, sizeof(extra), "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n");
		} else if (port) {
			const int rtp = atoi(port + 12);
			socklen_t len = sizeof(_udp_to);
			sockaddr_in local = {};
			local.sin_family = AF_INET;
			if (_udp < 0) { _udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); }
			if (_udp < 0 || bind(_udp, (sockaddr *)&local, sizeof(local)) != 0
			    || getpeername(_sock, (sockaddr *)&_udp_to, &len) != 0) {
				return false;
			}
			len = sizeof(local);
			getsockname(_udp, (sockaddr *)&local, &len);
			_udp_to.sin_port = htons(rtp);
			snprintf(extra, sizeof(extra), "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n", rtp,
			         rtp + 1, ntohs(local.sin_port), ntohs(local.sin_port) + 1);
		} else {
			status = "461 Unsupported Transport";
		}
		snprintf(extra + strlen(extra), sizeof(extra) - strlen(extra), "Session: %s;timeout=60\r\n", _session);
	} else {
		snprintf(extra, sizeof(extra), "Session: %s\r\n", _session);
		if (strcmp(method, "PLAY") == 0) { *playing = true; }
		if (strcmp(method, "TEARDOWN") == 0) { *playing = false; }
	}

	char res[800];
	const int n = snprintf(res, sizeof(res), "RTSP/1.0 %s\r\nCSeq: %d\r\n%s\r\n%s", status, cseq, extra, body);
	return n > 0 && n < (int)sizeof(res) && write_all((const uint8_t *)res, n) == ESP_OK;
}

esp_err_t RtspPublisher::listen(uint16_t port)
{
	if (_listen >= 0) { return ESP_OK; }
	const int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s < 0) { return ESP_FAIL; }
	const int yes = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (bind(s, (sockaddr *)&addr, sizeof(addr)) != 0 || ::listen(s, 1) != 0
	    || fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK) != 0) {
		::close(s);
		return ESP_FAIL;
	}
	_listen = s;
	return ESP_OK;
}

bool RtspPublisher::accept()
{
	if (_listen < 0 || _sock >= 0) { return false; }
	_sock = ::accept(_listen, nullptr, nullptr);
	if (_sock < 0) { return false; }
	fcntl(_sock, F_SETFL, fcntl(_sock, F_GETFL, 0) & ~O_NONBLOCK);
	const timeval tv = {3, 0};
	setsockopt(_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	const int yes = 1;
	setsockopt(_sock, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));

	_server = true;
	_seq = esp_random();
	_ssrc = esp_random();
	snprintf(_session, sizeof(_session), "%08X", (unsigned)esp_random());

	char buf[1024];
	size_t got = 0;
	bool playing = false;
	while (!playing) {
		const int r = recv(_sock, buf + got, sizeof(buf) - 1 - got, 0);
		if (r <= 0) { break; }
		got += r;
		buf[got] = '\0';
		char *end;
		while (!playing && (end = strstr(buf, "\r\n\r\n")) != nullptr) {
			const size_t used = end + 4 - buf;
			const char saved = buf[used];
			buf[used] = '\0';
			const bool ok = serve_request(buf, &playing);
			buf[used] = saved;
			if (!ok) {
				close();
				return false;
			}
			memmove(buf, buf + used, got - used + 1);
			got -= used;
		}
		if (got >= sizeof(buf) - 1) { break; }
	}
	if (!playing) { close(); }
	return playing;
}

esp_err_t RtspPublisher::request(const char *method, const char *url, const char *headers, const char *body)
{
	char buf[1024];
	const size_t body_len = body ? strlen(body) : 0;
	int n = snprintf(buf, sizeof(buf), "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: uavlink-p4\r\n%s", method, url,
	                 ++_cseq, headers);
	if (n > 0 && n < (int)sizeof(buf) && _session[0]) {
		n += snprintf(buf + n, sizeof(buf) - n, "Session: %s\r\n", _session);
	}
	if (n > 0 && n < (int)sizeof(buf) && body_len) {
		n += snprintf(buf + n, sizeof(buf) - n, "Content-Length: %u\r\n", (unsigned)body_len);
	}
	if (n > 0 && n < (int)sizeof(buf)) { n += snprintf(buf + n, sizeof(buf) - n, "\r\n%s", body ? body : ""); }
	if (n <= 0 || n >= (int)sizeof(buf)) { return ESP_ERR_INVALID_SIZE; }
	if (write_all((const uint8_t *)buf, n) != ESP_OK) { return ESP_FAIL; }

	/* Doc den het header (va than, neu co). */
	size_t got = 0;
	char *end = nullptr;
	while (!end) {
		const int r = recv(_sock, buf + got, sizeof(buf) - 1 - got, 0);
		if (r <= 0) { return ESP_ERR_TIMEOUT; }
		got += r;
		buf[got] = '\0';
		end = strstr(buf, "\r\n\r\n");
		if (!end && got >= sizeof(buf) - 1) { return ESP_ERR_INVALID_SIZE; }
	}

	int status = 0;
	if (sscanf(buf, "RTSP/1.0 %d", &status) != 1 || status != 200) {
		ESP_LOGE(TAG, "%s bi tu choi: %d%s", method, status, status == 401 ? " (server yeu cau mat khau)" : "");
		return ESP_FAIL;
	}
	for (char *line = strstr(buf, "\r\n"); line && line < end; line = strstr(line + 2, "\r\n")) {
		if (strncasecmp(line + 2, "Session:", 8) == 0) {
			const char *v = line + 10;
			while (*v == ' ') { v++; }
			const size_t l = strcspn(v, ";\r\n");
			snprintf(_session, sizeof(_session), "%.*s", (int)l, v);
		}
	}
	return ESP_OK;
}

esp_err_t RtspPublisher::connect(const char *url)
{
	close();
	if (strncmp(url, "rtsp://", 7) != 0) { return ESP_ERR_INVALID_ARG; }
	const char *p = url + 7;
	const size_t host_len = strcspn(p, ":/");
	char host[64], port[8] = "8554";
	if (host_len == 0 || host_len >= sizeof(host)) { return ESP_ERR_INVALID_ARG; }
	memcpy(host, p, host_len);
	host[host_len] = '\0';
	if (p[host_len] == ':') { snprintf(port, sizeof(port), "%d", atoi(p + host_len + 1)); }

	addrinfo hints = {}, *res = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, port, &hints, &res) != 0 || !res) { return ESP_ERR_NOT_FOUND; }
	_sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (_sock < 0) {
		freeaddrinfo(res);
		return ESP_FAIL;
	}
	const timeval tv = {3, 0};
	setsockopt(_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	const int yes = 1;
	setsockopt(_sock, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
	int rc = fcntl(_sock, F_SETFL, O_NONBLOCK);
	if (rc == 0) {
		rc = ::connect(_sock, res->ai_addr, res->ai_addrlen);
		if (rc != 0 && errno == EINPROGRESS) {
			fd_set writable;
			FD_ZERO(&writable);
			FD_SET(_sock, &writable);
			timeval wait{3, 0};
			int error = 0;
			socklen_t size = sizeof(error);
			rc = select(_sock+1, nullptr, &writable, nullptr, &wait) == 1 &&
			     getsockopt(_sock, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0 ? 0 : -1;
		}
	}
	freeaddrinfo(res);
	if (rc != 0 || fcntl(_sock, F_SETFL, 0) != 0) {
		close();
		return ESP_FAIL;
	}

	_server = false;
	_cseq = 0;
	_session[0] = '\0';
	_seq = esp_random();
	_ssrc = esp_random();

	static const char sdp[] =
		"v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=uavlink-p4\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\n"
		"m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=fmtp:96 packetization-mode=1\r\n"
		"a=control:streamid=0\r\n";
	char track[200];
	if (snprintf(track, sizeof(track), "%s/streamid=0", url) >= (int)sizeof(track)) {
		close();
		return ESP_ERR_INVALID_SIZE;
	}
	esp_err_t err = request("ANNOUNCE", url, "Content-Type: application/sdp\r\n", sdp);
	if (err == ESP_OK) {
		err = request("SETUP", track, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1;mode=record\r\n", nullptr);
	}
	if (err == ESP_OK) { err = request("RECORD", url, "Range: npt=0.000-\r\n", nullptr); }
	if (err != ESP_OK) { close(); }
	return err;
}

esp_err_t RtspPublisher::send_rtp(const uint8_t *prefix, size_t prefix_len, const uint8_t *data, size_t len,
                                  uint32_t ts, bool marker)
{
	uint8_t udp_packet[4 + 12 + 2 + kMaxPayload];
	const size_t rtp_len = 12 + prefix_len + len;
	const size_t packet_size = 4 + rtp_len;
	if (packet_size > sizeof(udp_packet)) { return ESP_ERR_INVALID_SIZE; }
	if (_udp < 0 && _out_len + packet_size > kOutSize && flush() != ESP_OK) { return ESP_FAIL; }
	uint8_t *pkt = _udp < 0 ? _out + _out_len : udp_packet;
	const uint8_t head[16] = {
		'$', 0, (uint8_t)(rtp_len >> 8), (uint8_t)rtp_len,
		0x80, (uint8_t)(96 | (marker ? 0x80 : 0)), (uint8_t)(_seq >> 8), (uint8_t)_seq,
		(uint8_t)(ts >> 24), (uint8_t)(ts >> 16), (uint8_t)(ts >> 8), (uint8_t)ts,
		(uint8_t)(_ssrc >> 24), (uint8_t)(_ssrc >> 16), (uint8_t)(_ssrc >> 8), (uint8_t)_ssrc
	};
	memcpy(pkt, head, sizeof(head));
	if (prefix_len) { memcpy(pkt + 16, prefix, prefix_len); }
	memcpy(pkt + 16 + prefix_len, data, len);
	_seq++;
	if (_udp < 0) {
		_out_len += packet_size;
		return ESP_OK;
	}
	/* Khung I gui mot loat: het bo dem thi doi mot tick roi gui lai. */
	for (int i = 0; i < 20; i++) {
		if (sendto(_udp, pkt + 4, rtp_len, 0, (sockaddr *)&_udp_to, sizeof(_udp_to)) == (int)rtp_len) { return ESP_OK; }
		if (errno != ENOMEM && errno != ENOBUFS) {
			ESP_LOGW(TAG, "UDP sendto: errno %d", errno);
			return ESP_FAIL;
		}
		vTaskDelay(1);
	}
	return ESP_ERR_TIMEOUT; /* Khung thieu goi khong duoc dem la da gui. */
}

/* RFC 6184: NAL nho gui nguyen, NAL lon cat thanh FU-A. */
esp_err_t RtspPublisher::send_nal(const uint8_t *nal, size_t len, uint32_t ts, bool last)
{
	if (len <= kMaxPayload) { return send_rtp(nullptr, 0, nal, len, ts, last); }

	uint8_t fu[2] = {(uint8_t)((nal[0] & 0xE0) | 28), (uint8_t)(0x80 | (nal[0] & 0x1F))};
	const uint8_t *p = nal + 1;
	size_t left = len - 1;
	while (left > 0) {
		const size_t n = left > kMaxPayload ? kMaxPayload : left;
		if (n == left) { fu[1] |= 0x40; }
		const esp_err_t err = send_rtp(fu, 2, p, n, ts, last && n == left);
		if (err != ESP_OK) { return err; }
		fu[1] &= ~0x80;
		p += n;
		left -= n;
	}
	return ESP_OK;
}

esp_err_t RtspPublisher::send_frame(const uint8_t *data, size_t len, int64_t time_us)
{
	if (_sock < 0) { return ESP_ERR_INVALID_STATE; }
	if (!drain()) { return ESP_FAIL; }
	/* Gioi han cho ca access unit. Neu TCP da gui mot phan, caller dong
	 * phien de khong doc nham ranh gioi RTP hay giu khung P cu. */
	struct ClearDeadline {
		int64_t &value;
		~ClearDeadline() { value = 0; }
	} clear{_send_deadline_us};
	_send_deadline_us = esp_timer_get_time() + 220000;
	_out_len = 0; /* bo du lieu do cua phien truoc */
	if (_out == nullptr) {
		_out = (uint8_t *)heap_caps_malloc(kOutSize, MALLOC_CAP_SPIRAM);
		if (_out == nullptr) { return ESP_ERR_NO_MEM; }
	}
	const uint32_t ts = (uint32_t)(time_us * 9 / 100); /* 90 kHz */
	bool has_sps = false;
	size_t sc = 0;
	size_t pos = find_start(data, len, 0, &sc);

	while (pos < len) {
		const size_t start = pos + sc;
		size_t next_sc = 0;
		const size_t next = find_start(data, len, start, &next_sc);
		const uint8_t *nal = data + start;
		const size_t n = next - start;
		pos = next;
		sc = next_sc;
		if (n == 0) { continue; }

		/* Nho SPS/PPS de chen truoc khung IDR neu encoder chi phat mot lan. */
		const uint8_t type = nal[0] & 0x1F;
		if (type == 7 && n <= sizeof(_sps)) {
			memcpy(_sps, nal, n);
			_sps_len = n;
			has_sps = true;
		} else if (type == 8 && n <= sizeof(_pps)) {
			memcpy(_pps, nal, n);
			_pps_len = n;
		} else if (type == 5 && !has_sps && _sps_len && _pps_len) {
			if (send_nal(_sps, _sps_len, ts, false) != ESP_OK || send_nal(_pps, _pps_len, ts, false) != ESP_OK) {
				return ESP_FAIL;
			}
			has_sps = true;
		}
		if (send_nal(nal, n, ts, next >= len) != ESP_OK) { return ESP_FAIL; }
	}
	return flush();
}

esp_err_t RtspPublisher::flush()
{
	const size_t n = _out_len;
	_out_len = 0;
	return n ? write_all(_out, n) : ESP_OK;
}

void RtspPublisher::close()
{
	if (_sock >= 0) {
		::close(_sock);
		_sock = -1;
	}
	if (_udp >= 0) {
		::close(_udp);
		_udp = -1;
	}
	_session[0] = '\0';
}
