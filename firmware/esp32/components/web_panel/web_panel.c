#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ble_manager.h"
#include "web_panel.h"
#include "wifi_manager.h"

static const char *TAG = "web_panel";

#define MAX_BODY 512

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static const char *s_edge_id;
static const char *s_fw_version;

/* ---- helpers ----------------------------------------------------------- */

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    return send_json(req, root);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

/* Read and parse a JSON request body. Returns NULL (and replies) on error. */
static cJSON *read_json_body(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > MAX_BODY) {
        send_error(req, "400 Bad Request", "missing or oversized body");
        return NULL;
    }
    char buf[MAX_BODY + 1];
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return NULL;
        }
        got += r;
    }
    buf[got] = '\0';
    cJSON *json = cJSON_Parse(buf);
    if (!json) {
        send_error(req, "400 Bad Request", "invalid JSON");
    }
    return json;
}

/* ---- handlers ---------------------------------------------------------- */

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t status_get(httpd_req_t *req)
{
    wifi_status_t w;
    wifi_manager_get_status(&w);

    cJSON *root = cJSON_CreateObject();

    cJSON *edge = cJSON_AddObjectToObject(root, "edge");
    cJSON_AddStringToObject(edge, "id", s_edge_id);
    cJSON_AddStringToObject(edge, "firmware", s_fw_version);
    cJSON_AddNumberToObject(edge, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(edge, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(edge, "min_free_heap", esp_get_minimum_free_heap_size());

    cJSON *ap = cJSON_AddObjectToObject(root, "ap");
    cJSON_AddStringToObject(ap, "ssid", w.ap_ssid);
    cJSON_AddStringToObject(ap, "hostname", w.hostname);
    cJSON_AddStringToObject(ap, "ip", w.ap_ip);
    cJSON_AddNumberToObject(ap, "clients", w.ap_clients);

    cJSON *sta = cJSON_AddObjectToObject(root, "sta");
    cJSON_AddStringToObject(sta, "state", w.sta_state);
    cJSON_AddStringToObject(sta, "ssid", w.sta_ssid);
    cJSON_AddStringToObject(sta, "ip", w.sta_ip);
    if (w.sta_ip[0]) {
        cJSON_AddNumberToObject(sta, "rssi", w.sta_rssi);
    }

    cJSON *ble = cJSON_AddObjectToObject(root, "ble");
    cJSON_AddBoolToObject(ble, "scanning", ble_manager_is_scanning());

    return send_json(req, root);
}

static esp_err_t devices_get(httpd_req_t *req)
{
    ble_seen_device_t *devs = malloc(sizeof(*devs) * BLE_MANAGER_MAX_DEVICES);
    if (!devs) {
        return httpd_resp_send_500(req);
    }
    size_t n = ble_manager_get_devices(devs, BLE_MANAGER_MAX_DEVICES, 0);
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "devices");
    for (size_t i = 0; i < n; i++) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "address", devs[i].addr_str);
        cJSON_AddStringToObject(d, "address_type", ble_manager_addr_type_str(devs[i].addr_type));
        cJSON_AddStringToObject(d, "name", devs[i].name);
        cJSON_AddNumberToObject(d, "rssi", devs[i].rssi);
        if (devs[i].company_id >= 0) {
            cJSON_AddNumberToObject(d, "company_id", devs[i].company_id);
        }
        cJSON_AddNumberToObject(d, "last_seen_s", (now - devs[i].last_seen_ms) / 1000);
        cJSON_AddNumberToObject(d, "first_seen_s", (now - devs[i].first_seen_ms) / 1000);
        cJSON_AddNumberToObject(d, "seen_count", devs[i].seen_count);
        cJSON_AddItemToArray(arr, d);
    }
    free(devs);
    return send_json(req, root);
}

static esp_err_t devices_clear_post(httpd_req_t *req)
{
    ble_manager_clear_devices();
    return send_ok(req);
}

static esp_err_t wifi_scan_get(httpd_req_t *req)
{
    wifi_scan_result_t *res = malloc(sizeof(*res) * 20);
    if (!res) {
        return httpd_resp_send_500(req);
    }
    int n = wifi_manager_scan(res, 20);
    if (n < 0) {
        free(res);
        return send_error(req, "503 Service Unavailable", "scan failed, retry");
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < n; i++) {
        cJSON *r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "ssid", res[i].ssid);
        cJSON_AddNumberToObject(r, "rssi", res[i].rssi);
        cJSON_AddNumberToObject(r, "channel", res[i].channel);
        cJSON_AddBoolToObject(r, "secure", res[i].secure);
        cJSON_AddBoolToObject(r, "known", res[i].known);
        cJSON_AddItemToArray(arr, r);
    }
    free(res);
    return send_json(req, root);
}

