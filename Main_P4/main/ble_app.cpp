#include "ble_app.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hbq_ble.h"
#include "hbq_ble_protocol.h"
#include "net_wifi.h"
#include "tbinfo.h"

static const char *TAG = "ble_app";

namespace
{
constexpr char kProfile[] = "UAVLink_P4_IMU"; /* device profile tren ThingsBoard */
char s_sn[13];
char s_name[32];

const char *str(cJSON *o, const char *key)
{
	const cJSON *v = cJSON_GetObjectItem(o, key);
	return cJSON_IsString(v) ? v->valuestring : nullptr;
}

/* Cho biet Wi-Fi hien tai; true neu da co IP (va dung SSID neu co yeu cau). */
bool wifi_up(const char *ssid, char *ip_out, size_t cap, int *rssi)
{
	wifi_ap_record_t ap = {};
	esp_netif_ip_info_t ip = {};
	esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
	if (!sta || esp_netif_get_ip_info(sta, &ip) != ESP_OK || ip.ip.addr == 0) { return false; }
	if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) { return false; }
	if (ssid && strcmp((const char *)ap.ssid, ssid) != 0) { return false; }
	snprintf(ip_out, cap, IPSTR, IP2STR(&ip.ip));
	*rssi = ap.rssi;
	return true;
}

void on_describe(cJSON *, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "ToolDescribe");
	cJSON_AddStringToObject(resp, "Protocol", "HBQ-MGMT");
	cJSON_AddNumberToObject(resp, "Version", 1);
	cJSON_AddStringToObject(resp, "Correlation", "Id");
	cJSON_AddStringToObject(resp, "Family", "UAVLink");
	cJSON_AddStringToObject(resp, "ConfigSchema", "hbq.uavlink.readonly.v1");
	cJSON_AddBoolToObject(resp, "ReadOnly", true);
	cJSON_AddNumberToObject(resp, "RequestMaxBytes", HBQ_BLE_REQUEST_MAX);
	cJSON_AddNumberToObject(resp, "ResponseMaxBytes", 1024);
	const char *commands[] = {"ToolDescribe", "DeviceInform", "GetStatus"};
	cJSON_AddItemToObject(resp, "Commands", cJSON_CreateStringArray(commands, 3));
}

/* Doc IP hien tai tu netif, khong quet song hay gui RPC toi C6 khi Tool hoi. */
esp_ip4_addr_t interface_ip(const char *key)
{
	esp_netif_t *netif = esp_netif_get_handle_from_ifkey(key);
	esp_netif_ip_info_t info = {};
	if (netif && esp_netif_is_netif_up(netif) && esp_netif_get_ip_info(netif, &info) == ESP_OK) {
		return info.ip;
	}
	return {};
}

/* 31 bytes: flags (3), NUS UUID (18), URI (10). 0x01 is the empty URI scheme;
 * U = Wi-Fi (zero means offline), E = Ethernet. IPv4 is unpadded base64url. */
uint8_t discovery_uri(uint8_t data[HBQ_BLE_ADV_URI_MAX])
{
	static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	auto ip = interface_ip("WIFI_STA_DEF");
	data[0] = 0x01;
	data[1] = 'U';
	if (!ip.addr) {
		ip = interface_ip("ETH_DEF");
		if (ip.addr) { data[1] = 'E'; }
	}
	const uint8_t a = esp_ip4_addr1(&ip), b = esp_ip4_addr2(&ip);
	const uint8_t c = esp_ip4_addr3(&ip), d = esp_ip4_addr4(&ip);
	data[2] = alphabet[a >> 2];
	data[3] = alphabet[((a & 3) << 4) | (b >> 4)];
	data[4] = alphabet[((b & 15) << 2) | (c >> 6)];
	data[5] = alphabet[c & 63];
	data[6] = alphabet[d >> 2];
	data[7] = alphabet[(d & 3) << 4];
	return HBQ_BLE_ADV_URI_MAX;
}

