#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Dashboard tai http://<ip-P4>/ . Goi sau esp_netif_init va console_start. */
/* Goi som nhat co the: giu nhat ky gan day cho trang web. */
void web_log_start(void);
esp_err_t web_start(void);

/* Moi giay mot lan (task "net"): bo cac may xem da im lang. */
void web_tick(void);

#ifdef __cplusplus
}
#endif
