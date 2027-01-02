#include "board_i2c.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include <initializer_list>

#include "sdkconfig.h"

namespace
{
/*
 * Nap code hay bam reset chi khoi dong lai P4: cam bien van co dien va co the dang giua chung mot lan
 * doc. Chip do cho xung SCL de day tiep byte cu, lan doc dau tien se lech. Khong nhin SDA ma biet duoc
 * (no co the dang giu bit 1), nen LUON bom du 9 xung roi phat STOP de moi chip ve trang thai cho.
 */
void check_bus()
{
	const gpio_num_t sda = (gpio_num_t)CONFIG_UAVLINK_I2C_PIN_SDA, scl = (gpio_num_t)CONFIG_UAVLINK_I2C_PIN_SCL;
	for (gpio_num_t pin : {sda, scl}) {
		gpio_reset_pin(pin);
		gpio_set_level(pin, 1); /* truoc khi bat ngo ra: neu khong day bi keo thap mot nhip, chip hieu la START */
		gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD);
		gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);
	}
	esp_rom_delay_us(100);
	const int sda0 = gpio_get_level(sda), scl0 = gpio_get_level(scl);
	for (int i = 0; i < 9; i++) {
		gpio_set_level(scl, 0);
		esp_rom_delay_us(10);
		gpio_set_level(scl, 1);
		esp_rom_delay_us(10);
	}
	/* STOP: SDA len trong khi SCL cao. */
	gpio_set_level(scl, 0);
	esp_rom_delay_us(10);
	gpio_set_level(sda, 0);
	esp_rom_delay_us(10);
	gpio_set_level(scl, 1);
	esp_rom_delay_us(10);
	gpio_set_level(sda, 1);
	esp_rom_delay_us(50);
	if (sda0 && scl0) {
		ESP_LOGI("i2c", "SDA=1 SCL=1, bus binh thuong");
	} else if (gpio_get_level(sda) && gpio_get_level(scl)) {
		ESP_LOGW("i2c", "co chip dang giu bus tu lan chay truoc (SDA=%d SCL=%d), da go xong", sda0, scl0);
	} else {
		ESP_LOGE("i2c", "bus bi keo thap: SDA=%d SCL=%d, sau khi go SDA=%d SCL=%d (kiem tra day va nguon 3V3 cua module)",
		         sda0, scl0, gpio_get_level(sda), gpio_get_level(scl));
	}
}
} // namespace

esp_err_t board_i2c_get(i2c_master_bus_handle_t *bus)
{
	static i2c_master_bus_handle_t s_bus; /* chi goi tu task main */
	if (!s_bus) {
		check_bus();
		i2c_master_bus_config_t cfg = {};
		cfg.i2c_port = I2C_NUM_0;
		cfg.sda_io_num = (gpio_num_t)CONFIG_UAVLINK_I2C_PIN_SDA;
		cfg.scl_io_num = (gpio_num_t)CONFIG_UAVLINK_I2C_PIN_SCL;
		cfg.clk_source = I2C_CLK_SRC_DEFAULT;
		cfg.glitch_ignore_cnt = 12;
		cfg.intr_priority = 2;
		cfg.flags.enable_internal_pullup = true;
		const esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
		if (err != ESP_OK) { return err; }
	}
	*bus = s_bus;
	return ESP_OK;
}
