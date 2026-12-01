#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "wifi_manager.h"

static const char *TAG = "wifi_manager";

#define NVS_NAMESPACE "wifi"
#define NVS_KEY_NETS  "nets"

#define BIT_CONNECT_REQ BIT0 /* (re)connect the STA */
#define BIT_GOT_IP      BIT1
#define BIT_STA_DISC    BIT2

#define CONNECT_TIMEOUT_MS 20000
#define BACKOFF_MIN_MS     5000
#define BACKOFF_MAX_MS     60000
#define MAX_SCAN_RECORDS   20

typedef struct {
    char ssid[33];
    char password[65];
} wifi_network_t;

typedef struct {
    uint8_t count;
    wifi_network_t nets[WIFI_MANAGER_MAX_NETWORKS];
} wifi_store_t;

static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_radio_lock; /* serialises scans and connect attempts */
static SemaphoreHandle_t s_state_lock;
static esp_timer_handle_t s_retry_timer;

static wifi_store_t s_store;
static char s_ap_ssid[33];
static char s_hostname[33];
static const char *s_sta_state = "idle";
static char s_sta_ssid[33];
static bool s_attempting; /* a connect attempt is in progress */
static uint32_t s_backoff_ms = BACKOFF_MIN_MS;

/* ---- persistence ------------------------------------------------------- */

static void store_load(void)
{
    nvs_handle_t h;
    memset(&s_store, 0, sizeof(s_store));
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_store);
    if (nvs_get_blob(h, NVS_KEY_NETS, &s_store, &len) != ESP_OK || len != sizeof(s_store) ||
        s_store.count > WIFI_MANAGER_MAX_NETWORKS) {
        memset(&s_store, 0, sizeof(s_store));
    }
    nvs_close(h);
}

static esp_err_t store_save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, NVS_KEY_NETS, &s_store, sizeof(s_store));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static int store_find(const char *ssid)
{
    for (int i = 0; i < s_store.count; i++) {
        if (strcmp(s_store.nets[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

/* ---- state helpers ----------------------------------------------------- */

static void set_state(const char *state, const char *ssid)
{
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_sta_state = state;
    if (ssid) {
        strlcpy(s_sta_ssid, ssid, sizeof(s_sta_ssid));
    } else {
        s_sta_ssid[0] = '\0';
    }
    xSemaphoreGive(s_state_lock);
}

static void request_connect(void)
{
    xEventGroupSetBits(s_events, BIT_CONNECT_REQ);
}

static void schedule_retry(void)
{
    esp_timer_stop(s_retry_timer);
    esp_timer_start_once(s_retry_timer, (uint64_t)s_backoff_ms * 1000);
    ESP_LOGI(TAG, "retry in %lu s", (unsigned long)(s_backoff_ms / 1000));
    s_backoff_ms = s_backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : s_backoff_ms * 2;
}

static void retry_timer_cb(void *arg)
{
    request_connect();
}

/* ---- events ------------------------------------------------------------ */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_AP_STACONNECTED: {
        wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "AP: client " MACSTR " joined", MAC2STR(e->mac));
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGI(TAG, "AP: client " MACSTR " left", MAC2STR(e->mac));
        break;
    }
    case WIFI_EVENT_STA_DISCONNECTED: {
        wifi_event_sta_disconnected_t *e = data;
        xEventGroupSetBits(s_events, BIT_STA_DISC);
        if (!s_attempting) {
            /* We lost an established link: go find a network again. */
            ESP_LOGW(TAG, "STA: disconnected, reason=%d", e->reason);
            set_state("connecting", NULL);
            s_backoff_ms = BACKOFF_MIN_MS;
            schedule_retry();
        }
        break;
    }
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "STA: got ip " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_events, BIT_GOT_IP);
    }
}

/* ---- connection logic -------------------------------------------------- */

/* Scan and return the index in s_store of the strongest visible known
 * network, or -1. Caller holds s_radio_lock. */
static int pick_best_known(void)
{
    wifi_scan_config_t cfg = { .show_hidden = false };
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) {
        return -1;
    }
    uint16_t n = MAX_SCAN_RECORDS;
    wifi_ap_record_t *recs = calloc(n, sizeof(*recs));
    if (!recs) {
        esp_wifi_clear_ap_list();
        return -1;
    }
    esp_wifi_scan_get_ap_records(&n, recs);

    int best = -1;
    int best_rssi = -127;
    for (int i = 0; i < n; i++) {
        int k = store_find((const char *)recs[i].ssid);
        if (k >= 0 && recs[i].rssi > best_rssi) {
            best = k;
            best_rssi = recs[i].rssi;
        }
    }
    free(recs);
    return best;
}

