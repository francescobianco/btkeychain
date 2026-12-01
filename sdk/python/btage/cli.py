"""Command line for a BTAGE edge and its drivers.

    btage status
    btage devices [--named]
    btage read  <address> <service> <characteristic>
    btage write <address> <service> <characteristic> <hex> [<hex>...]
    btage id115 [--band MSF0] info|battery|find|notify|call|settime|vibration|longsit ...

The edge URL comes from --edge, then $BTAGE_EDGE, then http://192.168.4.1.
"""

from __future__ import annotations

import argparse
import json
import sys

from .drivers import id115
from .edge import Edge, EdgeError


def _onoff(value: str) -> bool:
    if value not in ("on", "off"):
        raise argparse.ArgumentTypeError("expected on|off")
    return value == "on"


def _hex(value: str) -> bytes:
    try:
        return bytes.fromhex(value.replace(":", " "))
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid hex: {value}") from None


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="btage", description="Talk to a BTAGE edge and the BLE devices near it.")
    p.add_argument("--edge", help="edge URL (default $BTAGE_EDGE or http://192.168.4.1)")
    p.add_argument("--json", action="store_true", help="print raw JSON results")
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="edge status")
    s = sub.add_parser("devices", help="BLE devices seen by the edge")
    s.add_argument("--named", action="store_true", help="only devices advertising a name")

    for name in ("read", "write"):
        s = sub.add_parser(name, help=f"raw GATT {name}")
        s.add_argument("address")
        s.add_argument("service")
        s.add_argument("characteristic")
        s.add_argument("--random", action="store_true", help="random address type")
        if name == "write":
            s.add_argument("packets", nargs="+", type=_hex, help="hex packets, written in order")

    b = sub.add_parser("id115", help="ID115 Plus band (Yoho protocol, e.g. MSF0)")
    b.add_argument("--band", default="MS", help="name (prefix) or MAC address (default: first MS* seen)")
    bsub = b.add_subparsers(dest="action", required=True)
    bsub.add_parser("info", help="firmware and features")
    bsub.add_parser("battery", help="battery level and state")
    bsub.add_parser("find", help="vibrate")
    s = bsub.add_parser("notify", help="show a notification (max 48 characters)")
    s.add_argument("-t", "--type", default="whatsapp", choices=[k for k in id115.NOTIFY_TYPES if k != "call"])
    s.add_argument("text", nargs="+")
    s = bsub.add_parser("call", help="incoming call, hung up after N seconds")
    s.add_argument("-s", "--seconds", type=float, default=10)
    s.add_argument("caller", nargs="+")
    bsub.add_parser("settime", help="set the band clock to local time")
    s = bsub.add_parser("vibration", help="vibrate on notifications")
    s.add_argument("state", type=_onoff)
    s = bsub.add_parser("longsit", help="sedentary reminder")
    s.add_argument("state", type=_onoff)
    s.add_argument("minutes", type=int, nargs="?", default=60)
    return p


def _print(obj, as_json: bool) -> None:
    if as_json or not isinstance(obj, (dict, list)):
        print(json.dumps(obj, indent=2) if isinstance(obj, (dict, list)) else obj)
        return
    if isinstance(obj, dict):
        for k, v in obj.items():
            print(f"{k}: {', '.join(v) if isinstance(v, list) else v}")


def run(args: argparse.Namespace) -> None:
    edge = Edge(args.edge)

    if args.cmd == "status":
        st = edge.status()
        if args.json:
            return _print(st, True)
        print(f"edge      {st['edge']['id']}  firmware {st['edge']['firmware']}  up {st['edge']['uptime_s']} s")
        print(f"hotspot   {st['ap']['ssid']}  {st['ap']['ip']}  {st['ap']['clients']} client(s)")
        sta = st["sta"]
        print(f"internet  {sta['state']}" + (f"  {sta['ssid']}  {sta['ip']}  {sta.get('rssi', '')} dBm" if sta["ip"] else ""))
        print(f"name      {st['ap']['hostname']}")
        return

    if args.cmd == "devices":
        devices = [d for d in edge.devices() if d["name"] or not args.named]
        if args.json:
            return _print(devices, True)
        for d in sorted(devices, key=lambda d: d["rssi"], reverse=True):
            print(f"{d['address']}  {d['address_type']:<7} {d['rssi']:>4} dBm  {d['last_seen_s']:>3} s  {d['name']}")
        return

    addr_type = "random" if getattr(args, "random", False) else "public"
    if args.cmd == "read":
        print(edge.read(args.address, args.service, args.characteristic, addr_type).hex())
        return
    if args.cmd == "write":
        r = edge.write(args.address, args.service, args.characteristic, args.packets, addr_type)
        print(f"written {r['written']} packet(s) in {r['total_ms']} ms")
        return

    band = id115.ID115Plus.find(edge, args.band)
    a = args.action
    if a == "info":
        _print({"address": band.address, **band.info()}, args.json)
    elif a == "battery":
        _print(band.battery(), args.json)
    elif a == "find":
        band.find_band()
        print("vibrating")
    elif a == "notify":
        band.notify(" ".join(args.text), args.type)
        print("sent")
    elif a == "call":
        caller = " ".join(args.caller)
        print(f"ringing: {caller}")
        band.call(caller, args.seconds)
        print("call ended")
    elif a == "settime":
        band.set_time()
        print("clock set")
    elif a == "vibration":
        band.vibration(args.state)
        print("ok")
    elif a == "longsit":
        band.longsit(args.state, args.minutes)
        print("ok")


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        run(args)
    except EdgeError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    except ValueError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
