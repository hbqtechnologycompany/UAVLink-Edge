#include "env_sensors.h"
#include "orient.h"

#include <math.h>
#include <string.h>

#include "board_i2c.h"
#include "board_imu_a.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "lib/atmosphere/atmosphere.h"
#include "sdkconfig.h"
#include "sensor_data.h"
#include "settings.h"

static const char *TAG = "env";

namespace
{
constexpr int kTimeoutMs = 10;

i2c_master_bus_handle_t s_bus;
i2c_master_dev_handle_t s_mag, s_bmp, s_icp;
QueueHandle_t s_mag_queue, s_baro_queue;
BaroInfo s_info = {false, false, false, -1, {}, {}};

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
float (*s_mag_buf)[3];
int s_mag_cap, s_mag_count;
EnvBusStats s_bus_stats[kEnvDevices];

esp_err_t record_bus(i2c_master_dev_handle_t dev, uint8_t reg, int64_t started, esp_err_t result, bool retry = false)
{
	const uint32_t elapsed = esp_timer_get_time() - started;
	const int index = dev == s_mag ? 0 : dev == s_bmp ? 1 : 2;
	portENTER_CRITICAL(&s_lock);
	auto &stats = s_bus_stats[index];
	++stats.calls;
	stats.retried += retry;
	stats.recovered += retry && result == ESP_OK;
	if (elapsed > stats.max_us) { stats.max_us = elapsed; }
	if (result != ESP_OK) {
		++stats.failures;
		// IDF can report a hardware timeout/arbitration event as INVALID_RESPONSE.
		// Count software deadline overruns separately from short invalid replies.
		stats.timeouts += result == ESP_ERR_TIMEOUT || elapsed >= (retry ? 3000u : (kTimeoutMs - 1) * 1000u);
		stats.last_reg = reg;
		stats.last_error = result;
		stats.last_us = elapsed;
	}
	portEXIT_CRITICAL(&s_lock);
	return result;
}

esp_err_t write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
	const uint8_t buf[2] = {reg, val};
	const auto started = esp_timer_get_time();
	return record_bus(dev, reg, started, i2c_master_transmit(dev, buf, sizeof(buf), kTimeoutMs));
}

esp_err_t read_regs(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *out, size_t len)
{
	const auto started = esp_timer_get_time();
	const auto err = record_bus(dev, reg, started, i2c_master_transmit_receive(dev, &reg, 1, out, len, kTimeoutMs));
	// Only retry idempotent sample reads. Never replay sensor setup or advancing ICP FIFO reads.
	if ((err != ESP_ERR_INVALID_RESPONSE && err != ESP_ERR_TIMEOUT) ||
	    (dev != s_mag && dev != s_bmp) || len != 6 || esp_timer_get_time() - started >= 13000) { return err; }
	vTaskDelay(1);
	const auto retry = esp_timer_get_time();
	if (retry - started >= 15000) { return err; }
	return record_bus(dev, reg, retry, i2c_master_transmit_receive(dev, &reg, 1, out, len, 4), true);
}

/* Hoi xem chip co tra loi khong; moi dia chi chi dang ky voi driver mot lan de goi lai duoc khi noi lai. */
i2c_master_dev_handle_t open_device(uint8_t addr)
{
	static struct {
		uint8_t addr;
		i2c_master_dev_handle_t dev;
	} s_open[6];
	esp_err_t err = ESP_FAIL;
	for (int i = 0; i < 3 && err != ESP_OK; i++) { err = i2c_master_probe(s_bus, addr, kTimeoutMs); }
	if (err != ESP_OK) { return nullptr; }
	for (auto &o : s_open) {
		if (o.dev && o.addr == addr) { return o.dev; }
		if (o.dev) { continue; }
		i2c_device_config_t cfg = {};
		cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
		cfg.device_address = addr;
		cfg.scl_speed_hz = 50000;
		cfg.scl_wait_us = 5000; /* mac dinh qua ngan, hay bao timeout khi chip giu SCL */
		if (i2c_master_bus_add_device(s_bus, &cfg, &o.dev) != ESP_OK) { o.dev = nullptr; }
		o.addr = addr;
		return o.dev;
	}
	return nullptr;
}

