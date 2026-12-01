#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define WIFI_MANAGER_MAX_NETWORKS 5

typedef struct {
    /* Access point (always on, for local management) */
    char ap_ssid[33];
    char hostname[40]; /* mDNS name, e.g. "btage-3649.local" */
    char ap_ip[16];
    int ap_clients;

    /* Station (uplink to a known network) */
    const char *sta_state; /* "idle", "connecting", "connected", "no_known_network" */
    char sta_ssid[33];
    char sta_ip[16];
    int8_t sta_rssi;
} wifi_status_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    bool secure;
    bool known;
} wifi_scan_result_t;

/* Start Wi-Fi in AP+STA mode. The AP is named BTAGE-XXXX (last MAC bytes)
 * and protected with ap_password (min 8 chars). The STA side connects to the
 * strongest saved network and reconnects with backoff. The edge announces
 * itself over mDNS as btage-xxxx.local with an _http._tcp service on both
 * interfaces, so the panel is reachable on the LAN without knowing its IP. */
esp_err_t wifi_manager_init(const char *ap_password);

void wifi_manager_get_status(wifi_status_t *out);

/* Blocking scan of nearby networks. Returns the number of results or -1. */
int wifi_manager_scan(wifi_scan_result_t *out, int max);

/* Saved networks (SSIDs only, passwords never leave the device). */
int wifi_manager_list_networks(char ssids[][33], int max);
esp_err_t wifi_manager_add_network(const char *ssid, const char *password);
esp_err_t wifi_manager_remove_network(const char *ssid);
