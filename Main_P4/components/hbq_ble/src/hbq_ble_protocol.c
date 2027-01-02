/**
 * @file hbq_ble_protocol.c
 * @brief JSON Command router + chunked Notify responses for HBQ app.
 */
#include "hbq_ble_protocol.h"
#include "hbq_ble.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "HBQ_BLE_PROTO";

typedef struct {
    const char *name;
    hbq_ble_cmd_handler_t handler;
} hbq_ble_route_t;

static QueueHandle_t s_rx_queue;
static hbq_ble_route_t s_routes[HBQ_BLE_MAX_COMMANDS];
static int s_route_count;
static bool s_worker_started;

void hbq_ble_send_json_response(cJSON *resp)
{
    if (!resp) {
        return;
    }

    char *json_str = cJSON_PrintUnformatted(resp);
    if (!json_str) {
        ESP_LOGE(TAG, "cJSON_PrintUnformatted failed");
        return;
    }

    int total_len = (int)strlen(json_str);
    int bytes_sent = 0;
    const int capacity = hbq_ble_notify_capacity();
    const int chunk_size = capacity < HBQ_BLE_CHUNK_SIZE_DEFAULT ? capacity : HBQ_BLE_CHUNK_SIZE_DEFAULT;

    ESP_LOGI(TAG, "chunked TX %d bytes", total_len);

    while (chunk_size > 0 && bytes_sent < total_len && hbq_ble_is_notify_enabled()) {
        int remain = total_len - bytes_sent;
        int len_to_send = (remain > chunk_size) ? chunk_size : remain;
        hbq_ble_send_notify((const uint8_t *)(json_str + bytes_sent), (uint16_t)len_to_send);
        bytes_sent += len_to_send;
        if (bytes_sent < total_len) { vTaskDelay(pdMS_TO_TICKS(HBQ_BLE_CHUNK_DELAY_MS)); }
    }

    free(json_str);
}

esp_err_t hbq_ble_register_command(const char *name, hbq_ble_cmd_handler_t handler)
{
    if (!name || !name[0] || !handler) {
        return ESP_ERR_INVALID_ARG;
    }

    for (int i = 0; i < s_route_count; i++) {
        if (strcmp(s_routes[i].name, name) == 0) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    if (s_route_count >= HBQ_BLE_MAX_COMMANDS) {
        return ESP_ERR_NO_MEM;
    }

    s_routes[s_route_count].name = name;
    s_routes[s_route_count].handler = handler;
    s_route_count++;
    return ESP_OK;
}

bool hbq_ble_protocol_enqueue_rx(char *json_str)
{
    if (!json_str || !s_rx_queue) {
        return false;
    }
    if (xQueueSend(s_rx_queue, &json_str, pdMS_TO_TICKS(10)) != pdTRUE) {
        return false;
    }
    return true;
}

static void hbq_ble_worker_task(void *pv)
{
    (void)pv;
    char *rx_json_str = NULL;

    while (1) {
        if (xQueueReceive(s_rx_queue, &rx_json_str, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* khong in: co mat khau va token */

        cJSON *resp = cJSON_CreateObject();
        cJSON *req = cJSON_ParseWithOpts(rx_json_str, NULL, true);

        if (req) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "Id");
            if (cJSON_IsNumber(id) && id->valuedouble >= 1 && id->valuedouble <= UINT32_MAX &&
                id->valuedouble == (uint32_t)id->valuedouble) {
                cJSON_AddNumberToObject(resp, "Id", id->valuedouble);
            }
            cJSON *cmd = cJSON_GetObjectItem(req, "Command");
            if (cmd && cJSON_IsString(cmd) && cmd->valuestring) {
                bool found = false;
                for (int i = 0; i < s_route_count; i++) {
                    if (strcmp(cmd->valuestring, s_routes[i].name) == 0) {
                        s_routes[i].handler(req, resp);
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    cJSON_AddStringToObject(resp, "Error", "Command Not Found");
                }
            } else {
                cJSON_AddStringToObject(resp, "Error", "No 'Command' specified");
            }
            cJSON_Delete(req);
        } else {
            cJSON_AddStringToObject(resp, "Error", "Invalid JSON Format");
        }

        hbq_ble_send_json_response(resp);
        cJSON_Delete(resp);
        free(rx_json_str);
        rx_json_str = NULL;
    }
}

esp_err_t hbq_ble_protocol_init(void)
{
    if (!s_rx_queue) {
        s_rx_queue = xQueueCreate(10, sizeof(char *));
        if (!s_rx_queue) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (!s_worker_started) {
        BaseType_t ok = xTaskCreate(hbq_ble_worker_task, "hbq_ble_worker",
                                    6144, NULL, 2, NULL);
        if (ok != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
        s_worker_started = true;
    }

    return ESP_OK;
}