void add_network(cJSON *resp, bool status)
{
	const auto wifi = interface_ip("WIFI_STA_DEF");
	const auto address = wifi.addr ? wifi : interface_ip("ETH_DEF");
	char ip[16] = "";
	if (address.addr) { snprintf(ip, sizeof(ip), IPSTR, IP2STR(&address)); }
	if (ip[0]) { cJSON_AddStringToObject(resp, "IP", ip); }
	if (status) {
		cJSON *network = cJSON_AddObjectToObject(resp, "Network");
		cJSON_AddStringToObject(network, "interface", wifi.addr ? "Wi-Fi" : ip[0] ? "Ethernet" : "Unknown");
		cJSON_AddBoolToObject(network, "connected", ip[0] != '\0');
		cJSON_AddStringToObject(network, "ip", ip);
		cJSON *sta_status = cJSON_AddObjectToObject(resp, "WiFi");
		cJSON_AddBoolToObject(sta_status, "connected", wifi.addr != 0);
		cJSON_AddStringToObject(sta_status, "ip", wifi.addr ? ip : "");
	}
}

void on_status(cJSON *, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "GetStatus");
	add_network(resp, true);
}

void on_inform(cJSON *, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "DeviceInform");
	cJSON_AddStringToObject(resp, "Name", s_name);
	cJSON_AddStringToObject(resp, "DeviceProfile", kProfile);
	cJSON_AddStringToObject(resp, "Protocol", "http");
	cJSON_AddStringToObject(resp, "FW", esp_app_get_description()->version);
	cJSON_AddStringToObject(resp, "HW", "ESP32-P4-NANO");
	cJSON_AddStringToObject(resp, "SN", s_sn);
	cJSON_AddObjectToObject(resp, "Channel"); /* khong co kenh do: ThingsBoard chi giu thong tin co dinh */
	add_network(resp, false);
}

void on_scan(cJSON *, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "WifiScan");
	cJSON *arr = cJSON_AddArrayToObject(resp, "Networks");
	/* App chi cho khoang 5 s: tra ngay ket qua da co, quet moi o nen cho lan sau.
	 * Chi task Wi-Fi duoc quet; chua co ket qua nao thi cho toi da 4 s. */
	int n = 0;
	const wifi_ap_record_t *ap = net_wifi_last_scan(&n);
	const unsigned before = net_wifi_scan_count();
	net_wifi_request_scan();
	for (int i = 0; i < 40 && n == 0 && net_wifi_scan_count() == before; i++) { vTaskDelay(pdMS_TO_TICKS(100)); }
	ap = net_wifi_last_scan(&n);
	for (int i = 0; i < n && i < 10; i++) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "SSID", (const char *)ap[i].ssid);
		cJSON_AddNumberToObject(o, "RSSI", ap[i].rssi);
		const char *mode = ap[i].authmode == WIFI_AUTH_WPA2_PSK       ? "WPA2_PSK"
		                   : ap[i].authmode == WIFI_AUTH_WPA_WPA2_PSK ? "WPA_WPA2_PSK"
		                   : ap[i].authmode == WIFI_AUTH_WPA_PSK      ? "WPA_PSK"
		                   : ap[i].authmode == WIFI_AUTH_OPEN         ? "OPEN"
		                                                              : "WPA2_PSK";
		cJSON_AddStringToObject(o, "AuthMode", mode);
		cJSON_AddItemToArray(arr, o);
	}
}

void on_connect(cJSON *req, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "WifiConnect");
	const char *ssid = str(req, "SSID"), *pass = str(req, "PASSWORD");
	if (!ssid || net_wifi_join(ssid, pass ? pass : "") != ESP_OK) {
		cJSON_AddStringToObject(resp, "Status", "Invalid Parameters");
		return;
	}
	cJSON_AddStringToObject(resp, "SSID", ssid);
	cJSON_AddStringToObject(resp, "Password", pass ? pass : ""); /* app eNode cho truong nay */
	vTaskDelay(pdMS_TO_TICKS(1500));                            /* de lien ket cu kip ngat */
	char ip[16];
	int rssi = 0;
	for (int i = 0; i < 32; i++) { /* tong khoang 17 s, nhu eNode32 */
		if (wifi_up(ssid, ip, sizeof(ip), &rssi)) {
			cJSON_AddStringToObject(resp, "Status", "Connected");
			cJSON_AddStringToObject(resp, "IP", ip);
			return;
		}
		vTaskDelay(pdMS_TO_TICKS(500));
	}
	cJSON_AddStringToObject(resp, "Status", "Failed");
}

