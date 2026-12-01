#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BLE_MANAGER_MAX_DEVICES 64

typedef struct {
    char addr_str[18];        /* "AA:BB:CC:DD:EE:FF" */
    uint8_t addr_type;        /* BLE_ADDR_* */
    int8_t rssi;              /* last seen */
    char name[32];            /* empty if never advertised */
    int32_t company_id;       /* Bluetooth SIG company id from manufacturer data, -1 if none */
    uint32_t first_seen_ms;
    uint32_t last_seen_ms;
    uint32_t seen_count;
} ble_seen_device_t;

/* Called (from the NimBLE host task) the first time a device is seen. */
typedef void (*ble_device_seen_cb_t)(const ble_seen_device_t *dev);

esp_err_t ble_manager_init(ble_device_seen_cb_t on_new_device);

const char *ble_manager_addr_type_str(uint8_t addr_type);

bool ble_manager_is_scanning(void);

/* Copies up to max devices seen within the last max_age_ms (0 = all) into out,
 * returns how many were copied. Thread safe. */
size_t ble_manager_get_devices(ble_seen_device_t *out, size_t max, uint32_t max_age_ms);

/* Forget all devices in the table. */
void ble_manager_clear_devices(void);

/* ---- Remote BLE primitives ----------------------------------------------
 * Generic GATT operations: the edge knows nothing about specific devices,
 * drivers elsewhere build the payloads. One operation runs at a time; the
 * scan is paused while it runs. Call from any task except the NimBLE host. */

#define BLE_MANAGER_MAX_PACKETS 8
#define BLE_MANAGER_MAX_PACKET_LEN 20 /* default ATT MTU 23 - 3 */
#define BLE_MANAGER_MAX_READ_LEN 22   /* single ATT read with default MTU */

typedef struct {
    const char *address;             /* "AA:BB:CC:DD:EE:FF" */
    const char *address_type;        /* "public" (default) or "random" */
    const char *service_uuid;        /* "cc00" or full 128-bit form */
    const char *characteristic_uuid; /* "cc06" or full 128-bit form */
} ble_target_t;

typedef struct {
    ble_target_t target;
    const uint8_t *packets[BLE_MANAGER_MAX_PACKETS];
    size_t lengths[BLE_MANAGER_MAX_PACKETS];
    size_t count;
    bool with_response;              /* ATT write request (acknowledged) vs command */
} ble_write_request_t;

typedef struct {
    uint8_t value[BLE_MANAGER_MAX_READ_LEN];
    size_t length;
} ble_read_result_t;

typedef struct {
    const char *error;   /* NULL on success, else a short reason */
    int code;            /* NimBLE / ATT status of the failing step */
    size_t written;      /* packets written (write only) */
    uint32_t connect_ms; /* time to establish the link */
    uint32_t total_ms;
} ble_op_result_t;

/* Connect, find the characteristic, write each packet in order, disconnect. */
esp_err_t ble_manager_write(const ble_write_request_t *req, ble_op_result_t *res);

/* Connect, find the characteristic, read its value, disconnect. */
esp_err_t ble_manager_read(const ble_target_t *target, ble_read_result_t *out, ble_op_result_t *res);
