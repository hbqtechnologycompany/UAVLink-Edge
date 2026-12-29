#include "camctl.h"

#include <array>

namespace
{
constexpr uint8_t kCompCompanion = 100, kRouterSys = 255, kRouterComp = 173;
constexpr uint8_t kExtraControl = 229, kExtraStatus = 240;
constexpr int kControlLen = 28, kStatusLen = 40;
enum Result : uint8_t { kNone = 0, kAccepted = 1, kRejected = 2, kUnavailable = 3 };

struct Status {
	uint32_t request_id;
	float pitch, roll, yaw, left, top, right, bottom, confidence;
	uint8_t camera_id, capabilities, state, result;
};

struct Control {
	uint32_t request_id;
	float pitch, roll, yaw, x, y;
	uint8_t target_system, target_component, camera_id, action;
};

constexpr uint16_t crc_add(uint16_t crc, uint8_t b)
{
	uint8_t t = b ^ (uint8_t)crc;
	t ^= t << 4;
	return (crc >> 8) ^ (t << 8) ^ (t << 3) ^ (t >> 4);
}

constexpr uint16_t crc_frame(const uint8_t *f, size_t payload, uint8_t extra)
{
	uint16_t c = 0xFFFF;
	for (size_t i = 1; i < 10 + payload; i++) { c = crc_add(c, f[i]); }
	return crc_add(c, extra);
}

constexpr void put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++) { p[i] = v >> (8 * i); }
}
constexpr void putf(uint8_t *p, float v) { put32(p, __builtin_bit_cast(uint32_t, v)); }
constexpr uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
constexpr float getf(const uint8_t *p) { return __builtin_bit_cast(float, get32(p)); }

constexpr size_t encode(uint8_t *out, const Status &s, uint8_t sysid, uint8_t seq)
{
	uint8_t p[kStatusLen] = {};
	put32(p, s.request_id);
	const float v[8] = {s.pitch, s.roll, s.yaw, s.left, s.top, s.right, s.bottom, s.confidence};
	for (int i = 0; i < 3; i++) { putf(p + 4 + 4 * i, v[i]); }
	for (int i = 3; i < 8; i++) { putf(p + 4 + 4 * i, v[i]); }
	p[36] = s.camera_id;
	p[37] = s.capabilities;
	p[38] = s.state;
	p[39] = s.result;
	size_t len = kStatusLen;
	while (len > 1 && p[len - 1] == 0) { len--; } /* MAVLink 2 cat byte 0 cuoi */
	const uint8_t head[10] = {0xFD, (uint8_t)len, 0, 0, seq, sysid, kCompCompanion,
	                          (uint8_t)kCamStatusId, (uint8_t)(kCamStatusId >> 8), (uint8_t)(kCamStatusId >> 16)};
	for (int i = 0; i < 10; i++) { out[i] = head[i]; }
	for (size_t i = 0; i < len; i++) { out[10 + i] = p[i]; }
	const uint16_t c = crc_frame(out, len, kExtraStatus);
	out[10 + len] = c;
	out[11 + len] = c >> 8;
	return 12 + len;
}

/* false: khong phai #42996 hop le tu Router. */
constexpr bool decode(const uint8_t *f, size_t n, Control &c)
{
	if (n < 12 || f[0] != 0xFD || f[5] != kRouterSys || f[6] != kRouterComp) { return false; }
	const size_t len = f[1];
	if (len > kControlLen || n < 12 + len || get32(f + 7) % (1u << 24) != kCamControlId) { return false; }
	if ((uint16_t)(f[10 + len] | f[11 + len] << 8) != crc_frame(f, len, kExtraControl)) { return false; }
	uint8_t p[kControlLen] = {}; /* khoi phuc byte 0 bi cat */
	for (size_t i = 0; i < len; i++) { p[i] = f[10 + i]; }
	c = {get32(p), getf(p + 4), getf(p + 8), getf(p + 12), getf(p + 16), getf(p + 20), p[24], p[25], p[26], p[27]};
	return true;
}

