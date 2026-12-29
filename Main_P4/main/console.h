#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif
/** Console lenh qua cong serial: status, cal, param, output, log. */
esp_err_t console_start(void);
/** Lenh tu trang web: chi nhung lenh cho phep, ket qua in bang con_printf. */
int console_web(const char *line);
#ifdef __cplusplus
}
#endif