static esp_err_t wifi_networks_get(httpd_req_t *req)
{
    char ssids[WIFI_MANAGER_MAX_NETWORKS][33];
    int n = wifi_manager_list_networks(ssids, WIFI_MANAGER_MAX_NETWORKS);
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < n; i++) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(ssids[i]));
    }
    cJSON_AddNumberToObject(root, "max", WIFI_MANAGER_MAX_NETWORKS);
    return send_json(req, root);
}

static esp_err_t wifi_networks_post(httpd_req_t *req)
{
    cJSON *body = read_json_body(req);
    if (!body) {
        return ESP_OK;
    }
    const cJSON *ssid = cJSON_GetObjectItem(body, "ssid");
    const cJSON *pass = cJSON_GetObjectItem(body, "password");
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsString(ssid)) {
        err = wifi_manager_add_network(ssid->valuestring,
                                       cJSON_IsString(pass) ? pass->valuestring : "");
    }
    cJSON_Delete(body);
    switch (err) {
    case ESP_OK:
        return send_ok(req);
    case ESP_ERR_NO_MEM:
        return send_error(req, "409 Conflict", "too many saved networks");
    case ESP_ERR_INVALID_ARG:
        return send_error(req, "400 Bad Request",
                          "ssid required (max 32), password empty or 8-64 chars");
    default:
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
}

static esp_err_t wifi_networks_delete_post(httpd_req_t *req)
{
    cJSON *body = read_json_body(req);
    if (!body) {
        return ESP_OK;
    }
    const cJSON *ssid = cJSON_GetObjectItem(body, "ssid");
    esp_err_t err = cJSON_IsString(ssid) ? wifi_manager_remove_network(ssid->valuestring)
                                         : ESP_ERR_INVALID_ARG;
    cJSON_Delete(body);
    if (err == ESP_OK) {
        return send_ok(req);
    }
    return send_error(req, err == ESP_ERR_NOT_FOUND ? "404 Not Found" : "400 Bad Request",
                      esp_err_to_name(err));
}

/* Decode a hex string ("f2 15 05 00 ...", spaces allowed) into out. */
static int hex_decode(const char *hex, uint8_t *out, size_t max)
{
    size_t n = 0;
    while (*hex) {
        if (*hex == ' ' || *hex == ':') {
            hex++;
            continue;
        }
        unsigned int v;
        if (n >= max || !hex[1] || sscanf(hex, "%2x", &v) != 1) {
            return -1;
        }
        out[n++] = (uint8_t)v;
        hex += 2;
    }
    return (int)n;
}

/* Address and GATT path shared by the BLE endpoints. Strings point into body. */
static void parse_target(const cJSON *body, ble_target_t *t)
{
    const cJSON *j;
    j = cJSON_GetObjectItem(body, "address");
    t->address = cJSON_IsString(j) ? j->valuestring : NULL;
    j = cJSON_GetObjectItem(body, "address_type");
    t->address_type = cJSON_IsString(j) ? j->valuestring : "public";
    j = cJSON_GetObjectItem(body, "service_uuid");
    t->service_uuid = cJSON_IsString(j) ? j->valuestring : NULL;
    j = cJSON_GetObjectItem(body, "characteristic_uuid");
    t->characteristic_uuid = cJSON_IsString(j) ? j->valuestring : NULL;
}

/* Common part of a BLE operation response; sets the HTTP status. */
static cJSON *op_result_json(httpd_req_t *req, esp_err_t err, const ble_op_result_t *r)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", err == ESP_OK);
    if (r->error) {
        cJSON_AddStringToObject(root, "error", r->error);
        cJSON_AddNumberToObject(root, "code", r->code);
    }
    cJSON_AddNumberToObject(root, "connect_ms", r->connect_ms);
    cJSON_AddNumberToObject(root, "total_ms", r->total_ms);
    if (err == ESP_ERR_INVALID_ARG) {
        httpd_resp_set_status(req, "400 Bad Request");
    } else if (err != ESP_OK) {
        httpd_resp_set_status(req, "502 Bad Gateway");
    }
    return root;
}

/* POST /api/ble/write
 * {"address": "BA:03:5C:0B:21:E1", "address_type": "public",
 *  "service_uuid": "cc00", "characteristic_uuid": "cc06",
 *  "values": ["f2150500..."], "response": true}
 * "value" (single hex string) is accepted in place of "values". */
