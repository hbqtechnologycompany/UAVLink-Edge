/**
 * @file hbq_ble_nimble.c
 * @brief NimBLE GATT server (Nordic UART UUIDs) for HBQ mobile app.
 */
#include "hbq_ble.h"
#include "hbq_ble_protocol.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "HBQ_BLE";

static uint8_t s_own_addr_type;
static uint16_t s_notify_handle;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static char s_ble_name[HBQ_BLE_NAME_MAX + 1] = "HBQ.DEVICE";
static bool s_notify_enabled = false;
static uint16_t s_adv_itvl_min = 0x20;
static uint16_t s_adv_itvl_max = 0x40;
static bool s_inited = false;
static uint8_t (*s_read_adv_uri)(uint8_t *);
static uint8_t s_adv_uri[HBQ_BLE_ADV_URI_MAX];
static uint8_t s_adv_uri_len;
static struct ble_npl_callout s_adv_refresh;

/* Nordic UART Service UUIDs (LSB order for NimBLE) */
/* Service: 6e400001-b5a3-f393-e0a9-e50e24dcca9e */
static const ble_uuid128_t s_svc_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);

/* Write: 6e400002-b5a3-f393-e0a9-e50e24dcca9e */
static const ble_uuid128_t s_write_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);

/* Notify: 6e400003-b5a3-f393-e0a9-e50e24dcca9e */
static const ble_uuid128_t s_notify_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static void ble_advertise(void);

/* Tool writes 20-byte fragments. Keep one bounded JSON object per connection.
 * Count only braces outside strings (SSID/password may contain quotes or braces). */
static char s_rx[HBQ_BLE_REQUEST_MAX + 1];
static size_t s_used, s_depth;
static bool s_quoted, s_escaped;

static void reset_rx(void)
{
    s_used = s_depth = 0;
    s_quoted = s_escaped = false;
}

static int receive_write(struct os_mbuf *om)
{
    const uint16_t len = OS_MBUF_PKTLEN(om);
    if (len > HBQ_BLE_REQUEST_MAX - s_used) {
        reset_rx();
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (os_mbuf_copydata(om, 0, len, s_rx + s_used) != 0) {
        reset_rx();
        return BLE_ATT_ERR_UNLIKELY;
    }
    const size_t end = s_used + len;
    for (size_t i = s_used; i < end; i++) {
        char c = s_rx[i];
        if (!s_depth && (c == ' ' || c == '\r' || c == '\n' || c == '\t')) { continue; }
        if (!s_depth && c != '{') {
            reset_rx();
            return BLE_ATT_ERR_UNLIKELY;
        }
        if (s_quoted) {
            if (s_escaped) { s_escaped = false; }
            else if (c == '\\') { s_escaped = true; }
            else if (c == '"') { s_quoted = false; }
        } else if (c == '"') { s_quoted = true; }
        else if (c == '{') { s_depth++; }
        else if (c == '}' && --s_depth == 0) {
            for (size_t j = i + 1; j < end; j++) {
                if (!strchr(" \r\n\t", s_rx[j])) {
                    reset_rx();
                    return BLE_ATT_ERR_UNLIKELY;
                }
            }
            s_rx[i + 1] = '\0';
            char *json = strdup(s_rx);
            reset_rx();
            if (!json || !hbq_ble_protocol_enqueue_rx(json)) {
                free(json);
                return BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            return 0;
        }
    }
    s_used = s_depth ? end : 0;
    return 0;
}

static int gatts_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return receive_write(ctxt->om);
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        static const char dummy[] = "OK";
        os_mbuf_append(ctxt->om, dummy, sizeof(dummy) - 1);
        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_chr_def s_gatts_chars[] = {
    {
        .uuid = &s_write_uuid.u,
        .access_cb = gatts_access_cb,
        .flags = BLE_GATT_CHR_F_WRITE,
    },
    {
        .uuid = &s_notify_uuid.u,
        .access_cb = gatts_access_cb,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_notify_handle,
    },
    {0},
};

static const struct ble_gatt_svc_def s_gatts_db[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = s_gatts_chars,
    },
    {0},
};

static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI(TAG, "Connection %s; status=%d",
                 event->connect.status == 0 ? "established" : "failed",
                 event->connect.status);
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
        } else {
            ble_advertise();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "Disconnected; reason=%d", event->disconnect.reason);
        reset_rx();
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_notify_enabled = false;
        ble_advertise();
        break;

    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "Subscribe handle=%d notify=%d",
                 event->subscribe.attr_handle, event->subscribe.cur_notify);
        if (event->subscribe.attr_handle == s_notify_handle) {
            s_notify_enabled = event->subscribe.cur_notify;
        }
        break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_advertise();
        break;

    default:
        break;
    }

    return 0;
}

static int set_advertisement(bool force)
{
    uint8_t uri[sizeof(s_adv_uri)];
    uint8_t len = s_read_adv_uri ? s_read_adv_uri(uri) : 0;
    if (len > sizeof(uri)) { return BLE_HS_EINVAL; }
    if (!force && len == s_adv_uri_len && memcmp(uri, s_adv_uri, len) == 0) { return 0; }
    memcpy(s_adv_uri, uri, len);

    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    fields.uri = s_adv_uri;
    fields.uri_len = len;

    int rc = ble_gap_adv_set_fields(&fields);
    s_adv_uri_len = rc == 0 ? len : UINT8_MAX; /* Retry a failed refresh. */
    return rc;
}

