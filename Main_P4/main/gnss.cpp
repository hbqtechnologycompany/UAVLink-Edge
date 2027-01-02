#include "gnss.h"

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "estimator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

namespace
{
constexpr uart_port_t kPorts[] = {UART_NUM_1, UART_NUM_2};
constexpr int kPins[] = {CONFIG_UAVLINK_GPS1_RX, CONFIG_UAVLINK_GPS2_RX};
constexpr int kMode = CONFIG_UAVLINK_GNSS_COUNT;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
GnssInfo s_info;

bool start_uart(int i)
{
	const int pin = kPins[i];
	bool console = false;
#ifdef CONFIG_ESP_CONSOLE_UART_NUM
	console = kPorts[i] == CONFIG_ESP_CONSOLE_UART_NUM;
#endif
	if (pin < 0 || (i == 1 && pin == kPins[0]) || console) {
		ESP_LOGW("gnss", "GPS%d: UART/RX chua cau hinh hoac bi trung", i + 1);
		return false;
	}
	const uart_config_t cfg = {
		.baud_rate = CONFIG_UAVLINK_GPS_BAUD, .data_bits = UART_DATA_8_BITS,
		.parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
		.flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT,
	};
	const auto port = kPorts[i];
	esp_err_t err = uart_param_config(port, &cfg);
	if (err == ESP_OK) { err = uart_set_pin(port, -1, pin, -1, -1, -1, -1); }
	if (err == ESP_OK) { err = uart_driver_install(port, 2048, 0, 0, nullptr, 0); }
	if (err != ESP_OK) { ESP_LOGW("gnss", "GPS%d: %s", i + 1, esp_err_to_name(err)); }
	return err == ESP_OK;
}

void task(void *)
{
	GnssInfo info = {};
	info.mode = kMode;
	for (int i = 0; i < kMode; ++i) { if (start_uart(i)) { info.uart_mask |= 1 << i; } }
	GnssParser parsers[2] = {};
	GnssSelector selector;
	EstimateSupervisor supervisor;
	TickType_t wake = xTaskGetTickCount();
	for (unsigned cycle = 0;; ++cycle) {
		for (int i = 0; i < kMode; ++i) {
			if (!(info.uart_mask & (1 << i))) { continue; }
			uint8_t bytes[512];
			const int length = uart_read_bytes(kPorts[i], bytes, sizeof(bytes), 0);
			const uint64_t stamp = esp_timer_get_time();
			for (int j = 0; j < length; ++j) {
				GnssFix fix;
				if (!parsers[i].feed(bytes[j], stamp, fix)) { continue; }
				if (!info.receiver[i].time_us || fix.tow_ms != info.receiver[i].tow_ms) {
					info.receiver[i] = fix;
				}
			}
		}
		const uint64_t now = esp_timer_get_time();
		info.nav = selector.step(kMode, now, info.receiver);
		if (cycle % 5 == 0) {
			const auto estimate = estimator_state();
			const uint64_t check_us = esp_timer_get_time();
			const bool attitude = estimate.tilt_ok && estimate.time_us && check_us >= estimate.time_us &&
			                      check_us - estimate.time_us <= 100000;
			info.estimate = supervisor.step(attitude, kMode > 0, info.nav.valid);
			estimator_diagnostics_tick(now);
		}
		portENTER_CRITICAL(&s_lock);
		s_info = info;
		portEXIT_CRITICAL(&s_lock);
		vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
	}
}
} // namespace

esp_err_t gnss_start()
{
	return xTaskCreatePinnedToCore(task, "nav_status", 5120, nullptr, 3, nullptr, 0) == pdPASS
	       ? ESP_OK : ESP_ERR_NO_MEM;
}

GnssInfo gnss_info()
{
	portENTER_CRITICAL(&s_lock);
	const GnssInfo result = s_info;
	portEXIT_CRITICAL(&s_lock);
	return result;
}

const char *estimate_phase_name(EstimatePhase phase)
{
	switch (phase) {
	case EstimatePhase::Aligning: return "aligning";
	case EstimatePhase::Attitude: return "attitude";
	case EstimatePhase::Navigation: return "navigation";
	case EstimatePhase::GpsHold: return "gps_lost";
	case EstimatePhase::ImuLost: return "imu_lost";
	}
	return "unknown";
}
