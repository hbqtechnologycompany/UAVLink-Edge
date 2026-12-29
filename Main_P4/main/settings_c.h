#pragma once

#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
/** Doc hieu chuan va cau hinh tu NVS (goi sau nvs_flash_init). */
void settings_init(void);

/* Wi-Fi STA: gia tri luu trong NVS, chua luu thi lay tu menuconfig. */
void settings_get_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len);
esp_err_t settings_set_wifi(const char *ssid, const char *pass);
#ifdef __cplusplus
}
#endif