/* Ba ham *_begin: cau hinh chip, tra ve nullptr neu xong hoac ten buoc bi hong. Goi lai duoc bat cu luc nao. */
const char *mag_begin()
{
	s_mag = open_device(BOARD_IIS2MDC_ADDR);
	if (!s_mag) { return "khong tra loi"; }
	uint8_t id = 0;
	if (read_regs(s_mag, 0x4F, &id, 1) != ESP_OK || id != 0x40) { return "sai id"; }
	const bool ok = write_reg(s_mag, 0x60, 0x8C) == ESP_OK  /* bu nhiet, 100 Hz, lien tuc */
	                && write_reg(s_mag, 0x61, 0x02) == ESP_OK  /* OFF_CANC */
	                && write_reg(s_mag, 0x62, 0x10) == ESP_OK; /* BDU */
	return ok ? nullptr : "cau hinh";
}

const char *bmp_begin()
{
	s_bmp = open_device(BOARD_BMP581_ADDR);
	if (!s_bmp) { s_bmp = open_device(BOARD_BMP581_ADDR2); }
	if (!s_bmp) { return "khong tra loi"; }
	uint8_t id = 0;
	if (read_regs(s_bmp, 0x01, &id, 1) != ESP_OK || (id != 0x50 && id != 0x51)) { return "sai id"; }
	if (write_reg(s_bmp, 0x7E, 0xB6) != ESP_OK) { return "reset"; }
	vTaskDelay(pdMS_TO_TICKS(5));
	const bool ok = write_reg(s_bmp, 0x36, 0x40 | (3 << 3)) == ESP_OK   /* bat do ap suat, OSR x8 */
	                && write_reg(s_bmp, 0x37, 0x80 | (0x0F << 2) | 0x01) == ESP_OK; /* 50 Hz, normal mode */
	return ok ? nullptr : "cau hinh";
}

/* ---- ICP-20100: trinh tu lay tu driver icp201xx cua PX4-Autopilot-HBQ ---- */

/* Chip yeu cau mot lan doc thanh ghi 0x00 sau moi truy cap. */
void icp_dummy()
{
	uint8_t v;
	read_regs(s_icp, 0x00, &v, 1);
}

esp_err_t icp_read(uint8_t reg, uint8_t *out, size_t len = 1)
{
	const esp_err_t err = read_regs(s_icp, reg, out, len);
	icp_dummy();
	return err;
}

esp_err_t icp_write(uint8_t reg, uint8_t val)
{
	const esp_err_t err = write_reg(s_icp, reg, val);
	icp_dummy();
	return err;
}

bool icp_mode_select(uint8_t mode)
{
	for (int i = 0; i < 20; i++) {
		uint8_t status = 0;
		if (icp_read(0xCD, &status) == ESP_OK && (status & 0x01)) {
			return icp_write(0xC0, mode) == ESP_OK;
		}
		vTaskDelay(1);
	}
	return false;
}

void icp_flush()
{
	uint8_t v = 0;
	if (icp_read(0xC4, &v) == ESP_OK) { icp_write(0xC4, v | 0x80); }
}

bool icp_read_otp(uint8_t addr, uint8_t *val)
{
	if (icp_write(0xB5, addr) != ESP_OK || icp_write(0xB6, 0x10) != ESP_OK) { return false; }
	for (int i = 0; i < 20; i++) {
		uint8_t status = 0xFF;
		if (icp_read(0xB9, &status) == ESP_OK && status == 0) { return icp_read(0xB8, val) == ESP_OK; }
		vTaskDelay(1);
	}
	return false;
}

bool icp_update(uint8_t reg, uint8_t clear, uint8_t set)
{
	uint8_t v = 0;
	return icp_read(reg, &v) == ESP_OK && icp_write(reg, (v & ~clear) | set) == ESP_OK;
}

