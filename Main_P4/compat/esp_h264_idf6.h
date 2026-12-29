/*
 * esp_h264 1.4.x goi esp_efuse_is_flash_encryption_enabled() khi IDF >= 6.0, nhung ban
 * IDF 6.0 dang dung chi co esp_flash_encryption_enabled(). Header nay duoc ep include
 * cho rieng component esp_h264 (xem CMakeLists.txt cua du an).
 */
#pragma once

#include <stdbool.h>

bool esp_flash_encryption_enabled(void);
#define esp_efuse_is_flash_encryption_enabled esp_flash_encryption_enabled
