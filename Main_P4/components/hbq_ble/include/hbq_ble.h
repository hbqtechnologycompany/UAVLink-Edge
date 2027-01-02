/**
 * @file hbq_ble.h
 * @brief Reusable NimBLE GATT transport for HBQ mobile app (Nordic UART UUIDs).
 *
 * Wire protocol with the HBQ app:
 *   - Service  6e400001-b5a3-f393-e0a9-e50e24dcca9e
 *   - Write RX 6e400002-...  (app -> device, UTF-8 JSON)
 *   - Notify TX 6e400003-... (device -> app)
 *   - Advertise name typically: HBQ.<profile>_<SN>
 */
#ifndef HBQ_BLE_H_
#define HBQ_BLE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Preferred advertising name length (scan response limit ~31 bytes). */
#define HBQ_BLE_NAME_MAX 31
#define HBQ_BLE_ADV_URI_MAX 8

typedef struct {
    /** Advertising / GAP device name (e.g. "HBQ.eNode_Gen2_ABC123"). */
    const char *device_name;
    /** Advertising interval min/max in 0.625 ms units. 0 = use defaults (0x20 / 0x40). */
    uint16_t adv_itvl_min;
    uint16_t adv_itvl_max;
    /** Optional URI data provider called by the NimBLE host (up to 8 bytes). */
    uint8_t (*adv_uri)(uint8_t data[HBQ_BLE_ADV_URI_MAX]);
} hbq_ble_config_t;

#define HBQ_BLE_CONFIG_DEFAULT() { \
    .device_name = "HBQ.DEVICE", \
    .adv_itvl_min = 0, \
    .adv_itvl_max = 0, \
    .adv_uri = NULL, \
}

/**
 * Init NimBLE host + NUS-like GATT + JSON protocol worker.
 * Call hbq_ble_register_command() before or after init (before first RX).
 */
esp_err_t hbq_ble_init(const hbq_ble_config_t *cfg);

/** Stop NimBLE and free host resources (e.g. before OTA). */
esp_err_t hbq_ble_deinit(void);

/** Update advertising name (applies on next advertise). Truncates to HBQ_BLE_NAME_MAX. */
void hbq_ble_set_device_name(const char *name);

void hbq_ble_adv_start(void);
void hbq_ble_adv_stop(void);

/** Low-level Notify TX (raw bytes). Prefer hbq_ble_send_json_response() for JSON. */
void hbq_ble_send_notify(const uint8_t *data, uint16_t len);

bool hbq_ble_is_connected(void);
bool hbq_ble_is_notify_enabled(void);
uint16_t hbq_ble_notify_capacity(void);

#ifdef __cplusplus
}
#endif

#endif /* HBQ_BLE_H_ */
