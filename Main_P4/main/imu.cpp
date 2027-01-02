/*
 * ICM-42688-P va ICM-45686 tren SPI2. Doc FIFO dinh dang 20 byte (du lieu 20 bit)
 * nhu driver PX4-Autopilot-HBQ, tich phan delta angle / delta velocity co bu coning.
 */
#include "imu.h"

#include <atomic>
#include <math.h>
#include <string.h>

#include "board_imu_a.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "imu_integral.h"
#include "sdkconfig.h"
#include "orient.h"
#include "settings.h"

static const char *TAG = "imu";

namespace
{
constexpr float kOneG = 9.80665f;
constexpr float kDegToRad = (float)M_PI / 180.f;
constexpr int kFrame = 20;                /* byte moi goi FIFO */
constexpr int kFramesPerXfer = 3;         /* SPI khong DMA: toi da 64 byte moi lan */
constexpr int kMaxFramesPerPoll = 24;

enum class Chip { None, Icm42688, Icm45686 };

struct Imu {
	spi_device_handle_t spi = nullptr;
	Chip chip = Chip::None;
	int cs = -1;
	float dt = 0.f;                   /* chu ky mau, uoc luong lai tu so mau thuc te */
	ImuIntegral integral;
	bool clip[3] = {};
	float temperature = 0.f;
	float accel_lp[3] = {};
	float still_time = 0.f;
	int64_t rate_t0 = 0;
	uint32_t rate_n = 0;
	int64_t last_data = 0;
	int stuck = 0;
	std::atomic<uint32_t> bad_header{}, fifo_faults{};
	std::atomic<uint8_t> last_header{};
	enum class Phase { Reset, Program, Enable, Flush, Running } phase = Phase::Reset;
	int64_t resume_us = 0;
	uint8_t last_frame[12] = {};
	ImuInfo info = {};
};

Imu s_imu[kImuCount];
QueueHandle_t s_queue;
std::atomic<uint32_t> s_queue_drops[kImuCount];

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
ImuInfo s_info[kImuCount]{};

void publish_info()
{
	portENTER_CRITICAL(&s_lock);
	for (int i = 0; i < kImuCount; ++i) { s_info[i] = s_imu[i].info; }
	portEXIT_CRITICAL(&s_lock);
}

ImuStats s_stats[kImuCount];
bool s_collect;

esp_err_t xfer(const Imu &imu, uint8_t addr, const uint8_t *tx, uint8_t *rx, size_t len)
{
	spi_transaction_t t = {};
	uint8_t out[64] = {}, in[64] = {};
	if (len > sizeof(out)) { return ESP_ERR_INVALID_SIZE; }
	t.addr = addr;
	t.length = len * 8;
	if (tx) { memcpy(out, tx, len); }
	t.tx_buffer = out;
	t.rx_buffer = in;
	const esp_err_t err = spi_device_polling_transmit(imu.spi, &t);
	if (err == ESP_OK && rx) { memcpy(rx, in, len); }
	return err;
}

void write_reg(const Imu &imu, uint8_t reg, uint8_t val) { xfer(imu, reg, &val, nullptr, 1); }

uint8_t read_reg(const Imu &imu, uint8_t reg)
{
	uint8_t v = 0;
	xfer(imu, reg | 0x80, nullptr, &v, 1);
	return v;
}

Chip detect(const Imu &imu)
{
	for (int i = 0; i < 3; i++) {
		if (read_reg(imu, 0x75) == 0x47) { return Chip::Icm42688; }
		if (read_reg(imu, 0x72) == 0xE9) { return Chip::Icm45686; }
		/* 42688 giu trang thanh ghi qua lan khoi dong lai cua P4: dua ve trang 0 roi hoi lai.
		 * Ca hai chip deu duoc reset mem ngay sau khi nhan ra, nen ghi them nay vo hai. */
		write_reg(imu, 0x76, 0x00);
		vTaskDelay(pdMS_TO_TICKS(2));
	}
	return Chip::None;
}

void fifo_flush(Imu &imu)
{
	imu.integral.restart();
	imu.rate_t0 = 0;
	imu.still_time = 0.f;
	imu.stuck = 0;
	memset(imu.clip, 0, sizeof(imu.clip));
	if (imu.chip == Chip::Icm42688) {
		write_reg(imu, 0x4B, 0x02);                         /* SIGNAL_PATH_RESET: FIFO_FLUSH */
	} else {
		write_reg(imu, 0x20, read_reg(imu, 0x20) | 0x80);   /* FIFO_CONFIG2: FIFO_FLUSH */
	}
}

void program_sensor(Imu &imu);
void enable_fifo(Imu &imu);

/* The healthy lane must keep publishing during the other chip's 65 ms reset. */
void configure_step(Imu &imu)
{
	using Phase = Imu::Phase;
	const int64_t now = esp_timer_get_time();
	if (now < imu.resume_us) { return; }
	if (imu.phase == Phase::Reset) {
		if (imu.chip == Chip::Icm42688) {
			write_reg(imu, 0x76, 0x00);
			write_reg(imu, 0x11, 0x01);
		} else {
			write_reg(imu, 0x7F, 0x02);
		}
		imu.phase = Phase::Program;
		imu.resume_us = esp_timer_get_time() + 5000;
		return;
	}
	if (imu.phase == Phase::Program) {
		program_sensor(imu);
		imu.phase = Phase::Enable;
		imu.resume_us = esp_timer_get_time() + 50000;
		return;
	}
	if (imu.phase == Phase::Enable) {
		enable_fifo(imu);
		imu.phase = Phase::Flush;
		imu.resume_us = esp_timer_get_time() + 10000;
		return;
	}
	fifo_flush(imu);
	imu.last_data = esp_timer_get_time();
	imu.phase = Phase::Running;
}

void program_sensor(Imu &imu)
{
	if (imu.chip == Chip::Icm42688) {
		write_reg(imu, 0x4C, 0x33);       /* big endian, dem FIFO theo byte, tat I2C */
		/* Tat adaptive full-scale range (INTF_CONFIG1 bit 7:6 = 01) nhu PX4: de bat thi gyro co the bi do. */
		write_reg(imu, 0x4D, (read_reg(imu, 0x4D) & ~0x80) | 0x40);
		write_reg(imu, 0x4F, 0x05);       /* gyro 2000 dps, 2 kHz */
		write_reg(imu, 0x50, 0x05);       /* accel 16 g, 2 kHz */
		/* Loc chong chong pho 585 Hz nhu driver PX4 (gyro: bank 1, accel: bank 2). */
		write_reg(imu, 0x76, 0x01);
		write_reg(imu, 0x0C, 13);         /* GYRO_AAF_DELT */
		write_reg(imu, 0x0D, 170);        /* GYRO_AAF_DELTSQR[7:0] */
		write_reg(imu, 0x0E, 0x80);       /* GYRO_AAF_BITSHIFT=8, DELTSQR[11:8]=0 */
		write_reg(imu, 0x76, 0x02);
		write_reg(imu, 0x03, 13 << 1);    /* ACCEL_AAF_DELT, bat AAF */
		write_reg(imu, 0x04, 170);
		write_reg(imu, 0x05, 0x80);
		write_reg(imu, 0x76, 0x00);
		write_reg(imu, 0x4E, 0x0F);       /* accel + gyro low noise */
	} else {
		write_reg(imu, 0x1C, 0x05);       /* gyro 4000 dps, 1600 Hz */
		write_reg(imu, 0x1B, 0x05);       /* accel 32 g, 1600 Hz */
		write_reg(imu, 0x10, 0x0F);       /* accel + gyro low noise */
	}
}

void enable_fifo(Imu &imu)
{
	if (imu.chip == Chip::Icm42688) {
		write_reg(imu, 0x5F, 0x17);       /* FIFO: 20 bit + nhiet do + gyro + accel */
		write_reg(imu, 0x16, 0x40);       /* FIFO stream */
		imu.dt = 1.f / 2000.f;
	} else {
		write_reg(imu, 0x21, 0x00);
		write_reg(imu, 0x1D, 0x07);       /* bypass, do sau 2K */
		write_reg(imu, 0x1D, 0x47);       /* stream */
		write_reg(imu, 0x21, 0x0E);       /* 20 bit + gyro + accel */
		write_reg(imu, 0x21, 0x0F);       /* bat FIFO */
		imu.dt = 1.f / 1600.f;
	}
}

int fifo_frames(const Imu &imu)
{
	uint8_t b[2];
	if (imu.chip == Chip::Icm42688) {
		if (xfer(imu, 0x2E | 0x80, nullptr, b, 2) != ESP_OK) { return -1; }
		return (b[0] << 8 | b[1]) / kFrame;       /* dem byte, big endian */
	}
	if (xfer(imu, 0x12 | 0x80, nullptr, b, 2) != ESP_OK) { return -1; }
	return b[1] << 8 | b[0];                          /* dem goi, little endian */
}

/* Ghep 20 bit co dau: hi[19:12], mid[11:4], lo[3:0]. */
int32_t reassemble(uint8_t hi, uint8_t mid, uint8_t lo)
{
	uint32_t x = (uint32_t)hi << 12 | (uint32_t)mid << 4 | (lo & 0x0F);
	if (hi & 0x80) { x |= 0xFFF00000u; }
	return (int32_t)x;
}

/*
 * Chieu lap tren module: giong driver PX4 (lat y,z) roi -R 27 (42688) / -R 12 (45686)
 * trong rc.board_sensors cua ban A.
 */
void to_body(Chip chip, const float in[3], float out[3])
{
	if (chip == Chip::Icm42688) {
		out[0] = -in[1]; out[1] = in[0]; out[2] = in[2];
	} else {
		out[0] = -in[0]; out[1] = -in[1]; out[2] = in[2];
	}
}

void process_frame(int index, const uint8_t *f, const Calibration &cal)
{
	Imu &imu = s_imu[index];
	const bool is_42688 = imu.chip == Chip::Icm42688;
	const float accel_lsb = kOneG / (is_42688 ? 32768.f : 16384.f);
	const float gyro_lsb = kDegToRad / (is_42688 ? 262.144f : 131.072f);
	float raw_a[3], raw_g[3];
	bool clip[3];

	for (int i = 0; i < 3; i++) {
		const uint8_t *a = &f[1 + 2 * i], *g = &f[7 + 2 * i];
		const uint8_t ext = f[17 + i];
		/* 42688 big endian, 45686 little endian. */
		const int32_t av = is_42688 ? reassemble(a[0], a[1], ext >> 4) : reassemble(a[1], a[0], ext >> 4);
		const int32_t gv = is_42688 ? reassemble(g[0], g[1], ext) : reassemble(g[1], g[0], ext);
		if (av == -524288 || gv == -524288) { return; }   /* mau khong hop le */
		raw_a[i] = av * accel_lsb;
		raw_g[i] = gv * gyro_lsb;
		clip[i] = av > 520000 || av < -520000;
	}

	const int16_t t = is_42688 ? (int16_t)(f[13] << 8 | f[14]) : (int16_t)(f[14] << 8 | f[13]);
	imu.temperature = t / (is_42688 ? 132.48f : 128.f) + 25.f;

	float accel[3], gyro[3], clip_body[3], clip_in[3] = {(float)clip[0], (float)clip[1], (float)clip[2]};
	to_body(imu.chip, raw_a, accel);
	to_body(imu.chip, raw_g, gyro);
	to_body(imu.chip, clip_in, clip_body);

	portENTER_CRITICAL(&s_lock);
	if (s_collect) {
		ImuStats &s = s_stats[index];
		s.n++;
		for (int i = 0; i < 3; i++) {
			s.gyro_sum[i] += gyro[i];
			s.gyro_sq[i] += (double)gyro[i] * gyro[i];
			s.accel_sum[i] += accel[i];
			s.accel_sq[i] += (double)accel[i] * accel[i];
		}
	}
	portEXIT_CRITICAL(&s_lock);

	orient_feed_gyro(index, gyro, imu.dt);

	orient_apply(index, clip_body); /* co bao hoa theo truc cung phai xoay */
	for (int i = 0; i < 3; i++) {
		gyro[i] -= cal.gyro_off[index][i];
		accel[i] = (accel[i] - cal.accel_off[index][i]) * cal.accel_scale[index][i];
		if (clip_body[i] != 0.f) {
			imu.clip[i] = true;
			imu.info.clipping++;
		}
		imu.accel_lp[i] += 0.02f * (accel[i] - imu.accel_lp[i]);
		imu.info.vibration[i] += 0.005f * (fabsf(accel[i] - imu.accel_lp[i]) - imu.info.vibration[i]);
	}

	orient_apply(index, gyro); /* kRotImu0, kRotImu1 = 0, 1 */
	orient_apply(index, accel);
	imu.integral.put(matrix::Vector3f(gyro[0], gyro[1], gyro[2]),
	                 matrix::Vector3f(accel[0], accel[1], accel[2]), imu.dt);

	const float gyro_norm = sqrtf(gyro[0] * gyro[0] + gyro[1] * gyro[1] + gyro[2] * gyro[2]);
	const float acc_norm = sqrtf(accel[0] * accel[0] + accel[1] * accel[1] + accel[2] * accel[2]);
	const bool still = gyro_norm < 0.1f && fabsf(acc_norm - kOneG) < 0.5f;
	imu.still_time = still ? imu.still_time + imu.dt : 0.f;
}

void publish(int index, int64_t now)
{
	Imu &imu = s_imu[index];
	matrix::Vector3f dang, dvel;
	uint32_t dt_g = 0;
	if (!imu.integral.take(imu.dt, dang, dvel, dt_g)) { return; }

	SensorMsg msg = {};
	msg.type = SensorType::Imu;
	msg.instance = index;
	msg.time_us = now;
	msg.dt = dt_g * 1e-6f;
	for (int i = 0; i < 3; i++) {
		msg.v[i] = dang(i);
		msg.dvel[i] = dvel(i);
		msg.clip[i] = imu.clip[i];
		imu.clip[i] = false;
	}
	msg.aux[0] = imu.temperature;
	msg.at_rest = imu.still_time > 1.f;
	if (xQueueSend(s_queue, &msg, 0) != pdTRUE) { ++s_queue_drops[index]; }
}

void poll(int index, const Calibration &cal)
{
	Imu &imu = s_imu[index];
	int frames = fifo_frames(imu);
	const int64_t now = esp_timer_get_time();

	if (frames < 0 || frames >= 2048 / kFrame - 2) {   /* loi hoac tran FIFO */
		imu.fifo_faults++;
		imu.info.errors++;
		fifo_flush(imu);
		return;
	}
	const int available = frames;
	if (frames > kMaxFramesPerPoll) { frames = kMaxFramesPerPoll; }

	int done = 0;
	while (done < frames) {
		const int n = frames - done < kFramesPerXfer ? frames - done : kFramesPerXfer;
		uint8_t buf[kFrame * kFramesPerXfer];
		const uint8_t reg = imu.chip == Chip::Icm42688 ? 0x30 : 0x14;
		if (xfer(imu, reg | 0x80, nullptr, buf, n * kFrame) != ESP_OK) {
			imu.info.errors++;
			fifo_flush(imu);
			return;
		}
		for (int i = 0; i < n; i++) {
			const uint8_t *f = buf + i * kFrame;
			/* Header: khong rong (bit7), co accel, gyro va du lieu 20 bit. */
			if ((f[0] & 0xF0) != 0x70) {
				++imu.bad_header;
				imu.last_header = f[0];
				imu.info.errors++;
				fifo_flush(imu);
				return;
			}
			/* Du lieu y het nhau lien tuc = chip treo. */
			imu.stuck = memcmp(f + 1, imu.last_frame, sizeof(imu.last_frame)) == 0 ? imu.stuck + 1 : 0;
			memcpy(imu.last_frame, f + 1, sizeof(imu.last_frame));
			if (imu.stuck < 200) {
				process_frame(index, f, cal);
				imu.last_data = now;
				publish(index, now - (int64_t)((available - done - 1 - i) * imu.dt * 1e6f));
			} else if (imu.stuck == 200) {
				imu.integral.restart();
				imu.still_time = 0.f;
			}
			imu.rate_n++;
		}
		done += n;
	}

	/* Dong ho trong cua chip lech vai %: do lai chu ky mau moi 2 giay. */
	if (imu.rate_t0 == 0) {
		imu.rate_t0 = now;
		imu.rate_n = 0;
	} else if (now - imu.rate_t0 > 2000000 && imu.rate_n > 0) {
		const float measured = (now - imu.rate_t0) * 1e-6f / imu.rate_n;
		const float nominal = imu.chip == Chip::Icm42688 ? 1.f / 2000.f : 1.f / 1600.f;
		if (measured > nominal * 0.95f && measured < nominal * 1.05f) {
			imu.dt += 0.3f * (measured - imu.dt);
		}
		imu.info.rate_hz = 1.f / measured;
		imu.rate_t0 = now;
		imu.rate_n = 0;
	}
}

void task(void *arg)
{
	TickType_t wake = xTaskGetTickCount();
	Calibration cal = settings_get_cal();
	for (auto &imu : s_imu) {
		if (imu.chip != Chip::None) {
			fifo_flush(imu); /* FIFO chip truoc da day trong luc cau hinh chip sau */
			imu.last_data = esp_timer_get_time();
		}
	}
	for (uint32_t n = 0;; n++) {
		if (!xTaskDelayUntil(&wake, pdMS_TO_TICKS(1))) { wake = xTaskGetTickCount(); }
		if (n % 100 == 0) { cal = settings_get_cal(); }

		for (int i = 0; i < kImuCount; i++) {
			Imu &imu = s_imu[i];
			if (imu.chip == Chip::None) { continue; }
			if (imu.phase != Imu::Phase::Running) { configure_step(imu); continue; }
			poll(i, cal);

			/* 500 ms khong co mau hop le: cau hinh lai chip. */
			const int64_t now = esp_timer_get_time();
			if (now - imu.last_data > 500000) {
				imu.info.errors++;
				imu.phase = Imu::Phase::Reset;
			}
		}
		if (n % 50 == 0) { publish_info(); }
	}
}
} // namespace

