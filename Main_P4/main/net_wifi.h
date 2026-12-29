#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_wifi_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Wi-Fi qua ESP32-C6 (esp_hosted). Khong chan. */
esp_err_t net_wifi_start(void);

/** Chuyen sang mang khac ngay (khong khoi dong lai). Thuc hien sau 1 giay de tra loi web kip gui di. */
esp_err_t net_wifi_join(const char *ssid, const char *pass);

/** Xoa moi mang da nho (ke ca mang dang dung). */
void net_wifi_forget(void);

/** Ket qua lan quet gan nhat (khong quet lai). */
const wifi_ap_record_t *net_wifi_last_scan(int *count);

/** So lan board tu khoi dong lai vi mat Wi-Fi, tinh tu lan cap nguon. */
unsigned net_wifi_restart_count(void);

/** Xin task Wi-Fi quet mang (bo qua neu dang ket noi do). net_wifi_scan_count tang khi co ket qua moi. */
void net_wifi_request_scan(void);
unsigned net_wifi_scan_count(void);

/** Vi sao lan thu gan nhat that bai, "" neu khong co loi. */
const char *net_wifi_last_error(void);

#ifdef __cplusplus
}
#endif