static void refresh_advertisement(struct ble_npl_event *event)
{
    (void)event;
    if (ble_gap_adv_active()) {
        int rc = set_advertisement(false);
        if (rc) { ESP_LOGW(TAG, "adv update rc=%d", rc); }
    }
    ble_npl_callout_reset(&s_adv_refresh, ble_npl_time_ms_to_ticks32(2000));
}

static void ble_advertise(void)
{
    int rc = set_advertisement(true);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv fields rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp_fields = {0};
    rsp_fields.name = (uint8_t *)s_ble_name;
    rsp_fields.name_len = strlen(s_ble_name);
    rsp_fields.name_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "scan rsp fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params adv_params = {0};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = s_adv_itvl_min;
    adv_params.itvl_max = s_adv_itvl_max;

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv start rc=%d", rc);
    }
}

static void ble_on_sync(void)
{
    int rc;
    uint8_t addr[6];

    rc = ble_hs_util_ensure_addr(1);
    ESP_LOGI(TAG, "ensure_addr rc=%d", rc);

    rc = ble_hs_id_infer_auto(1, &s_own_addr_type);
    ESP_LOGI(TAG, "addr_type=%d rc=%d", s_own_addr_type, rc);

    rc = ble_hs_id_copy_addr(s_own_addr_type, addr, NULL);
    if (rc == 0) {
        ESP_LOGI(TAG, "BLE MAC %02X:%02X:%02X:%02X:%02X:%02X",
                 addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    }

    ble_svc_gap_device_name_set(s_ble_name);
    ble_advertise();
    if (s_read_adv_uri) { ble_npl_callout_reset(&s_adv_refresh, ble_npl_time_ms_to_ticks32(2000)); }
}

static void ble_on_reset(int reason)
{
    if (s_read_adv_uri) { ble_npl_callout_stop(&s_adv_refresh); }
    ESP_LOGE(TAG, "Host reset; reason=%d", reason);
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void hbq_ble_set_device_name(const char *name)
{
    if (!name || !name[0]) {
        return;
    }
    strncpy(s_ble_name, name, HBQ_BLE_NAME_MAX);
    s_ble_name[HBQ_BLE_NAME_MAX] = '\0';
    if (s_inited) {
        ble_svc_gap_device_name_set(s_ble_name);
    }
}

void hbq_ble_adv_start(void)
{
    ble_advertise();
}

void hbq_ble_adv_stop(void)
{
    ble_gap_adv_stop();
}

bool hbq_ble_is_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

bool hbq_ble_is_notify_enabled(void)
{
    return s_notify_enabled;
}

uint16_t hbq_ble_notify_capacity(void)
{
    uint16_t mtu = s_conn_handle == BLE_HS_CONN_HANDLE_NONE ? 0 : ble_att_mtu(s_conn_handle);
    return mtu > 3 ? mtu - 3 : 0;
}

void hbq_ble_send_notify(const uint8_t *data, uint16_t len)
{
    if (!s_notify_enabled || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "notify skipped (not ready)");
        return;
    }

    ESP_LOGD(TAG, "TX %d byte", (int)len);

    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (!om) {
        ESP_LOGE(TAG, "no mbuf for notify");
        return;
    }

    int rc = ble_gatts_notify_custom(s_conn_handle, s_notify_handle, om);
    if (rc != 0) {
        ESP_LOGE(TAG, "notify rc=%d", rc);
    }
}

esp_err_t hbq_ble_init(const hbq_ble_config_t *cfg)
{
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    hbq_ble_config_t def = HBQ_BLE_CONFIG_DEFAULT();
    if (!cfg) {
        cfg = &def;
    }

    if (cfg->device_name && cfg->device_name[0]) {
        hbq_ble_set_device_name(cfg->device_name);
    }
    if (cfg->adv_itvl_min) {
        s_adv_itvl_min = cfg->adv_itvl_min;
    }
    if (cfg->adv_itvl_max) {
        s_adv_itvl_max = cfg->adv_itvl_max;
    }
    s_read_adv_uri = cfg->adv_uri;

    esp_err_t ret = hbq_ble_protocol_init();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = nimble_port_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init %d", ret);
        return ret;
    }

    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_gatts_db);
    if (rc != 0) {
        ESP_LOGE(TAG, "gatts_count_cfg %d", rc);
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_gatts_db);
    if (rc != 0) {
        ESP_LOGE(TAG, "gatts_add_svcs %d", rc);
        return ESP_FAIL;
    }

    if (s_read_adv_uri) {
        ble_npl_callout_init(&s_adv_refresh, nimble_port_get_dflt_eventq(), refresh_advertisement, NULL);
    }
    nimble_port_freertos_init(ble_host_task);
    s_inited = true;
    ESP_LOGI(TAG, "init OK, name=%s", s_ble_name);
    return ESP_OK;
}

esp_err_t hbq_ble_deinit(void)
{
    ESP_LOGI(TAG, "Stopping NimBLE...");
    if (s_read_adv_uri) { ble_npl_callout_stop(&s_adv_refresh); }
    int rc = nimble_port_stop();
    if (rc == 0) {
        nimble_port_deinit();
        s_inited = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_notify_enabled = false;
        ESP_LOGI(TAG, "stopped");
        return ESP_OK;
    }
    ESP_LOGE(TAG, "nimble_port_stop rc=%d", rc);
    return ESP_FAIL;
}