esp_err_t imu_start(QueueHandle_t queue)
{
	s_queue = queue;

	spi_bus_config_t bus = {};
	bus.sclk_io_num = CONFIG_UAVLINK_IMU_PIN_SCK;
	bus.mosi_io_num = CONFIG_UAVLINK_IMU_PIN_MOSI;
	bus.miso_io_num = CONFIG_UAVLINK_IMU_PIN_MISO;
	bus.quadwp_io_num = -1;
	bus.quadhd_io_num = -1;
	ESP_RETURN_ON_ERROR(spi_bus_initialize(BOARD_IMU_SPI_HOST, &bus, SPI_DMA_DISABLED), TAG, "spi bus");

	s_imu[0].cs = CONFIG_UAVLINK_IMU_PIN_CS1;
	s_imu[1].cs = CONFIG_UAVLINK_IMU_PIN_CS2;

	/* Them ca hai thiet bi truoc khi noi chuyen, de CS cua chip kia o muc cao. */
	for (auto &imu : s_imu) {
		spi_device_interface_config_t dev = {};
		dev.address_bits = 8;
		dev.mode = 3;
		dev.clock_speed_hz = CONFIG_UAVLINK_IMU_SPI_HZ;
		dev.cs_ena_posttrans = 2;
		dev.spics_io_num = imu.cs;
		dev.queue_size = 1;
		ESP_RETURN_ON_ERROR(spi_bus_add_device(BOARD_IMU_SPI_HOST, &dev, &imu.spi), TAG, "spi device");
	}
	vTaskDelay(pdMS_TO_TICKS(50));

	int found = 0;
	for (int i = 0; i < kImuCount; i++) {
		Imu &imu = s_imu[i];
		imu.chip = detect(imu);
		if (imu.chip == Chip::None && read_reg(imu, 0x01) == 0x6A) {
			ESP_LOGE(TAG, "CS%d (GPIO%d): chip la SC7U22 (Silan), khong phai ICM-42688-P; chua ho tro", i + 1, imu.cs);
			continue;
		}
		if (imu.chip == Chip::None) {
			ESP_LOGW(TAG, "CS%d (GPIO%d): khong thay IMU (reg 0x75=0x%02x, reg 0x72=0x%02x)", i + 1, imu.cs,
			         read_reg(imu, 0x75), read_reg(imu, 0x72));
			continue;
		}
		imu.info.present = true;
		imu.info.name = imu.chip == Chip::Icm42688 ? "ICM-42688-P" : "ICM-45686";
		while (imu.phase != Imu::Phase::Running) {
			configure_step(imu);
			vTaskDelay(1);
		}
		ESP_LOGI(TAG, "CS%d: %s", i + 1, imu.info.name);
		found++;
	}
	ESP_RETURN_ON_FALSE(found > 0, ESP_ERR_NOT_FOUND, TAG, "khong co IMU nao (kiem tra day va nguon 3V3)");

	publish_info();
	const BaseType_t ok = xTaskCreatePinnedToCore(task, "imu", 6144, nullptr, configMAX_PRIORITIES - 1, nullptr, 1);
	return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

ImuInfo imu_info(int instance)
{
	portENTER_CRITICAL(&s_lock);
	const auto result = s_info[instance];
	portEXIT_CRITICAL(&s_lock);
	return result;
}
void imu_fifo_stats(int index, uint32_t &bad, uint32_t &faults, uint8_t &header)
{
	const auto &imu = s_imu[index];
	bad = imu.bad_header;
	faults = imu.fifo_faults;
	header = imu.last_header;
}

uint32_t imu_queue_drops(int instance) { return s_queue_drops[instance].load(); }

void imu_collect_start()
{
	portENTER_CRITICAL(&s_lock);
	memset(s_stats, 0, sizeof(s_stats));
	s_collect = true;
	portEXIT_CRITICAL(&s_lock);
}

void imu_collect_stop(ImuStats out[kImuCount])
{
	portENTER_CRITICAL(&s_lock);
	s_collect = false;
	memcpy(out, s_stats, sizeof(s_stats));
	portEXIT_CRITICAL(&s_lock);
}
