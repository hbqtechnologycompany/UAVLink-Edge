/*
 * Wi-Fi qua ESP32-C6, mot may trang thai tuan tu trong MOT task ("net"). Chi task nay goi esp_wifi_*,
 * su kien cua driver chi duoc xep hang. Task nay cung giu nhip 1 giay cho netmon va web (khong them task).
 *
 *   START -> SCAN -> CONNECT (tung mang) -> WAIT_IP -> ONLINE
 *              ^          \-> het mang: RETRY (60 s) --/
 *
 * Chua co mang nao thi cai bang app HBQ qua Bluetooth.
 */
#include "net_wifi.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "net_eth.h"
#include "netmon.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "settings_c.h"
#include "web.h"

#define KNOWN_MAX      5
#define ASSOC_S        15  /* cho bat tay voi router */
#define IP_S           12  /* bat tay xong, cho cap IP */
#define TRIES          2   /* so lan thu moi mang trong mot vong */
#define RETRY_S        60  /* het mang de thu: nghi roi quet lai */
#define MAX_RESTARTS   3
#define DISC_BY_US     8   /* ma ngat do chinh board goi esp_wifi_disconnect */

typedef struct {
    char ssid[33];
    char pass[65];
} known_t;

typedef enum { ST_START, ST_SCAN, ST_CONNECT, ST_WAIT_IP, ST_RETRY, ST_ONLINE } state_t;
typedef enum { EV_STA_START, EV_CONNECTED, EV_DISCONNECTED, EV_GOT_IP } event_t;
typedef struct {
    event_t type;
    uint8_t reason;
} msg_t;

static const char *TAG = "net_wifi";
static known_t s_known[KNOWN_MAX]; /* mang vao duoc gan nhat dung dau */
static known_t s_list[KNOWN_MAX + 1]; /* cac mang se thu trong vong nay */
static int s_list_n, s_list_i, s_tries;
static known_t s_cur, s_join, s_fixed;
static volatile bool s_join_pending;
static state_t s_state = ST_START;
static int s_secs; /* so giay da o trang thai hien tai */
static bool s_assoc_no_ip; /* co mang bat tay duoc ma khong cap IP: loi song cua board */
static QueueHandle_t s_queue;
static char s_error[96];
static wifi_ap_record_t s_scan[20];
static int s_scan_n;
static volatile unsigned s_scan_count;
static volatile bool s_scan_pending;
static RTC_NOINIT_ATTR uint32_t s_restarts, s_restart_total;

/* Quet nhanh (khoang 2 s cho 13 kenh): app qua BLE khong cho lau. */
static esp_err_t scan_now(void)
{
    const wifi_scan_config_t cfg = {.scan_time.active = {.min = 60, .max = 120}};
    return esp_wifi_scan_start(&cfg, true);
}

/* ---------- mang da nho ---------- */

static void known_load(void)
{
    nvs_handle_t h;
    size_t len = sizeof(s_known);
    if (nvs_open("wifinets", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "list", s_known, &len) != ESP_OK || len != sizeof(s_known)) {
            memset(s_known, 0, sizeof(s_known));
        }
        nvs_close(h);
    }
}

static void known_save(void)
{
    nvs_handle_t h;
    if (nvs_open("wifinets", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, "list", s_known, sizeof(s_known)) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

/* Chi nho mang da thuc su vao duoc (co IP), nen mat khau sai khong lot vao danh sach. */
static void known_remember(void)
{
    if (!s_cur.ssid[0]) {
        return;
    }
    settings_set_wifi(s_cur.ssid, s_cur.pass);
    if (memcmp(&s_known[0], &s_cur, sizeof(s_cur)) == 0) {
        return;
    }
    int i = 0;
    while (i < KNOWN_MAX - 1 && strcmp(s_known[i].ssid, s_cur.ssid) != 0) {
        i++;
    }
    memmove(&s_known[1], &s_known[0], i * sizeof(known_t));
    s_known[0] = s_cur;
    known_save();
    ESP_LOGI(TAG, "da nho mang %s", s_cur.ssid);
}

void net_wifi_forget(void)
{
    memset(s_known, 0, sizeof(s_known));
    known_save();
    settings_set_wifi("", "");
    esp_wifi_restore(); /* C6 cung luu cau hinh: xoa luon (noi goi se khoi dong lai) */
}

static void enter(state_t st)
{
    s_state = st;
    s_secs = 0;
}

/* ---------- STA ---------- */

static void connect_current(void)
{
    s_cur = s_list[s_list_i];
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, s_cur.ssid, strnlen(s_cur.ssid, sizeof(cfg.sta.ssid)));
    memcpy(cfg.sta.password, s_cur.pass, strnlen(s_cur.pass, sizeof(cfg.sta.password)));
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    xQueueReset(s_queue); /* bo su kien cua lan truoc */
    s_tries++;
    ESP_LOGI(TAG, "thu mang \"%s\" (lan %d)", s_cur.ssid, s_tries);
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) == ESP_OK) {
        esp_wifi_connect();
    }
    enter(ST_CONNECT);
}