/* Chua co gimbal/bo bam: chi "dung bam" la lam duoc (dang dung san). So sai thi bao sai truoc. */
constexpr Result judge(const Control &c)
{
	auto in = [](float v, float lo, float hi) { return v >= lo && v <= hi; }; /* NaN roi ngoai */
	if (c.camera_id > 1) { return kRejected; }
	switch (c.action) {
	case 1: return in(c.pitch, -90, 90) && in(c.roll, -180, 180) && in(c.yaw, -180, 180) ? kUnavailable : kRejected;
	case 2: return in(c.x, 0, 1) && in(c.y, 0, 1) ? kUnavailable : kRejected;
	case 3: return kAccepted;
	default: return kRejected;
	}
}

constexpr float kNan = __builtin_nanf("");
constexpr Status idle(uint8_t camera, uint32_t request, uint8_t result)
{
	return {request, kNan, kNan, kNan, kNan, kNan, kNan, kNan, kNan, camera, 0, 0, result};
}

/* ---- Doi chieu voi hai khung mau trong tai lieu (sysid 17): sai dinh dang la khong build duoc. ---- */
constexpr uint8_t kSampleControl[] = {
	0xFD, 0x1C, 0, 0, 0, 0xFF, 0xAD, 0xF4, 0xA7, 0, 0x2A, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0x80, 0x3E, 0, 0, 0x40, 0x3F, 0x11, 0x64, 0, 0x02, 0xCC, 0x5E};
constexpr bool control_ok()
{
	Control c = {};
	return decode(kSampleControl, sizeof(kSampleControl), c) && c.request_id == 42 && c.x == 0.25f && c.y == 0.75f
	       && c.target_system == 17 && c.target_component == 100 && c.camera_id == 0 && c.action == 2
	       && judge(c) == kUnavailable;
}
constexpr uint8_t kSampleStatus[] = {
	0xFD, 0x28, 0, 0, 0, 0x11, 0x64, 0xF5, 0xA7, 0, 0x2A, 0, 0, 0, 0, 0, 0x48, 0xC1, 0, 0, 0, 0,
	0, 0, 0xC0, 0x41, 0, 0, 0x80, 0x3E, 0, 0, 0x80, 0x3E, 0, 0, 0x40, 0x3F, 0, 0, 0x40, 0x3F,
	0, 0, 0x60, 0x3F, 0, 0x03, 0x02, 0x01, 0xFF, 0xC9};
constexpr bool status_ok()
{
	std::array<uint8_t, kCamFrameMax> out = {};
	const Status s = {42, -12.5f, 0.f, 24.f, .25f, .25f, .75f, .75f, .875f, 0, 3, 2, 1};
	if (encode(out.data(), s, 17, 0) != sizeof(kSampleStatus)) { return false; }
	for (size_t i = 0; i < sizeof(kSampleStatus); i++) {
		if (out[i] != kSampleStatus[i]) { return false; }
	}
	return true;
}
static_assert(control_ok(), "#42996 khong khop khung mau");
static_assert(status_ok(), "#42997 khong khop khung mau");

/* Yeu cau gan nhat cua MainCam: lap lai trong status dinh ky de chiu duoc mat goi. Chi task telemetry goi. */
uint32_t s_request;
uint8_t s_result, s_seq;
} // namespace

size_t camctl_status(uint8_t *out, uint8_t sysid)
{
	return encode(out, idle(0, s_request, s_result), sysid, s_seq++);
}

size_t camctl_command(const uint8_t *frame, size_t len, uint8_t sysid, uint8_t *out)
{
	Control c = {};
	if (!decode(frame, len, c) || c.target_system != sysid || c.target_component != kCompCompanion
	    || c.request_id == 0) {
		return 0;
	}
	const Result r = judge(c);
	if (c.camera_id == 0) {
		s_request = c.request_id;
		s_result = r;
	}
	return encode(out, idle(c.camera_id, c.request_id, r), sysid, s_seq++);
}
