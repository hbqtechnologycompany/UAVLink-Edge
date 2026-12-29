#include "vibration.h"

#include <math.h>
#include <string.h>

#include "board_imu_a.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "iis3dwb";

namespace
{
constexpr int kBatch = 64;                 /* mau moi lan doc: 64 * 7 = 448 byte */
constexpr float kScale = 0.488e-3f * 9.80665f;  /* +-16 g */

spi_device_handle_t s_spi;
uint8_t *s_rx;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
VibrationInfo s_info;

esp_err_t read(uint8_t reg, void *rx, size_t len)
{
	spi_transaction_t t = {};
	t.addr = reg | 0x80;
	t.length = len * 8;
	t.rx_buffer = rx;
	return spi_device_transmit(s_spi, &t);
}

void write_reg(uint8_t reg, uint8_t val)
{
	spi_transaction_t t = {};
	t.addr = reg;
	t.length = 8;
	t.flags = SPI_TRANS_USE_TXDATA;
	t.tx_data[0] = val;
	spi_device_transmit(s_spi, &t);
}

void task(void *arg)
{
	double sum[3] = {}, sq[3] = {};
	float peak = 0.f, mean[3] = {};
	uint32_t n = 0;
	int64_t t0 = esp_timer_get_time();

	for (;;) {
		vTaskDelay(pdMS_TO_TICKS(2));
		for (int round = 0; round < 8; round++) {
			uint8_t *status = s_rx;
			if (read(0x3A, status, 2) != ESP_OK) { break; }
			const int avail = status[0] | (status[1] & 0x03) << 8;
			if (avail < kBatch) { break; }
			if (read(0x78, s_rx, kBatch * 7) != ESP_OK) { break; }

			for (int i = 0; i < kBatch; i++) {
				const uint8_t *s = s_rx + i * 7;
				if (s[0] >> 3 != 0x02) { continue; }   /* tag gia toc ke */
				float a[3];
				for (int k = 0; k < 3; k++) { a[k] = (int16_t)(s[2 + 2 * k] << 8 | s[1 + 2 * k]) * kScale; }
				a[0] = -a[0];                          /* -R 4: xoay yaw 180 */
				a[1] = -a[1];
				float ac = 0.f;
				for (int k = 0; k < 3; k++) {
					sum[k] += a[k];
					sq[k] += (double)a[k] * a[k];
					ac += (a[k] - mean[k]) * (a[k] - mean[k]);
				}
				if (ac > peak) { peak = ac; }
				n++;
			}
		}

		const int64_t now = esp_timer_get_time();
		if (now - t0 < 500000) { continue; }
		if (n > 0) {
			VibrationInfo info = {};
			info.present = true;
			for (int k = 0; k < 3; k++) {
				mean[k] = sum[k] / n;
				const double var = sq[k] / n - (sum[k] / n) * (sum[k] / n);
				info.mean[k] = mean[k];
				info.rms[k] = var > 0 ? sqrtf((float)var) : 0.f;
				sum[k] = sq[k] = 0;
			}
			info.peak = sqrtf(peak);
			info.rate_hz = n / ((now - t0) * 1e-6f);
			portENTER_CRITICAL(&s_lock);
			s_info = info;
			portEXIT_CRITICAL(&s_lock);
		}
		peak = 0.f;
		n = 0;
		t0 = now;
	}
}
} // namespace

esp_err_t vibration_start(void)
{
	spi_bus_config_t bus = {};
	bus.sclk_io_num = CONFIG_UAVLINK_VIB_PIN_SCK;
	bus.mosi_io_num = CONFIG_UAVLINK_VIB_PIN_MOSI;
	bus.miso_io_num = CONFIG_UAVLINK_VIB_PIN_MISO;
	bus.quadwp_io_num = -1;
	bus.quadhd_io_num = -1;
	bus.max_transfer_sz = kBatch * 7;
	ESP_RETURN_ON_ERROR(spi_bus_initialize(BOARD_VIB_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

	spi_device_interface_config_t dev = {};
	dev.address_bits = 8;
	dev.mode = 3;
	dev.clock_speed_hz = 8000000;          /* can ~1.5 Mbit/s cho 26.7 kHz */
	dev.spics_io_num = CONFIG_UAVLINK_VIB_PIN_CS;
	dev.queue_size = 1;
	ESP_RETURN_ON_ERROR(spi_bus_add_device(BOARD_VIB_SPI_HOST, &dev, &s_spi), TAG, "spi device");
	s_rx = (uint8_t *)spi_bus_dma_memory_alloc(BOARD_VIB_SPI_HOST, kBatch * 7, 0);
	ESP_RETURN_ON_FALSE(s_rx, ESP_ERR_NO_MEM, TAG, "dma");
	vTaskDelay(pdMS_TO_TICKS(20));

	ESP_RETURN_ON_ERROR(read(0x0F, s_rx, 1), TAG, "whoami");
	ESP_RETURN_ON_FALSE(s_rx[0] == 0x7B, ESP_ERR_NOT_FOUND, TAG, "khong thay IIS3DWB (id 0x%02x)", s_rx[0]);

	write_reg(0x12, 0x01);       /* CTRL3_C: soft reset */
	vTaskDelay(pdMS_TO_TICKS(5));
	write_reg(0x12, 0x44);       /* BDU, tu tang dia chi */
	write_reg(0x13, 0x04);       /* tat I2C */
	write_reg(0x15, 0x00);       /* ca ba truc */
	write_reg(0x10, 0xA4);       /* 26.7 kHz, +-16 g */
	write_reg(0x09, 0x0A);       /* FIFO ghi gia toc o 26.7 kHz */
	write_reg(0x0A, 0x06);       /* FIFO stream */
	s_info.present = true;
	ESP_LOGI(TAG, "IIS3DWB OK");

	const BaseType_t ok = xTaskCreatePinnedToCore(task, "vib", 4096, nullptr, 6, nullptr, 0);
	return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

VibrationInfo vibration_info(void)
{
	portENTER_CRITICAL(&s_lock);
	const VibrationInfo i = s_info;
	portEXIT_CRITICAL(&s_lock);
	return i;
}