static void try_connect(void)
{
    if (s_store.count == 0) {
        set_state("idle", NULL);
        return;
    }

    xSemaphoreTake(s_radio_lock, portMAX_DELAY);
    s_attempting = true;
    esp_wifi_disconnect();
    set_state("connecting", NULL);

    int k = pick_best_known();
    if (k < 0) {
        ESP_LOGW(TAG, "STA: no known network in range");
        set_state("no_known_network", NULL);
        s_attempting = false;
        xSemaphoreGive(s_radio_lock);
        schedule_retry();
        return;
    }

    wifi_network_t net = s_store.nets[k];
    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, net.ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, net.password, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = net.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.pmf_cfg.capable = true;

    ESP_LOGI(TAG, "STA: connecting to \"%s\"", net.ssid);
    set_state("connecting", net.ssid);
    xEventGroupClearBits(s_events, BIT_GOT_IP | BIT_STA_DISC);
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_GOT_IP | BIT_STA_DISC, pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
    s_attempting = false;
    xSemaphoreGive(s_radio_lock);

    if (bits & BIT_GOT_IP) {
        set_state("connected", net.ssid);
        s_backoff_ms = BACKOFF_MIN_MS;
    } else {
        ESP_LOGW(TAG, "STA: failed to connect to \"%s\"", net.ssid);
        esp_wifi_disconnect();
        set_state("connecting", NULL);
        schedule_retry();
    }
}

static void manager_task(void *arg)
{
    for (;;) {
        xEventGroupWaitBits(s_events, BIT_CONNECT_REQ, pdTRUE, pdFALSE, portMAX_DELAY);
        try_connect();
    }
}

/* ---- public API -------------------------------------------------------- */

esp_err_t wifi_manager_init(const char *ap_password)
{
    s_events = xEventGroupCreate();
    s_radio_lock = xSemaphoreCreateMutex();
    s_state_lock = xSemaphoreCreateMutex();
    if (!s_events || !s_radio_lock || !s_state_lock) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t targs = { .callback = retry_timer_cb, .name = "wifi_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    store_load();

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM)); /* we persist networks ourselves */

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "BTAGE-%02X%02X", mac[4], mac[5]);

    wifi_config_t ap = {
        .ap = {
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = { .required = false },
        },
    };
    strlcpy((char *)ap.ap.ssid, s_ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_ssid);
    strlcpy((char *)ap.ap.password, ap_password, sizeof(ap.ap.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "AP \"%s\" up, %d saved network(s)", s_ap_ssid, s_store.count);

    snprintf(s_hostname, sizeof(s_hostname), "btage-%02x%02x", mac[4], mac[5]);
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(s_hostname);
        mdns_instance_name_set(s_ap_ssid);
        mdns_service_add(s_ap_ssid, "_http", "_tcp", 80, NULL, 0);
        ESP_LOGI(TAG, "mDNS: %s.local", s_hostname);
    } else {
        ESP_LOGW(TAG, "mDNS init failed");
    }

    xTaskCreate(manager_task, "wifi_mgr", 4096, NULL, 5, NULL);
    request_connect();
    return ESP_OK;
}