/* Ban ASIC khac 0xB2 phai nap he so hieu chinh tu OTP bang tay. */
bool icp_boot()
{
	uint8_t version = 0, status = 0;
	if (icp_read(0xD3, &version) != ESP_OK) { return false; }
	if (version == 0xB2) { return true; }
	if (icp_read(0xBF, &status) != ESP_OK) { return false; }
	if (status & 0x01) { return true; }

	if (!icp_mode_select(0x04)) { return false; }
	vTaskDelay(pdMS_TO_TICKS(5));
	icp_write(0xBE, 0x1F);            /* mo khoa */
	icp_update(0xAC, 0, 0x03);        /* bat OTP */
	vTaskDelay(1);
	icp_update(0xBC, 0, 0x80);        /* reset OTP */
	vTaskDelay(1);
	icp_update(0xBC, 0x80, 0);
	vTaskDelay(1);
	const uint8_t redundant[][2] = {{0xAF, 0x04}, {0xB0, 0x04}, {0xB1, 0x21}, {0xB2, 0x20}, {0xAD, 0x10}, {0xAE, 0x80}};
	for (const auto &r : redundant) { icp_write(r[0], r[1]); }

	uint8_t offset = 0, gain = 0, hfosc = 0;
	bool ok = icp_read_otp(0xF8, &offset) && icp_read_otp(0xF9, &gain) && icp_read_otp(0xFA, &hfosc);
	ok = ok && icp_update(0x05, 0x3F, offset & 0x3F)
	     && icp_update(0x07, 0x70, (gain & 0x07) << 4)
	     && icp_update(0x06, 0x7F, hfosc & 0x7F)
	     && icp_update(0xBF, 0, 0x01);
	icp_update(0xAC, 0x03, 0);
	icp_write(0xBE, 0x00);
	icp_mode_select(0x00);
	return ok;
}

const char *icp_begin()
{
	s_icp = open_device(BOARD_ICP20100_ADDR);
	if (!s_icp) { s_icp = open_device(BOARD_ICP20100_ADDR2); }
	if (!s_icp) { return "khong tra loi"; }
	/* Chip khong co lenh reset: dang do lien tuc tu lan chay truoc thi dua ve cho truoc da. */
	icp_dummy();
	uint8_t id = 0;
	if (icp_read(0x0C, &id) != ESP_OK || id != 0x63) { return "sai id"; }
	if (!icp_mode_select(0x00)) { return "dung do"; }
	vTaskDelay(pdMS_TO_TICKS(5));
	icp_flush();
	icp_write(0xC3, 0x00);
	icp_write(0xC2, 0xFF);            /* khong dung ngat */
	if (!icp_boot()) { return "nap OTP"; }
	return icp_mode_select(0x48) ? nullptr : "bat do"; /* mode 2 (40 Hz), do lien tuc, ap suat truoc */
}

/*
 * Moi chip mot may trang thai. Chip chua len hoac dang chay ma im lang thi tu noi lai, khong phai cho
 * khoi dong lai board. Moi luot chi dung mot chip de khong lam ngat nhip doc cua hai chip kia.
 */
enum class Chip { Lost, Settle, Run };
struct Sensor {
	const char *name;
	const char *(*begin)();
	bool *ok;            /* s_info: web va EKF doc */
	int settle_ms;       /* bo cac mau dau (bo loc chua on dinh) */
	Chip state;
	int64_t at;          /* Lost: luc thu lai; Settle: luc xong */
	int64_t last_good;
	int tries;
};
Sensor s_sensor[3] = {
	{"IIS2MDC", mag_begin, &s_info.mag_ok, 20, Chip::Lost, 0, 0, 0},
	{"BMP581", bmp_begin, &s_info.bmp581_ok, 50, Chip::Lost, 0, 0, 0},
	{"ICP-20100", icp_begin, &s_info.icp201xx_ok, 400, Chip::Lost, 0, 0, 0},
};
enum { kMag, kBmp, kIcp };
constexpr int64_t kSilentUs = 2000000;

void sensor_step(Sensor &s, int64_t now)
{
	switch (s.state) {
	case Chip::Lost: {
		if (now < s.at) { break; }
		const char *step = s.begin();
		s.tries++;
		if (!step) {
			s.state = Chip::Settle;
			s.at = esp_timer_get_time() + s.settle_ms * 1000;
			break;
		}
		/* Vai lan dau thu nhanh, sau do thua dan: chip khong han thi khong chiem bus. */
		s.at = esp_timer_get_time() + (s.tries < 5 ? 200000 : 10000000);
		if (s.tries <= 5) { ESP_LOGW(TAG, "%s: hong o buoc \"%s\" (lan %d)", s.name, step, s.tries); }
		break;
	}
	case Chip::Settle:
		if (now < s.at) { break; }
		if (&s == &s_sensor[kIcp]) { icp_flush(); }
		s.last_good = now;
		s.state = Chip::Run;
		*s.ok = true;
		ESP_LOGI(TAG, "%s OK (lan %d)", s.name, s.tries);
		s.tries = 0;
		break;
	case Chip::Run:
		if (now - s.last_good < kSilentUs) { break; }
		ESP_LOGW(TAG, "%s im lang, noi lai", s.name);
		*s.ok = false;
		s.state = Chip::Lost;
		s.at = 0;
		break;
	}
}

