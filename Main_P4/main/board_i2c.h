#pragma once

#include "driver/i2c_master.h"

/* I2C0 (SDA7/SCL8) dung chung cho SCCB cua camera va cam bien tren module IMU. */
esp_err_t board_i2c_get(i2c_master_bus_handle_t *bus);
