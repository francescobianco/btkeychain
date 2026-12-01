#include <stdio.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"

#include "ble_manager.h"
#include "web_panel.h"
#include "wifi_manager.h"

static const char *TAG = "btage";

static char s_edge_id[20];

static void on_new_device(const ble_seen_device_t *dev)
{
    ESP_LOGI(TAG, "BLE new: %s (%s) rssi=%d name=\"%s\"", dev->addr_str,
             ble_manager_addr_type_str(dev->addr_type), dev->rssi, dev->name);
}

static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

void app_main(void)
{
    init_nvs();

    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    snprintf(s_edge_id, sizeof(s_edge_id), "edge-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    const char *version = esp_app_get_description()->version;
    ESP_LOGI(TAG, "BTAGE edge %s starting, firmware %s", s_edge_id, version);

    ESP_ERROR_CHECK(wifi_manager_init(CONFIG_BTAGE_AP_PASSWORD));
    ESP_ERROR_CHECK(web_panel_start(s_edge_id, version));
    ESP_ERROR_CHECK(ble_manager_init(on_new_device));
}
