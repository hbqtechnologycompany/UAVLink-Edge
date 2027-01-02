/**
 * @file hbq_ble_protocol.h
 * @brief JSON "Command" router for HBQ app over BLE Notify/Write.
 *
 * Request:  {"Command":"<name>", ...}
 * Response: {"Response":"<name>", ...} or {"Error":"..."}
 */
#ifndef HBQ_BLE_PROTOCOL_H_
#define HBQ_BLE_PROTOCOL_H_

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Handler fills @p resp; library sends chunked Notify and frees JSON objects. */
typedef void (*hbq_ble_cmd_handler_t)(cJSON *req, cJSON *resp);

#define HBQ_BLE_MAX_COMMANDS      24
#define HBQ_BLE_REQUEST_MAX       767
#define HBQ_BLE_CHUNK_SIZE_DEFAULT 200
#define HBQ_BLE_CHUNK_DELAY_MS     20

esp_err_t hbq_ble_protocol_init(void);

/**
 * Register a command handler. @p name must remain valid (string literal OK).
 * Returns ESP_ERR_NO_MEM if table full, ESP_ERR_INVALID_ARG on bad args,
 * ESP_ERR_INVALID_STATE if name already registered.
 */
esp_err_t hbq_ble_register_command(const char *name, hbq_ble_cmd_handler_t handler);

/** Chunked JSON Notify to the connected HBQ app. */
void hbq_ble_send_json_response(cJSON *resp);

/**
 * Enqueue a malloc'd UTF-8 JSON string for the worker (takes ownership).
 * Used by the NimBLE write callback; product code rarely needs this.
 */
bool hbq_ble_protocol_enqueue_rx(char *json_str);

#ifdef __cplusplus
}
#endif

#endif /* HBQ_BLE_PROTOCOL_H_ */