void wifi_manager_get_status(wifi_status_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->ap_ssid, s_ap_ssid, sizeof(out->ap_ssid));
    snprintf(out->hostname, sizeof(out->hostname), "%s.local", s_hostname);

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_ap_netif, &ip) == ESP_OK) {
        snprintf(out->ap_ip, sizeof(out->ap_ip), IPSTR, IP2STR(&ip.ip));
    }
    wifi_sta_list_t clients;
    if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK) {
        out->ap_clients = clients.num;
    }

    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    out->sta_state = s_sta_state;
    strlcpy(out->sta_ssid, s_sta_ssid, sizeof(out->sta_ssid));
    xSemaphoreGive(s_state_lock);

    if (strcmp(out->sta_state, "connected") == 0) {
        if (esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK) {
            snprintf(out->sta_ip, sizeof(out->sta_ip), IPSTR, IP2STR(&ip.ip));
        }
        wifi_ap_record_t info;
        if (esp_wifi_sta_get_ap_info(&info) == ESP_OK) {
            out->sta_rssi = info.rssi;
        }
    }
}

int wifi_manager_scan(wifi_scan_result_t *out, int max)
{
    /* Don't wait forever behind a connect attempt. */
    if (xSemaphoreTake(s_radio_lock, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS + 5000)) != pdTRUE) {
        return -1;
    }
    wifi_scan_config_t cfg = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        xSemaphoreGive(s_radio_lock);
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        return -1;
    }
    uint16_t n = MAX_SCAN_RECORDS;
    wifi_ap_record_t *recs = calloc(n, sizeof(*recs));
    if (!recs) {
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_radio_lock);
        return -1;
    }
    esp_wifi_scan_get_ap_records(&n, recs);
    xSemaphoreGive(s_radio_lock);

    int count = 0;
    for (int i = 0; i < n && count < max; i++) {
        if (recs[i].ssid[0] == '\0') {
            continue;
        }
        wifi_scan_result_t *r = &out[count++];
        strlcpy(r->ssid, (const char *)recs[i].ssid, sizeof(r->ssid));
        r->rssi = recs[i].rssi;
        r->channel = recs[i].primary;
        r->secure = recs[i].authmode != WIFI_AUTH_OPEN;
        r->known = store_find(r->ssid) >= 0;
    }
    free(recs);
    return count;
}

int wifi_manager_list_networks(char ssids[][33], int max)
{
    int n = 0;
    for (int i = 0; i < s_store.count && n < max; i++) {
        strlcpy(ssids[n++], s_store.nets[i].ssid, 33);
    }
    return n;
}

esp_err_t wifi_manager_add_network(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0] || strlen(ssid) > 32 || !password || strlen(password) > 64 ||
        (password[0] && strlen(password) < 8)) {
        return ESP_ERR_INVALID_ARG;
    }
    int k = store_find(ssid);
    if (k < 0) {
        if (s_store.count >= WIFI_MANAGER_MAX_NETWORKS) {
            return ESP_ERR_NO_MEM;
        }
        k = s_store.count++;
    }
    strlcpy(s_store.nets[k].ssid, ssid, sizeof(s_store.nets[k].ssid));
    strlcpy(s_store.nets[k].password, password, sizeof(s_store.nets[k].password));
    esp_err_t err = store_save();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved network \"%s\"", ssid);
        esp_timer_stop(s_retry_timer);
        s_backoff_ms = BACKOFF_MIN_MS;
        request_connect();
    }
    return err;
}

esp_err_t wifi_manager_remove_network(const char *ssid)
{
    int k = store_find(ssid);
    if (k < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    for (int i = k; i < s_store.count - 1; i++) {
        s_store.nets[i] = s_store.nets[i + 1];
    }
    s_store.count--;
    memset(&s_store.nets[s_store.count], 0, sizeof(wifi_network_t));
    esp_err_t err = store_save();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "removed network \"%s\"", ssid);
        request_connect(); /* drop it if it was the active one */
    }
    return err;
}
