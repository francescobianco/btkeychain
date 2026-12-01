#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include "ble_manager.h"

static const char *TAG = "ble_manager";

/* Scan in windows of SCAN_WINDOW_MS, restarting each time. Interval/window are
 * in 0.625 ms units: 30 ms listening every 100 ms leaves airtime for Wi-Fi,
 * which shares the single 2.4 GHz radio. */
#define SCAN_WINDOW_MS 10000
#define SCAN_ITVL      160
#define SCAN_WIN       48

static ble_device_seen_cb_t s_on_new;
static uint8_t s_own_addr_type;
static volatile bool s_scanning;
static volatile bool s_scan_paused; /* a GATT operation owns the radio */

static SemaphoreHandle_t s_lock;
static ble_seen_device_t s_devices[BLE_MANAGER_MAX_DEVICES];
static size_t s_count;

static void start_scan(void);

static SemaphoreHandle_t s_op_lock; /* one GATT operation at a time */
static SemaphoreHandle_t s_op_done; /* signalled by NimBLE callbacks */
static SemaphoreHandle_t s_op_disc; /* signalled on disconnect */

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

const char *ble_manager_addr_type_str(uint8_t type)
{
    switch (type) {
    case BLE_ADDR_PUBLIC:    return "public";
    case BLE_ADDR_RANDOM:    return "random";
    case BLE_ADDR_PUBLIC_ID: return "public-id";
    case BLE_ADDR_RANDOM_ID: return "random-id";
    default:                 return "unknown";
    }
}

bool ble_manager_is_scanning(void)
{
    return s_scanning;
}

/* Find the entry for addr, or allocate one (evicting the least recently seen
 * when the table is full). Must hold s_lock. */
static ble_seen_device_t *lookup_or_add(const char *addr_str, uint8_t type, bool *is_new)
{
    for (size_t i = 0; i < s_count; i++) {
        if (s_devices[i].addr_type == type && strcmp(s_devices[i].addr_str, addr_str) == 0) {
            *is_new = false;
            return &s_devices[i];
        }
    }
    size_t slot = s_count;
    if (s_count < BLE_MANAGER_MAX_DEVICES) {
        s_count++;
    } else {
        slot = 0;
        for (size_t i = 1; i < s_count; i++) {
            if (s_devices[i].last_seen_ms < s_devices[slot].last_seen_ms) {
                slot = i;
            }
        }
    }
    ble_seen_device_t *d = &s_devices[slot];
    memset(d, 0, sizeof(*d));
    strcpy(d->addr_str, addr_str);
    d->addr_type = type;
    d->first_seen_ms = now_ms();
    d->company_id = -1;
    *is_new = true;
    return d;
}

static void on_disc(const struct ble_gap_disc_desc *disc)
{
    char addr[18];
    const uint8_t *a = disc->addr.val; /* little-endian */
    snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X",
             a[5], a[4], a[3], a[2], a[1], a[0]);

    char name[32] = {0};
    int32_t company_id = -1;
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data) == 0) {
        if (fields.name != NULL && fields.name_len > 0) {
            size_t n = fields.name_len < sizeof(name) - 1 ? fields.name_len : sizeof(name) - 1;
            memcpy(name, fields.name, n);
        }
        if (fields.mfg_data != NULL && fields.mfg_data_len >= 2) {
            company_id = fields.mfg_data[0] | (fields.mfg_data[1] << 8); /* little-endian */
        }
    }

    bool is_new;
    ble_seen_device_t snapshot;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ble_seen_device_t *d = lookup_or_add(addr, disc->addr.type, &is_new);
    d->rssi = disc->rssi;
    d->last_seen_ms = now_ms();
    d->seen_count++;
    /* The name often arrives only in the scan response: keep it once known. */
    if (name[0]) {
        strcpy(d->name, name);
    }
    if (company_id >= 0) {
        d->company_id = company_id;
    }
    snapshot = *d;
    xSemaphoreGive(s_lock);

    if (is_new && s_on_new) {
        s_on_new(&snapshot);
    }
}