bool running(int i) { return s_sensor[i].state == Chip::Run; }
void good(int i, int64_t now) { s_sensor[i].last_good = now; }

bool icp_sample(float &pressure, float &temperature)
{
	uint8_t count = 0;
	if (icp_read(0xC4, &count) != ESP_OK) { return false; }
	count &= 0x1F;
	if (count == 0) { return false; }
	if (count > 16) { icp_flush(); return false; }
	uint8_t d[16 * 6];
	if (icp_read(0xFA, d, count * 6) != ESP_OK) { return false; }
	float p_sum = 0.f, t_sum = 0.f;
	for (int i = 0; i < count; i++) {
		const uint8_t *s = d + i * 6;
		int32_t p = (s[2] & 0x0F) << 16 | s[1] << 8 | s[0];
		int32_t t = (s[5] & 0x0F) << 16 | s[4] << 8 | s[3];
		if (p & 0x80000) { p |= 0xFFF00000; }
		if (t & 0x80000) { t |= 0xFFF00000; }
		p_sum += (p * 40.f / 131072.f + 70.f) * 1000.f;
		t_sum += t * 65.f / 262144.f + 25.f;
	}
	pressure = p_sum / count;
	temperature = t_sum / count;
	return true;
}

bool bmp_sample(float &pressure, float &temperature)
{
	uint8_t b[6];
	/* 0x1D..0x1F nhiet do, 0x20..0x22 ap suat. */
	if (read_regs(s_bmp, 0x1D, b, 6) != ESP_OK) { return false; }
	int32_t t = b[0] | b[1] << 8 | b[2] << 16;
	if (t & 0x800000) { t |= 0xFF000000; }
	temperature = t / 65536.f;
	pressure = (b[3] | b[4] << 8 | b[5] << 16) / 64.f;
	return true;
}

struct BaroState {
	int64_t last_ok = 0;
	float alt = 0.f, last_alt = 0.f;
	int stuck = 0;
	float good = 0.f, cand = 0.f; /* ap suat duoc nhan gan nhat / gia tri moi dang cho xac nhan */
	int agree = 0;
};

/*
 * Loi I2C doi khi cho ra ap suat rac van nam trong dai cua chip (445 hPa, cao hon 6000 m).
 * Do cao khong doi 40 m trong mot mau: gia tri nhay > 500 Pa chi duoc nhan khi 5 mau lien tiep
 * cung cho gia tri do (ca mau dau tien cung vay).
 */
bool plausible(BaroState &s, float p)
{
	if (s.good != 0.f && fabsf(p - s.good) <= 500.f) {
		s.good = p;
		s.agree = 0;
		return true;
	}
	s.agree = fabsf(p - s.cand) <= 500.f ? s.agree + 1 : 1;
	s.cand = p;
	if (s.agree < 5) { return false; }
	s.good = p;
	s.agree = 0;
	return true;
}

void read_mag()
{
	uint8_t b[6];
	constexpr uint8_t kMagXAutoIncrement = 0x68 | 0x80;
	if (!running(kMag)) { return; }
	const auto sampled = esp_timer_get_time();
	if (read_regs(s_mag, kMagXAutoIncrement, b, sizeof(b)) != ESP_OK) { return; }
	good(kMag, sampled);
	float m[3];
	for (int i = 0; i < 3; i++) { m[i] = (int16_t)(b[2 * i + 1] << 8 | b[2 * i]) * 0.0015f; } /* 1.5 mG/LSB */
	m[2] = -m[2];  /* giong driver PX4 iis2mdc */

	portENTER_CRITICAL(&s_lock);
	if (s_mag_buf && s_mag_count < s_mag_cap) { memcpy(s_mag_buf[s_mag_count++], m, sizeof(m)); }
	portEXIT_CRITICAL(&s_lock);

	orient_feed_mag(m);
	const Calibration cal = settings_get_cal();
	SensorMsg msg = {};
	msg.type = SensorType::Mag;
	msg.time_us = sampled;
	for (int i = 0; i < 3; i++) { msg.v[i] = (m[i] - cal.mag_off[i]) * cal.mag_scale[i]; }
	orient_apply(kRotMag, msg.v);
	xQueueOverwrite(s_mag_queue, &msg);
}