static void list_add(const known_t *k)
{
    if (!k->ssid[0] || s_list_n >= KNOWN_MAX + 1) {
        return;
    }
    for (int i = 0; i < s_list_n; i++) {
        if (!strcmp(s_list[i].ssid, k->ssid) && !strcmp(s_list[i].pass, k->pass)) {
            return;
        }
    }
    s_list[s_list_n++] = *k;
}

static bool visible(const char *ssid)
{
    for (int i = 0; i < s_scan_n; i++) {
        if (!strcmp((const char *)s_scan[i].ssid, ssid)) {
            return true;
        }
    }
    return false;
}

static void round_failed(void)
{
    /* Ethernet dang chay thi board van lien lac duoc: cu thu lai thua, khong khoi dong lai. */
    if (net_eth_ip()[0]) {
        enter(ST_RETRY);
        return;
    }
    if (s_assoc_no_ip && s_restarts < MAX_RESTARTS) {
        s_restarts++;
        s_restart_total++;
        ESP_LOGW(TAG, "bat tay duoc ma khong co IP, khoi dong lai (lan %u/%d)", (unsigned)s_restarts, MAX_RESTARTS);
        esp_restart();
    }
    enter(ST_RETRY);
}

static void next_candidate(void)
{
    if (s_tries >= TRIES) {
        s_tries = 0;
        s_list_i++;
    }
    if (s_list_i < s_list_n) {
        connect_current();
    } else {
        round_failed();
    }
}

/* Quet mot lan, xep cac mang quen dang co song: mang ghi cung truoc, sau do theo do manh. */
static void scan_and_connect(void)
{
    uint16_t n = 20;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    s_scan_n = 0;
    if (scan_now() == ESP_OK && esp_wifi_scan_get_ap_records(&n, s_scan) == ESP_OK) {
        s_scan_n = n;
    }
    s_scan_count++;
    s_list_n = s_list_i = s_tries = 0;
    s_assoc_no_ip = false;
    if (s_fixed.ssid[0] && visible(s_fixed.ssid)) {
        list_add(&s_fixed);
    }
    for (int i = 0; i < s_scan_n; i++) {
        for (int k = 0; k < KNOWN_MAX; k++) {
            if (!strcmp((const char *)s_scan[i].ssid, s_known[k].ssid)) {
                list_add(&s_known[k]);
            }
        }
    }
    ESP_LOGI(TAG, "quet thay %d mang, %d mang quen", s_scan_n, s_list_n);
    if (!s_list_n) { /* mang an hoac quet hong: van thu mang chinh mot lan */
        list_add(s_fixed.ssid[0] ? &s_fixed : &s_known[0]);
        s_tries = TRIES - 1;
    }
    next_candidate();
}

/* Nguoi dung chon mang (web/console): chi thu dung mang do. */
static void start_join(void)
{
    s_join_pending = false;
    s_error[0] = '\0';
    s_list[0] = s_join;
    s_list_n = 1;
    s_list_i = s_tries = 0;
    s_assoc_no_ip = false;
    connect_current();
}

static void attempt_failed(const char *why, int reason)
{
    snprintf(s_error, sizeof(s_error), "Không vào được \"%s\": %s (mã %d)", s_cur.ssid, why, reason);
    ESP_LOGW(TAG, "\"%s\": %s (ma %d)", s_cur.ssid, why, reason);
    next_candidate();
}

static void on_message(const msg_t *m)
{
    switch (m->type) {
    case EV_STA_START:
        if (s_state == ST_START) {
            enter(ST_SCAN);
        }
        break;
    case EV_CONNECTED:
        if (s_state == ST_CONNECT) {
            enter(ST_WAIT_IP);
        }
        break;
    case EV_GOT_IP:
        if (s_state == ST_CONNECT || s_state == ST_WAIT_IP || s_state == ST_ONLINE) {
            s_restarts = 0;
            s_error[0] = '\0';
            known_remember();
            enter(ST_ONLINE);
        }
        break;
    case EV_DISCONNECTED:
        if (s_state == ST_ONLINE) {
            netmon_disconnected(m->reason);
            ESP_LOGW(TAG, "mat ket noi (ma %u), noi lai", m->reason);
            s_list[0] = s_cur;
            s_list_n = 1;
            s_list_i = s_tries = 0;
            connect_current();
        } else if ((s_state == ST_CONNECT || s_state == ST_WAIT_IP) && m->reason != DISC_BY_US) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            attempt_failed("router từ chối", m->reason);
        }
        break;
    }
}