size_t ble_manager_get_devices(ble_seen_device_t *out, size_t max, uint32_t max_age_ms)
{
    uint32_t now = now_ms();
    size_t n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_count && n < max; i++) {
        if (max_age_ms == 0 || now - s_devices[i].last_seen_ms <= max_age_ms) {
            out[n++] = s_devices[i];
        }
    }
    xSemaphoreGive(s_lock);
    return n;
}

void ble_manager_clear_devices(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count = 0;
    xSemaphoreGive(s_lock);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        on_disc(&event->disc);
        return 0;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        s_scanning = false;
        start_scan();
        return 0;
    default:
        return 0;
    }
}

static void start_scan(void)
{
    if (s_scan_paused) {
        return;
    }
    struct ble_gap_disc_params params = {
        .passive = 0,           /* active: request scan responses to get names */
        .filter_duplicates = 0, /* we dedupe ourselves and want fresh RSSI */
        .itvl = SCAN_ITVL,
        .window = SCAN_WIN,
    };
    int rc = ble_gap_disc(s_own_addr_type, SCAN_WINDOW_MS, &params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc failed: %d", rc);
        return;
    }
    s_scanning = true;
}

static void on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "address inference failed: %d", rc);
        return;
    }
    ESP_LOGI(TAG, "host synced, scanning");
    start_scan();
}

static void on_reset(int reason)
{
    s_scanning = false;
    ESP_LOGW(TAG, "host reset, reason=%d", reason);
}

static void host_task(void *param)
{
    nimble_port_run(); /* returns only when nimble_port_stop() is called */
    nimble_port_freertos_deinit();
}

esp_err_t ble_manager_init(ble_device_seen_cb_t on_new_device)
{
    s_on_new = on_new_device;
    s_lock = xSemaphoreCreateMutex();
    s_op_lock = xSemaphoreCreateMutex();
    s_op_done = xSemaphoreCreateBinary();
    s_op_disc = xSemaphoreCreateBinary();
    if (!s_lock || !s_op_lock || !s_op_done || !s_op_disc) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

/* ---- Remote BLE: GATT write ------------------------------------------- */

#define CONNECT_TIMEOUT_MS 8000
#define GATT_TIMEOUT_MS    5000


static struct {
    int status;
    uint16_t conn;
    bool connected;
    uint16_t svc_start, svc_end;
    uint16_t val_handle;
    bool found;
} s_op;

static bool parse_addr(const char *str, const char *type, ble_addr_t *out)
{
    unsigned int b[6];
    if (!str || sscanf(str, "%2x:%2x:%2x:%2x:%2x:%2x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6 ||
        strlen(str) != 17) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        out->val[i] = (uint8_t)b[i]; /* little-endian */
    }
    if (!type || strcmp(type, "public") == 0) {
        out->type = BLE_ADDR_PUBLIC;
    } else if (strcmp(type, "random") == 0) {
        out->type = BLE_ADDR_RANDOM;
    } else {
        return false;
    }
    return true;
}

/* "cc06", "0xcc06" or "0000cc06-0000-1000-8000-00805f9b34fb" (or any 128-bit). */
static bool parse_uuid(const char *str, ble_uuid_any_t *out)
{
    if (!str) {
        return false;
    }
    if (str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
        str += 2;
    }
    size_t len = strlen(str);
    if (len == 4) {
        unsigned int v;
        if (sscanf(str, "%4x", &v) != 1) {
            return false;
        }
        out->u16.u.type = BLE_UUID_TYPE_16;
        out->u16.value = (uint16_t)v;
        return true;
    }
    if (len != 36) {
        return false;
    }
    uint8_t bytes[16];
    int n = 0;
    for (size_t i = 0; i < len && n < 16; i++) {
        if (str[i] == '-') {
            continue;
        }
        unsigned int v;
        if (sscanf(&str[i], "%2x", &v) != 1) {
            return false;
        }
        bytes[n++] = (uint8_t)v;
        i++;
    }
    if (n != 16) {
        return false;
    }
    static const uint8_t base_tail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                          0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb};
    if (bytes[0] == 0 && bytes[1] == 0 && memcmp(&bytes[4], base_tail, 12) == 0) {
        out->u16.u.type = BLE_UUID_TYPE_16;
        out->u16.value = (uint16_t)(bytes[2] << 8 | bytes[3]);
        return true;
    }
    out->u128.u.type = BLE_UUID_TYPE_128;
    for (int i = 0; i < 16; i++) {
        out->u128.value[i] = bytes[15 - i]; /* NimBLE stores little-endian */
    }
    return true;
}