/*
 * Doc ca hai ap ke. BMP581 la chinh, ICP-20100 du phong. Hai chip lech nhau mot khoang
 * co dinh nen luon theo doi do lech, khi chuyen chip do cao khong bi nhay.
 */
void read_baro()
{
	static BaroState st[2];
	static float icp_minus_bmp = 0.f, reference = 0.f;
	static bool have_diff = false;
	const int64_t now = esp_timer_get_time();

	for (int i = 0; i < 2; i++) {
		float p = 0.f, t = 0.f;
		const bool ok = i == 0 ? (running(kBmp) && bmp_sample(p, t)) : (running(kIcp) && icp_sample(p, t));
		if (!ok || p < 30000.f || p > 125000.f || !plausible(st[i], p)) { continue; }
		st[i].alt = atmosphere::getAltitudeFromPressure(p, 101325.f);
		st[i].stuck = st[i].alt == st[i].last_alt ? st[i].stuck + 1 : 0;
		st[i].last_alt = st[i].alt;
		st[i].last_ok = now;
		good(i == 0 ? kBmp : kIcp, now);
		s_info.pressure_pa[i] = p;
		s_info.temperature[i] = t;
	}

	auto healthy = [&](int i) { return st[i].last_ok != 0 && now - st[i].last_ok < 300000 && st[i].stuck < 100; };
	const bool h0 = healthy(0), h1 = healthy(1);
	if (h0 && h1) {
		const float diff = st[1].alt - st[0].alt;
		icp_minus_bmp = have_diff ? icp_minus_bmp + 0.02f * (diff - icp_minus_bmp) : diff;
		have_diff = true;
	}
	/* Vua bat: cho BMP581 mot chut, chua do duoc do lech ma dung ICP thi do cao se nhay khi doi chip. */
	if (!h0 && !have_diff && now < 5000000) { return; }
	const int active = h0 ? 0 : (h1 ? 1 : -1);
	if (active != s_info.active && s_info.active >= 0) {
		ESP_LOGW(TAG, "doi ap ke: %d -> %d", s_info.active, active);
	}
	s_info.active = active;
	if (active < 0 || st[active].last_ok != now) { return; }

	reference = active == 0 ? st[0].alt : st[1].alt - icp_minus_bmp;

	SensorMsg msg = {};
	msg.type = SensorType::Baro;
	msg.time_us = now;
	msg.v[0] = reference;
	msg.aux[0] = s_info.pressure_pa[active];
	msg.aux[1] = s_info.temperature[active];
	xQueueOverwrite(s_baro_queue, &msg);
}

void task(void *arg)
{
	TickType_t wake = xTaskGetTickCount();
	for (uint32_t n = 0;; n++) {
		/* Offset the slower aids. Skip missed slots instead of bursting after recovery. */
		if (!xTaskDelayUntil(&wake, pdMS_TO_TICKS(10))) { wake = xTaskGetTickCount(); }
		if (n % 2 == 0) { read_mag(); }  /* 50 Hz */
		if (n % 4 == 1) { read_baro(); } /* 25 Hz */
		if (n % 2) { sensor_step(s_sensor[(n / 2) % 3], esp_timer_get_time()); }
	}
}
} // namespace

esp_err_t env_sensors_start(QueueHandle_t mag, QueueHandle_t baro)
{
	s_mag_queue = mag;
	s_baro_queue = baro;
	ESP_RETURN_ON_ERROR(board_i2c_get(&s_bus), TAG, "i2c bus");

	const BaseType_t ok = xTaskCreatePinnedToCore(task, "env", 6144, nullptr, 5, nullptr, 0);
	return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

BaroInfo env_info() { return s_info; }

EnvBusStats env_bus_stats(int index)
{
	if (index < 0 || index >= kEnvDevices) { return {}; }
	portENTER_CRITICAL(&s_lock);
	const auto stats = s_bus_stats[index];
	portEXIT_CRITICAL(&s_lock);
	return stats;
}

void mag_collect_start(float (*buf)[3], int capacity)
{
	portENTER_CRITICAL(&s_lock);
	s_mag_buf = buf;
	s_mag_cap = capacity;
	s_mag_count = 0;
	portEXIT_CRITICAL(&s_lock);
}

int mag_collect_stop()
{
	portENTER_CRITICAL(&s_lock);
	s_mag_buf = nullptr;
	const int n = s_mag_count;
	portEXIT_CRITICAL(&s_lock);
	return n;
}
