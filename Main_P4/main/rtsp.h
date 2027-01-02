#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lwip/sockets.h"

/*
 * Hai che do:
 * - Server: VLC/ffplay mo thang rtsp://<ip-P4>:8554/cam0 (mot nguoi xem, RTP qua TCP hoac UDP).
 * - Client toi gian de DAY (publish) H.264 len MediaMTX: ANNOUNCE, SETUP, RECORD,
 * RTP chen trong ket noi TCP (nhu "ffmpeg -f rtsp -rtsp_transport tcp" cua ban CM5).
 * Khong ho tro xac thuc. Chi dung tu mot task.
 */
constexpr uint16_t kRtspPort = 8554;
uint32_t rtsp_tcp_bytes(); /* tong byte video da dua vao TCP */

class RtspPublisher
{
public:
	/* url dang rtsp://host[:port]/path */
	esp_err_t connect(const char *url);
	/* Mo cong server (goi mot lan). */
	esp_err_t listen(uint16_t port);
	/* Khong chan khi chua co ai; true khi nguoi xem da gui PLAY. */
	bool accept();
	/* data: mot khung H.264 dang Annex-B. */
	esp_err_t send_frame(const uint8_t *data, size_t len, int64_t time_us);
	void close();
	void clear_codec() { _sps_len = _pps_len = 0; }
	bool connected() const { return _sock >= 0; }

private:
	esp_err_t request(const char *method, const char *url, const char *headers, const char *body);
	esp_err_t send_nal(const uint8_t *nal, size_t len, uint32_t ts, bool last);
	esp_err_t send_rtp(const uint8_t *prefix, size_t prefix_len, const uint8_t *data, size_t len, uint32_t ts,
	                   bool marker);
	esp_err_t write_all(const uint8_t *data, size_t len);
	esp_err_t flush();
	/* Gom nhieu goi RTP (TCP) thanh mot lan send: it goi TCP nho, it chuyen ngu canh. */
	static constexpr size_t kOutSize = 16 * 1024;
	uint8_t *_out = nullptr; /* PSRAM, cap mot lan: RAM noi luc khoi dong rat it */
	size_t _out_len = 0;
	int64_t _send_deadline_us = 0;
	bool drain();
	bool serve_request(char *req, bool *playing);

	int _sock = -1;
	int _listen = -1;
	int _udp = -1;              /* >= 0: gui RTP qua UDP toi _udp_to */
	sockaddr_in _udp_to = {};
	bool _server = false;
	int _cseq = 0;
	uint16_t _seq = 0;
	uint32_t _ssrc = 0;
	char _session[64] = {};
	uint8_t _sps[64] = {}, _pps[64] = {};
	size_t _sps_len = 0, _pps_len = 0;
};