/* App hoac web xin quet: chi quet khi dang yen, khong chen ngang luc dang ket noi. */
static void scan_if_asked(void)
{
    if (!s_scan_pending) {
        return;
    }
    s_scan_pending = false;
    uint16_t found = 20;
    if (scan_now() == ESP_OK && esp_wifi_scan_get_ap_records(&found, s_scan) == ESP_OK) {
        s_scan_n = found;
    }
    s_scan_count++;
}

/* Mot buoc cua may trang thai. tick = vua qua mot giay. */
static void step(bool tick)
{
    if (tick) {
        s_secs++;
    }
    switch (s_state) {
    case ST_START:
        if (s_secs >= 5) {
            enter(ST_SCAN);
        }
        break;
    case ST_SCAN:
        scan_and_connect();
        break;
    case ST_CONNECT:
        if (s_secs >= ASSOC_S) {
            attempt_failed("không bắt tay được", 0);
        }
        break;
    case ST_WAIT_IP:
        if (s_secs >= IP_S) {
            s_assoc_no_ip = true;
            attempt_failed("không được cấp IP", 0);
        }
        break;
    case ST_RETRY:
        scan_if_asked();
        if (s_secs >= RETRY_S) {
            enter(ST_SCAN);
        }
        break;
    case ST_ONLINE:
        scan_if_asked();
        break;
    }
}

static void net_task(void *arg)
{
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        msg_t m;
        if (xQueueReceive(s_queue, &m, pdMS_TO_TICKS(200))) {
            on_message(&m);
        }
        if (s_join_pending) {
            start_join();
        }
        const bool tick = xTaskGetTickCount() - last >= pdMS_TO_TICKS(1000);
        step(tick);
        if (tick) {
            last = xTaskGetTickCount();
            netmon_tick();
            web_tick();
        }
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    msg_t m = {0};
    if (base == IP_EVENT) {
        const ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "IP " IPSTR, IP2STR(&ev->ip_info.ip));
        m.type = EV_GOT_IP;
    } else if (id == WIFI_EVENT_STA_START) {
        m.type = EV_STA_START;
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        m.type = EV_CONNECTED;
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        m.type = EV_DISCONNECTED;
        m.reason = ((const wifi_event_sta_disconnected_t *)data)->reason;
    } else {
        return;
    }
    xQueueSend(s_queue, &m, 0);
}

/* ---------- giao dien cho phan con lai ---------- */

unsigned net_wifi_restart_count(void)
{
    return s_restart_total;
}

esp_err_t net_wifi_join(const char *ssid, const char *pass)
{
    if (!ssid[0] || strlen(ssid) >= sizeof(s_join.ssid) || strlen(pass) >= sizeof(s_join.pass)) {
        return ESP_ERR_INVALID_ARG;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    strlcpy(s_join.ssid, ssid, sizeof(s_join.ssid));
    strlcpy(s_join.pass, pass, sizeof(s_join.pass));
    s_join_pending = true;
    return ESP_OK;
}

void net_wifi_request_scan(void)
{
    s_scan_pending = true;
}

unsigned net_wifi_scan_count(void)
{
    return s_scan_count;
}

const wifi_ap_record_t *net_wifi_last_scan(int *count)
{
    *count = s_scan_n;
    return s_scan;
}

const char *net_wifi_last_error(void)
{
    return s_error;
}

esp_err_t net_wifi_start(void)
{
    if (esp_reset_reason() != ESP_RST_SW) {
        s_restarts = 0; /* cap nguon / nut reset: bien RTC chua co gia tri */
        s_restart_total = 0;
    }
    known_load();
    /* Mang ghi cung trong code (menuconfig > UAVLink P4) duoc thu truoc; khong co thi lay mang cai lan cuoi. */
    if (CONFIG_UAVLINK_WIFI_SSID[0]) {
        strlcpy(s_fixed.ssid, CONFIG_UAVLINK_WIFI_SSID, sizeof(s_fixed.ssid));
        strlcpy(s_fixed.pass, CONFIG_UAVLINK_WIFI_PASSWORD, sizeof(s_fixed.pass));
    } else {
        settings_get_wifi(s_fixed.ssid, sizeof(s_fixed.ssid), s_fixed.pass, sizeof(s_fixed.pass));
    }

    s_queue = xQueueCreate(8, sizeof(msg_t));
    ESP_RETURN_ON_FALSE(s_queue, ESP_ERR_NO_MEM, TAG, "queue");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_sta(), ESP_FAIL, TAG, "netif");
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "wifi init (kiem tra firmware C6)");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "event");

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "ps");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(net_task, "net", 5120, NULL, 4, NULL, 0) == pdPASS, ESP_ERR_NO_MEM, TAG, "task");
    return ESP_OK;
}
