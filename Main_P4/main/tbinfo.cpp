#include "tbinfo.h"

#include <stdio.h>
#include <string.h>

#include <initializer_list>

#include "cloud.h"
#include "cmdout.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "net_eth.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "tb";

namespace
{
constexpr int kTries = 5;
constexpr int64_t kRetryUs = 30000000;
char s_token[41], s_url[96] = CONFIG_UAVLINK_TB_URL;
volatile TbState s_state = TbState::None;
int s_tries;
int64_t s_next;
char s_ip[16]; /* dia chi de mo web cua board */

/* true neu dia chi vua doi. Co day mang thi dung dia chi cua day. */
bool update_ip()
{
	char now[16] = "";
	const char *eth = net_eth_ip();
	if (eth[0]) {
		strlcpy(now, eth, sizeof(now));
	} else {
		esp_netif_ip_info_t ip = {};
		esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
		if (!sta || esp_netif_get_ip_info(sta, &ip) != ESP_OK || !ip.ip.addr) { return false; }
		snprintf(now, sizeof(now), IPSTR, IP2STR(&ip.ip));
	}
	if (!strcmp(now, s_ip)) { return false; }
	strlcpy(s_ip, now, sizeof(s_ip));
	return true;
}

int build(char *b, size_t cap)
{
	uint8_t mac[6] = {};
	esp_read_mac(mac, ESP_MAC_BASE);
	const CloudInfo c = cloud_info();
	const int n = snprintf(
	    b, cap,
	    "{\"device\":\"UAVLink P4\",\"serial\":\"%02X%02X%02X%02X%02X%02X\",\"firmware\":\"%s\","
	    "\"board\":\"Waveshare ESP32-P4-NANO\",\"wireless\":\"ESP32-C6 (Wi-Fi 6, Bluetooth LE)\","
	    "\"camera\":\"OV5647, H.264\",\"imu\":\"ICM-42688-P, ICM-45686\",\"compass\":\"IIS2MDC\","
	    "\"barometer\":\"BMP581, ICP-20100\",\"drone_id\":\"%s\",\"fleet_server\":\"%s\",\"ip\":\"%s\"}",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], esp_app_get_description()->version, c.uuid, c.host, s_ip);
	return n < (int)cap ? n : 0;
}

/* Dau van tay cua (token + noi dung): biet da gui hay chua ma khong phai hoi server. */
uint32_t fingerprint(const char *body)
{
	uint32_t h = 2166136261u;
	for (const char *s : {(const char *)s_token, (const char *)s_url, body}) {
		while (*s) { h = (h ^ (uint8_t)*s++) * 16777619u; }
	}
	return h;
}

esp_err_t post(const char *body, int len, int *status)
{
	char url[160];
	snprintf(url, sizeof(url), "%s/api/v1/%s/attributes", s_url, s_token);
	esp_http_client_config_t cfg = {};
	cfg.url = url;
	cfg.method = HTTP_METHOD_POST;
	cfg.timeout_ms = 4000;
	esp_http_client_handle_t http = esp_http_client_init(&cfg);
	if (!http) { return ESP_ERR_NO_MEM; }
	esp_http_client_set_header(http, "Content-Type", "application/json");
	esp_http_client_set_header(http, "Connection", "close");
	esp_http_client_set_post_field(http, body, len);
	const esp_err_t err = esp_http_client_perform(http);
	*status = err == ESP_OK ? esp_http_client_get_status_code(http) : 0;
	esp_http_client_cleanup(http);
	return err;
}
} // namespace

void tbinfo_refresh()
{
	nvs_handle_t h;
	uint32_t sent = 0;
	s_token[0] = '\0';
	if (nvs_open("tb", NVS_READONLY, &h) == ESP_OK) {
		size_t len = sizeof(s_token);
		if (nvs_get_str(h, "token", s_token, &len) != ESP_OK) { s_token[0] = '\0'; }
		len = sizeof(s_url);
		if (nvs_get_str(h, "url", s_url, &len) != ESP_OK) { strlcpy(s_url, CONFIG_UAVLINK_TB_URL, sizeof(s_url)); }
		nvs_get_u32(h, "sent", &sent);
		nvs_close(h);
	}
	char body[640];
	s_tries = 0;
	s_next = 0;
	if (!s_token[0] || !build(body, sizeof(body))) { s_state = TbState::None; }
	else { s_state = fingerprint(body) == sent ? TbState::Done : TbState::Pending; }
}

void tbinfo_run()
{
	if (update_ip()) { tbinfo_refresh(); } /* doi IP: gui lai mot lan */
	if (s_state != TbState::Pending || esp_timer_get_time() < s_next) { return; }
	char body[640];
	int status = 0;
	const esp_err_t err = post(body, build(body, sizeof(body)), &status);
	if (status == 200) {
		nvs_handle_t h;
		if (nvs_open("tb", NVS_READWRITE, &h) == ESP_OK) {
			nvs_set_u32(h, "sent", fingerprint(body));
			nvs_commit(h);
			nvs_close(h);
		}
		s_state = TbState::Done;
		ESP_LOGI(TAG, "da gui thong tin thiet bi len ThingsBoard, ket thuc");
		return;
	}
	ESP_LOGW(TAG, "gui thong tin loi: %s, HTTP %d", esp_err_to_name(err), status);
	s_next = esp_timer_get_time() + kRetryUs;
	if (++s_tries >= kTries) { s_state = TbState::Failed; } /* thoi: thu lai khi khoi dong lai */
}

TbState tbinfo_state() { return s_state; }
const char *tbinfo_url() { return s_url; }

int tbinfo_set(const char *server, const char *token)
{
	if (strlen(token) >= sizeof(s_token)) { return ESP_ERR_INVALID_ARG; }
	char url[96] = "";
	if (server && server[0]) {
		/* App co the gui ten may, mqtt://... hay http://...: board chi dung HTTP. */
		const char *host = strstr(server, "://");
		const bool web = host && strncmp(server, "http", 4) == 0;
		host = host ? host + 3 : server;
		const int n = web ? snprintf(url, sizeof(url), "%s", server)
		                  : snprintf(url, sizeof(url), "http://%.*s:8080", (int)strcspn(host, ":/"), host);
		if (n >= (int)sizeof(url)) { return ESP_ERR_INVALID_ARG; }
	}
	nvs_handle_t h;
	esp_err_t err = nvs_open("tb", NVS_READWRITE, &h);
	if (err == ESP_OK) {
		err = nvs_set_str(h, "token", token);
		if (err == ESP_OK && url[0]) { err = nvs_set_str(h, "url", url); }
		if (err == ESP_OK) { err = nvs_set_u32(h, "sent", 0); } /* app cap token: gui lai mot lan */
		if (err == ESP_OK) { err = nvs_commit(h); }
		nvs_close(h);
	}
	if (err == ESP_OK) { tbinfo_refresh(); }
	return err;
}

int tbinfo_command(int argc, char **argv)
{
	static const char *const kText[] = {"chua co token", "dang cho gui", "da gui xong", "gui loi, da dung"};
	int err = ESP_OK;
	if (argc == 2) {
		char token[sizeof(s_token)];
		strlcpy(token, strcmp(argv[1], "send") == 0 ? s_token : strcmp(argv[1], "off") == 0 ? "" : argv[1], sizeof(token));
		err = tbinfo_set(nullptr, token);
	}
	con_printf("ThingsBoard %s | %s | %s\n", s_url, kText[(int)s_state], esp_err_to_name(err));
	return err != ESP_OK;
}