void on_server_setup(cJSON *req, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "ServerSetup");
	const char *server = str(req, "Server"), *token = str(req, "Token");
	const bool ok = server && token && tbinfo_set(server, token) == ESP_OK;
	if (ok) { cJSON_AddStringToObject(resp, "Server", server); }
	cJSON_AddStringToObject(resp, "status", ok ? "OK" : "Failed");
}

void on_server_connect(cJSON *req, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "ServerConnect");
	const char *token = str(req, "Token");
	if (!token || tbinfo_set(nullptr, token) != ESP_OK) {
		cJSON_AddStringToObject(resp, "Status", "invalid_param");
		return;
	}
	char ip[16] = "", txt[8] = "-99";
	int rssi = 0;
	wifi_ap_record_t ap = {};
	if (wifi_up(nullptr, ip, sizeof(ip), &rssi)) {
		snprintf(txt, sizeof(txt), "%d", rssi);
		esp_wifi_sta_get_ap_info(&ap);
	}
	cJSON_AddStringToObject(resp, "RSSI", txt);
	cJSON_AddStringToObject(resp, "SSID", (const char *)ap.ssid);
	cJSON_AddStringToObject(resp, "Server", tbinfo_url());
	cJSON_AddStringToObject(resp, "IP", ip);
	/* Task "cloud" gui thong tin thiet bi mot lan; cho ket qua de bao cho app. */
	for (int i = 0; i < 36 && tbinfo_state() == TbState::Pending; i++) { vTaskDelay(pdMS_TO_TICKS(500)); }
	const bool ok = tbinfo_state() == TbState::Done;
	cJSON_AddStringToObject(resp, "Status", ok ? "connected" : "failed");
	cJSON_AddStringToObject(resp, "Message", ok ? "Connected OK" : "Timeout");
}

void on_log_data(cJSON *req, cJSON *resp)
{
	cJSON_AddStringToObject(resp, "Response", "StartLogData");
	const char *en = str(req, "Enable");
	cJSON_AddStringToObject(resp, "Enable", en ? en : "False");
}

/* Bluetooth nam tren C6: phai noi toi C6 va bat controller truoc khi chay NimBLE. */
void start_task(void *)
{
	uint8_t mac[6] = {};
	esp_read_mac(mac, ESP_MAC_BASE);
	snprintf(s_sn, sizeof(s_sn), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	snprintf(s_name, sizeof(s_name), "HBQ.UAVLink_P4_%s", s_sn);

	esp_hosted_connect_to_slave();
	esp_err_t err = esp_hosted_bt_controller_init();
	if (err == ESP_OK) { err = esp_hosted_bt_controller_enable(); }
	if (err == ESP_OK) {
		hbq_ble_register_command("ToolDescribe", on_describe);
		hbq_ble_register_command("DeviceInform", on_inform);
		hbq_ble_register_command("GetStatus", on_status);
		hbq_ble_register_command("WifiScan", on_scan);
		hbq_ble_register_command("WifiConnect", on_connect);
		hbq_ble_register_command("ServerSetup", on_server_setup);
		hbq_ble_register_command("ServerConnect", on_server_connect);
		hbq_ble_register_command("StartLogData", on_log_data);
		hbq_ble_config_t cfg = HBQ_BLE_CONFIG_DEFAULT();
		cfg.device_name = s_name;
		cfg.adv_uri = discovery_uri;
		/* 500-750 ms: giam thoi gian dung chung song 2.4 GHz voi Wi-Fi tren C6. */
		cfg.adv_itvl_min = 800;
		cfg.adv_itvl_max = 1200;
		err = hbq_ble_init(&cfg);
	}
	if (err == ESP_OK) {
		ESP_LOGI(TAG, "BLE san sang: %s", s_name);
	} else {
		ESP_LOGE(TAG, "khong bat duoc BLE: %s (kiem tra firmware C6)", esp_err_to_name(err));
	}
	vTaskDelete(nullptr);
}
} // namespace

void ble_app_start() { xTaskCreate(start_task, "ble_start", 4096, nullptr, 3, nullptr); }
