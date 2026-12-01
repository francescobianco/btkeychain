# btkeychain — BTAGE Personal Edge

BTAGE is a distributed Bluetooth Low Energy edge network that makes nearby BLE
devices remotely accessible over the Internet through portable, battery-powered
ESP32 gateways.

This repository hosts the keychain-sized personal edge: an ESP32-C3 that acts as a
remote Bluetooth adapter, reachable over MQTT.

- Vision and specification: [docs/vision.md](docs/vision.md)
- First milestone: make a wristband vibrate over the Internet with only an ESP32 as
  the Bluetooth intermediary. Reached on the local network over HTTP; MQTT next.

## Layout

| Path | Content |
|---|---|
| `firmware/esp32/` | ESP-IDF firmware: BLE scan and GATT primitives, Wi-Fi manager, local panel |
| `sdk/python/` | Python client and device drivers, see [its README](sdk/python/README.md) |

## Firmware

Requires ESP-IDF v6.1 (`. ~/esp/esp-idf-v6.1.1/export.sh`).

```shell
cd firmware/esp32
idf.py set-target esp32      # or esp32c3
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

On boot the edge opens the `BTAGE-XXXX` hotspot (password `btage-setup`, set in
menuconfig under "BTAGE Edge"). The panel is at http://192.168.4.1/; once a
Wi-Fi network is saved from the panel it is also reachable on the LAN by IP and
as `btage-xxxx.local`.

## Local API

| Method | Path | Purpose |
|---|---|---|
| GET | `/api/status` | edge, hotspot, uplink, BLE state |
| GET | `/api/devices` | BLE devices seen |
| POST | `/api/ble/read` | `{address, service_uuid, characteristic_uuid}` → `{value: hex}` |
| POST | `/api/ble/write` | `{address, service_uuid, characteristic_uuid, values: [hex, …]}` |
| GET | `/api/wifi/scan` | nearby networks |
| GET/POST | `/api/wifi/networks` | saved networks / add `{ssid, password}` |
| POST | `/api/wifi/networks/delete` | `{ssid}` |
| POST | `/api/reboot` | restart |

The API has no authentication yet: anyone on the hotspot or the LAN can use it.
