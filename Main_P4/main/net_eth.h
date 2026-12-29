#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Bat Ethernet voi IP tinh, dung cho duong noi toi Pixhawk. */
esp_err_t net_eth_start(void);

/** IP hien tai cua cong mang, "" neu chua co. */
const char *net_eth_ip(void);

#ifdef __cplusplus
}
#endif