static int conn_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        s_op.status = event->connect.status;
        if (event->connect.status == 0) {
            s_op.conn = event->connect.conn_handle;
            s_op.connected = true;
        }
        xSemaphoreGive(s_op_done);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason=0x%x", event->disconnect.reason);
        if (s_op.connected) {
            s_op.connected = false;
            /* Wake any GATT wait that will never complete. */
            s_op.status = BLE_HS_ENOTCONN;
            xSemaphoreGive(s_op_done);
        }
        xSemaphoreGive(s_op_disc);
        return 0;
    default:
        return 0;
    }
}

static int on_svc(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *arg)
{
    if (err->status == 0) {
        s_op.svc_start = svc->start_handle;
        s_op.svc_end = svc->end_handle;
        s_op.found = true;
        return 0;
    }
    s_op.status = err->status == BLE_HS_EDONE ? 0 : err->status;
    xSemaphoreGive(s_op_done);
    return 0;
}

static int on_chr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *arg)
{
    if (err->status == 0) {
        s_op.val_handle = chr->val_handle;
        s_op.found = true;
        return 0;
    }
    s_op.status = err->status == BLE_HS_EDONE ? 0 : err->status;
    xSemaphoreGive(s_op_done);
    return 0;
}

static int on_write(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    s_op.status = err->status;
    xSemaphoreGive(s_op_done);
    return 0;
}

static int on_read(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    ble_read_result_t *out = arg;
    s_op.status = err->status;
    if (err->status == 0 && attr) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (len > sizeof(out->value)) {
            len = sizeof(out->value);
        }
        ble_hs_mbuf_to_flat(attr->om, out->value, len, &len);
        out->length = len;
    }
    xSemaphoreGive(s_op_done);
    return 0;
}

/* Wait for the pending callback; returns its status or BLE_HS_ETIMEOUT. */
static int wait_op(uint32_t timeout_ms)
{
    if (xSemaphoreTake(s_op_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return BLE_HS_ETIMEOUT;
    }
    return s_op.status;
}

/* What to do once the characteristic value handle is known. Returns 0 or a
 * NimBLE status, setting res->error on failure. */
typedef int (*gatt_action_fn)(uint16_t conn, uint16_t val_handle, void *ctx, ble_op_result_t *res);

/* Connect, discover the characteristic, run action, disconnect. Pauses the
 * scan for the duration and serialises operations. */
static esp_err_t gatt_session(const ble_target_t *t, gatt_action_fn action, void *ctx, ble_op_result_t *res)
{
    ble_addr_t peer;
    ble_uuid_any_t svc_uuid, chr_uuid;
    if (!parse_addr(t->address, t->address_type, &peer)) {
        res->error = "invalid address or address_type";
        return ESP_ERR_INVALID_ARG;
    }
    if (!parse_uuid(t->service_uuid, &svc_uuid) || !parse_uuid(t->characteristic_uuid, &chr_uuid)) {
        res->error = "invalid service_uuid or characteristic_uuid";
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_op_lock, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS + 10000)) != pdTRUE) {
        res->error = "busy: another operation is running";
        return ESP_ERR_TIMEOUT;
    }

    uint32_t t0 = now_ms();
    esp_err_t ret = ESP_FAIL;
    int rc;
    memset(&s_op, 0, sizeof(s_op));
    xSemaphoreTake(s_op_done, 0); /* drop stale signals */
    xSemaphoreTake(s_op_disc, 0);

    /* The controller cannot scan and initiate a connection at once. */
    s_scan_paused = true;
    ble_gap_disc_cancel();
    s_scanning = false;

    ESP_LOGI(TAG, "connecting to %s", t->address);
    rc = ble_gap_connect(s_own_addr_type, &peer, CONNECT_TIMEOUT_MS, NULL, conn_event, NULL);
    if (rc == 0) {
        rc = wait_op(CONNECT_TIMEOUT_MS + 2000);
    }
    if (rc != 0 || !s_op.connected) {
        if (rc == BLE_HS_ETIMEOUT) {
            ble_gap_conn_cancel();
        }
        res->error = "connect failed (device off, out of range or busy with another central)";
        res->code = rc;
        goto out;
    }
    res->connect_ms = now_ms() - t0;

    s_op.found = false;
    rc = ble_gattc_disc_svc_by_uuid(s_op.conn, &svc_uuid.u, on_svc, NULL);
    if (rc == 0) {
        rc = wait_op(GATT_TIMEOUT_MS);
    }
    if (rc != 0 || !s_op.found) {
        res->error = rc ? "service discovery failed" : "service not found";
        res->code = rc;
        goto disconnect;
    }

    s_op.found = false;
    rc = ble_gattc_disc_chrs_by_uuid(s_op.conn, s_op.svc_start, s_op.svc_end, &chr_uuid.u, on_chr, NULL);
    if (rc == 0) {
        rc = wait_op(GATT_TIMEOUT_MS);
    }
    if (rc != 0 || !s_op.found) {
        res->error = rc ? "characteristic discovery failed" : "characteristic not found";
        res->code = rc;
        goto disconnect;
    }

    rc = action(s_op.conn, s_op.val_handle, ctx, res);
    if (rc != 0) {
        res->code = rc;
        goto disconnect;
    }
    ret = ESP_OK;

