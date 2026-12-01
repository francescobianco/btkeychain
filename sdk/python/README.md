# btage — Python client and drivers

Client for a BTAGE edge (the keychain) and drivers for the BLE devices near it.
Standard library only, Python 3.9+.

The edge exposes generic Remote BLE primitives (`/api/ble/read`, `/api/ble/write`):
it knows nothing about specific devices. Drivers here build the payloads, so new
devices are supported without reflashing the keychain.

## Command line

```shell
cd sdk/python
python3 -m btage status                       # edge, hotspot, uplink, mDNS name
python3 -m btage devices --named              # BLE devices the edge sees

python3 -m btage id115 --band MSF0 battery    # 80%, not charging
python3 -m btage id115 --band MSF0 info       # firmware 27.67.00.80, features
python3 -m btage id115 --band MSF0 notify "Ciao!"
python3 -m btage id115 --band MSF0 notify -t sms "Arrivo tra 5 minuti"
python3 -m btage id115 --band MSF0 call -s 15 "Mamma"
python3 -m btage id115 --band MSF0 find       # vibrate
python3 -m btage id115 --band MSF0 settime

python3 -m btage read  BA:03:5C:0B:21:E1 cc00 cc03          # raw GATT read
python3 -m btage write BA:03:5C:0B:21:E1 cc00 cc06 0801     # raw GATT write
```

The edge is `--edge`, else `$BTAGE_EDGE`, else the hotspot `http://192.168.4.1`.
On the LAN use its IP or mDNS name: `--edge btage-3649.local`.
`--band` takes a name (prefix) or MAC address, resolved through the edge's device table.

Installed with `pip install -e sdk/python`, the same commands run as `btage …`.

## Library

```python
from btage import Edge
from btage.drivers.id115 import ID115Plus

edge = Edge("http://btage-3649.local")
band = ID115Plus.find(edge, "MSF0")
band.notify("Ciao!")
print(band.battery())   # {'percent': 80, 'state': 'not charging'}
```

## Drivers

| Driver | Devices | Protocol |
|---|---|---|
| `btage.drivers.id115` | ID115 Plus, advertising as `MS…` (e.g. MSF0) | Yoho Sports, service `cc00` |

The ID115 driver uses only the band's stock firmware commands. Factory reset and the
Maxscend OTA service `fd00` are deliberately not implemented.

## Tests

```shell
cd sdk/python && python3 -m unittest discover -s tests -v
```

Offline: packets and parsers checked against values verified on a real band.
