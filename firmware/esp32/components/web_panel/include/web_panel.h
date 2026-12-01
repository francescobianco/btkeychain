#pragma once

#include "esp_err.h"

/* Start the local management panel on port 80: a single page at "/" plus a
 * JSON API under /api (status, BLE devices, Wi-Fi networks, reboot). */
esp_err_t web_panel_start(const char *edge_id, const char *fw_version);