static esp_err_t ble_write_post(httpd_req_t *req)
{
    cJSON *body = read_json_body(req);
    if (!body) {
        return ESP_OK;
    }
    static uint8_t bufs[BLE_MANAGER_MAX_PACKETS][BLE_MANAGER_MAX_PACKET_LEN + 1];
    ble_write_request_t w = {0};
    const cJSON *j;

    parse_target(body, &w.target);
    j = cJSON_GetObjectItem(body, "response");
    w.with_response = !cJSON_IsFalse(j);

    const cJSON *values = cJSON_GetObjectItem(body, "values");
    const cJSON *single = cJSON_GetObjectItem(body, "value");
    const char *bad = NULL;
    if (cJSON_IsArray(values)) {
        const cJSON *v;
        cJSON_ArrayForEach(v, values) {
            if (w.count >= BLE_MANAGER_MAX_PACKETS || !cJSON_IsString(v)) {
                bad = "values: up to 8 hex strings";
                break;
            }
            int n = hex_decode(v->valuestring, bufs[w.count], BLE_MANAGER_MAX_PACKET_LEN + 1);
            if (n <= 0) {
                bad = "values: invalid hex";
                break;
            }
            w.packets[w.count] = bufs[w.count];
            w.lengths[w.count++] = n;
        }
    } else if (cJSON_IsString(single)) {
        int n = hex_decode(single->valuestring, bufs[0], BLE_MANAGER_MAX_PACKET_LEN + 1);
        if (n <= 0) {
            bad = "value: invalid hex";
        } else {
            w.packets[0] = bufs[0];
            w.lengths[0] = n;
            w.count = 1;
        }
    } else {
        bad = "value or values required";
    }
    if (bad) {
        cJSON_Delete(body);
        return send_error(req, "400 Bad Request", bad);
    }

    ble_op_result_t r;
    esp_err_t err = ble_manager_write(&w, &r);
    cJSON_Delete(body);

    cJSON *root = op_result_json(req, err, &r);
    cJSON_AddNumberToObject(root, "written", r.written);
    return send_json(req, root);
}

/* POST /api/ble/read
 * {"address": "...", "address_type": "public", "service_uuid": "cc00",
 *  "characteristic_uuid": "cc03"}  ->  {"ok": true, "value": "<hex>"} */
static esp_err_t ble_read_post(httpd_req_t *req)
{
    cJSON *body = read_json_body(req);
    if (!body) {
        return ESP_OK;
    }
    ble_target_t t;
    parse_target(body, &t);
    ble_read_result_t out;
    ble_op_result_t r;
    esp_err_t err = ble_manager_read(&t, &out, &r);
    cJSON_Delete(body); /* t points into body: done with it */

    cJSON *root = op_result_json(req, err, &r);
    if (err == ESP_OK) {
        char hex[BLE_MANAGER_MAX_READ_LEN * 2 + 1];
        for (size_t i = 0; i < out.length; i++) {
            sprintf(&hex[i * 2], "%02x", out.value[i]);
        }
        hex[out.length * 2] = '\0';
        cJSON_AddStringToObject(root, "value", hex);
    }
    return send_json(req, root);
}

static void reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500)); /* let the response go out */
    esp_restart();
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    send_ok(req);
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/* ---- server ------------------------------------------------------------ */

esp_err_t web_panel_start(const char *edge_id, const char *fw_version)
{
    s_edge_id = edge_id;
    s_fw_version = fw_version;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 16;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t routes[] = {
        { .uri = "/",                         .method = HTTP_GET,  .handler = index_get },
        { .uri = "/api/status",               .method = HTTP_GET,  .handler = status_get },
        { .uri = "/api/devices",              .method = HTTP_GET,  .handler = devices_get },
        { .uri = "/api/devices/clear",        .method = HTTP_POST, .handler = devices_clear_post },
        { .uri = "/api/wifi/scan",            .method = HTTP_GET,  .handler = wifi_scan_get },
        { .uri = "/api/wifi/networks",        .method = HTTP_GET,  .handler = wifi_networks_get },
        { .uri = "/api/wifi/networks",        .method = HTTP_POST, .handler = wifi_networks_post },
        { .uri = "/api/wifi/networks/delete", .method = HTTP_POST, .handler = wifi_networks_delete_post },
        { .uri = "/api/ble/write",            .method = HTTP_POST, .handler = ble_write_post },
        { .uri = "/api/ble/read",             .method = HTTP_POST, .handler = ble_read_post },
        { .uri = "/api/reboot",               .method = HTTP_POST, .handler = reboot_post },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(server, &routes[i]);
    }
    ESP_LOGI(TAG, "panel listening on port %d", cfg.server_port);
    return ESP_OK;
}
