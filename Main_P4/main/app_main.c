#include "camera.h"
#include "cloud.h"
#include "console.h"
#include "edge_control_service.h"
#include "esp_err.h"
#include "estimator.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "gnss.h"
#include "net_eth.h"
#include "orient.h"
#include "net_wifi.h"
#include "nvs_flash.h"
#include "settings_c.h"
#include "telemetry.h"
#include "web.h"

static const char *TAG = "uavlink_p4";

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    err = web_auth_seed();
    if (err != ESP_OK) { ESP_LOGE(TAG, "Web RNG: %s", esp_err_to_name(err)); }
    web_log_start();
    settings_init();
    orient_init();

    /* EKF va bo giam sat cam bien chay rieng truoc khi khoi dong mang. */
    err = estimator_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Estimator: %s", esp_err_to_name(err));
    }
    err = gnss_start();
    if (err != ESP_OK) { ESP_LOGE(TAG, "GNSS: %s", esp_err_to_name(err)); }
    /* Console truoc mang: C6 loi thi van go lenh duoc. */
    err = console_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Console: %s", esp_err_to_name(err));
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Camera truoc Wi-Fi/Ethernet: bo ma hoa can khoi RAM noi lon khi chua ai chiem. */
    err = camera_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera: %s", esp_err_to_name(err));
    }

    /* Loi mot duong mang khong duoc lam chet duong con lai. */
    err = net_eth_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Ethernet: %s", esp_err_to_name(err));
    }
    err = net_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi: %s", esp_err_to_name(err));
    }

    err = cloud_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cloud: %s", esp_err_to_name(err));
    }

    err = web_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Web: %s", esp_err_to_name(err));
    }

    err = telemetry_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Telemetry: %s", esp_err_to_name(err));
    }

    err = edge_control_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Edge control: %s", esp_err_to_name(err));
    }
}
