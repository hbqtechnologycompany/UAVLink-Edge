#include "net_eth.h"

#include "board_p4_nano.h"
#include "esp_check.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "sdkconfig.h"

/* Cam vao router: xin IP (DHCP) va di Internet qua day. Khong ai cap IP (noi thang Pixhawk):
 * sau DHCP_WAIT_US dung IP tinh, khong gateway, default route van thuoc Wi-Fi. */
#define DHCP_WAIT_US (15 * 1000 * 1000)

static const char *TAG = "net_eth";
static esp_netif_t *s_netif;
static esp_timer_handle_t s_fallback;
static bool s_static;

static void use_static(void *arg)
{
    esp_netif_ip_info_t ip = {0};
    if (esp_netif_str_to_ip4(CONFIG_UAVLINK_ETH_IP, &ip.ip) != ESP_OK
        || esp_netif_str_to_ip4(CONFIG_UAVLINK_ETH_NETMASK, &ip.netmask) != ESP_OK) {
        ESP_LOGE(TAG, "IP tinh cau hinh sai");
        return;
    }
    s_static = true;
    ESP_LOGW(TAG, "khong co DHCP, dung IP tinh %s", CONFIG_UAVLINK_ETH_IP);
    esp_netif_dhcpc_stop(s_netif);
    esp_netif_set_ip_info(s_netif, &ip);
}

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT) {
        const ip_event_got_ip_t *ev = data;
        if (!s_static) {
            esp_timer_stop(s_fallback);
            /* Day mang on dinh hon Wi-Fi nen cho di truoc; rut day thi tu tra lai cho Wi-Fi. */
            esp_netif_set_default_netif(s_netif);
        }
        ESP_LOGI(TAG, "IP " IPSTR, IP2STR(&ev->ip_info.ip));
    } else if (id == ETHERNET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "da cam day, dang xin IP");
        esp_timer_stop(s_fallback);
        esp_timer_start_once(s_fallback, DHCP_WAIT_US);
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "rut day");
        esp_timer_stop(s_fallback);
        s_static = false;
        esp_netif_dhcpc_start(s_netif); /* lan cam sau lai thu DHCP */
    }
}

const char *net_eth_ip(void)
{
    static char text[16];
    esp_netif_ip_info_t ip = {0};
    text[0] = '\0';
    if (s_netif && esp_netif_is_netif_up(s_netif) && esp_netif_get_ip_info(s_netif, &ip) == ESP_OK && ip.ip.addr) {
        esp_ip4addr_ntoa(&ip.ip, text, sizeof(text));
    }
    return text;
}

esp_err_t net_eth_start(void)
{
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = BOARD_ETH_PHY_ADDR;
    phy_config.reset_gpio_num = BOARD_ETH_PHY_RST_GPIO;

    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_config.smi_gpio.mdc_num = BOARD_ETH_MDC_GPIO;
    emac_config.smi_gpio.mdio_num = BOARD_ETH_MDIO_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
    ESP_RETURN_ON_FALSE(mac && phy, ESP_FAIL, TAG, "tao MAC/PHY loi");

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth = NULL;
    ESP_RETURN_ON_ERROR(esp_eth_driver_install(&eth_config, &eth), TAG, "driver install");

    esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
    s_netif = esp_netif_new(&netif_config);
    ESP_RETURN_ON_FALSE(s_netif, ESP_ERR_NO_MEM, TAG, "tao netif loi");
    ESP_RETURN_ON_ERROR(esp_netif_attach(s_netif, esp_eth_new_netif_glue(eth)), TAG, "netif attach");

    const esp_timer_create_args_t timer = {.callback = use_static, .name = "eth_static"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer, &s_fallback), TAG, "timer");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL), TAG, "event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_eth_event, NULL), TAG, "event");
    return esp_eth_start(eth);
}