disconnect:
    if (s_op.connected) {
        ble_gap_terminate(s_op.conn, BLE_ERR_REM_USER_CONN_TERM);
        xSemaphoreTake(s_op_disc, pdMS_TO_TICKS(3000));
    }
out:
    res->total_ms = now_ms() - t0;
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "%s %s/%s ok in %lu ms", t->address, t->service_uuid, t->characteristic_uuid,
                 (unsigned long)res->total_ms);
    } else {
        ESP_LOGW(TAG, "%s %s/%s failed: %s (rc=%d)", t->address, t->service_uuid,
                 t->characteristic_uuid, res->error, res->code);
    }
    s_scan_paused = false;
    start_scan();
    xSemaphoreGive(s_op_lock);
    return ret;
}

static int write_action(uint16_t conn, uint16_t val_handle, void *ctx, ble_op_result_t *res)
{
    const ble_write_request_t *req = ctx;
    for (size_t i = 0; i < req->count; i++) {
        int rc;
        if (req->with_response) {
            rc = ble_gattc_write_flat(conn, val_handle, req->packets[i], req->lengths[i], on_write, NULL);
            if (rc == 0) {
                rc = wait_op(GATT_TIMEOUT_MS);
            }
        } else {
            rc = ble_gattc_write_no_rsp_flat(conn, val_handle, req->packets[i], req->lengths[i]);
        }
        if (rc != 0) {
            res->error = "write failed";
            return rc;
        }
        res->written++;
    }
    return 0;
}

esp_err_t ble_manager_write(const ble_write_request_t *req, ble_op_result_t *res)
{
    memset(res, 0, sizeof(*res));
    if (req->count == 0 || req->count > BLE_MANAGER_MAX_PACKETS) {
        res->error = "1 to 8 packets required";
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < req->count; i++) {
        if (req->lengths[i] == 0 || req->lengths[i] > BLE_MANAGER_MAX_PACKET_LEN) {
            res->error = "each packet must be 1 to 20 bytes";
            return ESP_ERR_INVALID_ARG;
        }
    }
    return gatt_session(&req->target, write_action, (void *)req, res);
}

static int read_action(uint16_t conn, uint16_t val_handle, void *ctx, ble_op_result_t *res)
{
    int rc = ble_gattc_read(conn, val_handle, on_read, ctx);
    if (rc == 0) {
        rc = wait_op(GATT_TIMEOUT_MS);
    }
    if (rc != 0) {
        res->error = "read failed";
    }
    return rc;
}

esp_err_t ble_manager_read(const ble_target_t *target, ble_read_result_t *out, ble_op_result_t *res)
{
    memset(res, 0, sizeof(*res));
    memset(out, 0, sizeof(*out));
    return gatt_session(target, read_action, out, res);
}
