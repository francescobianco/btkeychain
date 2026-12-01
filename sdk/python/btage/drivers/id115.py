"""Driver for ID115 Plus wristbands (Yoho Sports / uThink protocol).

These bands advertise as "MS..." (e.g. MSF0) and expose service cc00:

    cc02  device info (read): firmware = bytes 12.13.14.11, feature flags 15..18
    cc03  battery (read): byte 0 = percent, byte 7 = state
    cc06  commands (write)

Protocol reverse-engineered from the Yoho Sports app, see the id115 project.
Not compatible with the ID115U (IDO/VeryFit protocol, service 0af0).

Deliberately left out: factory reset (F1 03) and anything on the Maxscend
OTA service fd00. This driver only uses the band's stock firmware commands.

The packet builders and parsers are plain functions so they can be tested
and reused by other transports (MQTT) without an edge.
"""

from __future__ import annotations

import datetime as _dt
import time
from typing import Optional

from ..edge import Edge

SERVICE = "cc00"
CHAR_INFO = "cc02"
CHAR_BATTERY = "cc03"
CHAR_COMMAND = "cc06"

MAX_TEXT = 48          # characters per notification, as in the app
CHUNK_CHARS = 8        # characters per packet (16 bytes of UTF-16LE)

NOTIFY_TYPES = {
    "call": 0x03, "sms": 0x10, "wechat": 0x11, "qq": 0x12, "facebook": 0x13,
    "twitter": 0x14, "whatsapp": 0x15, "instagram": 0x16, "line": 0x17,
}

BATTERY_STATES = {0: "normal", 1: "charging", 2: "charged", 3: "not charging"}

# (byte index in cc02, bit, feature)
FEATURES = [
    (15, 0, "kmd"), (15, 1, "multi-sport"), (15, 2, "hr-bp-sync"), (15, 7, "watchface"),
    (16, 1, "weather"), (16, 4, "music"), (16, 5, "hid"), (16, 7, "bt-audio"),
    (17, 2, "temperature"), (17, 4, "heart-rate"), (17, 5, "blood-pressure"),
    (18, 0, "contacts"),
]


# ---- packet builders --------------------------------------------------------

def find_packet() -> bytes:
    """Vibrate: "find my band"."""
    return bytes([0x08, 0x01])


def push_packets(kind: int, text: str) -> list[bytes]:
    """Text push: F2 <type> <total chars> <seq> <8 chars UTF-16LE, zero padded>.

    Characters outside the Basic Multilingual Plane (most emoji) are replaced
    with "?": the band counts UTF-16 units and has no glyphs for them anyway.
    Text longer than 48 characters is truncated, as the app does.
    """
    text = "".join(c if ord(c) <= 0xFFFF else "?" for c in text)[:MAX_TEXT]
    if not text:
        raise ValueError("empty text")
    packets = []
    for seq, start in enumerate(range(0, len(text), CHUNK_CHARS)):
        chunk = text[start:start + CHUNK_CHARS].encode("utf-16-le").ljust(2 * CHUNK_CHARS, b"\0")
        packets.append(bytes([0xF2, kind, len(text), seq]) + chunk)
    return packets


def notify_packets(text: str, kind: str = "whatsapp") -> list[bytes]:
    if kind not in NOTIFY_TYPES or kind == "call":
        raise ValueError(f"unknown notification type {kind!r}; use one of: "
                         + ", ".join(k for k in NOTIFY_TYPES if k != "call"))
    return push_packets(NOTIFY_TYPES[kind], text)


def call_packets(caller: str) -> list[bytes]:
    """Incoming call: the caller name or number as a type 03 push."""
    return push_packets(NOTIFY_TYPES["call"], caller)


def end_call_packet() -> bytes:
    return bytes([0xF2, 0x03, 0x00])


def time_packet(when: Optional[_dt.datetime] = None) -> bytes:
    """Set clock: 04 00 <year-2000> <month> <day> <hour> <min> <sec>."""
    t = when or _dt.datetime.now()
    return bytes([0x04, 0x00, t.year - 2000, t.month, t.day, t.hour, t.minute, t.second])


def vibration_packet(on: bool) -> bytes:
    """Vibrate on notifications."""
    return bytes([0x01, int(on)])


def longsit_packet(on: bool, minutes: int = 60) -> bytes:
    """Sedentary reminder: 07 <on> <minutes u16 LE>."""
    if not 1 <= minutes <= 0xFFFF:
        raise ValueError("minutes out of range")
    return bytes([0x07, int(on), minutes & 0xFF, minutes >> 8])


# ---- parsers ----------------------------------------------------------------

def parse_battery(value: bytes) -> dict:
    if len(value) < 8:
        raise ValueError(f"battery value too short: {value.hex()}")
    return {"percent": value[0], "state": BATTERY_STATES.get(value[7], f"state {value[7]}")}


def parse_info(value: bytes) -> dict:
    if len(value) < 19:
        raise ValueError(f"info value too short: {value.hex()}")
    return {
        "firmware": ".".join(f"{value[i]:02x}" for i in (12, 13, 14, 11)),
        "flags": value[15:19].hex(),
        "features": [name for i, bit, name in FEATURES if value[i] >> bit & 1],
    }


# ---- device -----------------------------------------------------------------

class ID115Plus:
    """An ID115 Plus band reached through a BTAGE edge."""

    def __init__(self, edge: Edge, address: str, address_type: str = "public"):
        self.edge = edge
        self.address = address
        self.address_type = address_type

    @classmethod
    def find(cls, edge: Edge, name_or_address: str = "MS") -> "ID115Plus":
        """Use the band the edge has seen with this name (prefix) or address."""
        d = edge.find_device(name_or_address)
        return cls(edge, d["address"], d["address_type"])

    def _write(self, *packets: bytes) -> dict:
        return self.edge.write(self.address, SERVICE, CHAR_COMMAND, packets, self.address_type)

    def _read(self, char: str) -> bytes:
        return self.edge.read(self.address, SERVICE, char, self.address_type)

    def info(self) -> dict:
        return parse_info(self._read(CHAR_INFO))

    def battery(self) -> dict:
        return parse_battery(self._read(CHAR_BATTERY))

    def find_band(self) -> dict:
        return self._write(find_packet())

    def notify(self, text: str, kind: str = "whatsapp") -> dict:
        return self._write(*notify_packets(text, kind))

    def call(self, caller: str, ring_seconds: float = 10) -> None:
        """Ring with caller shown, then hang up after ring_seconds."""
        self._write(*call_packets(caller))
        time.sleep(ring_seconds)
        self._write(end_call_packet())

    def set_time(self, when: Optional[_dt.datetime] = None) -> dict:
        return self._write(time_packet(when))

    def vibration(self, on: bool) -> dict:
        return self._write(vibration_packet(on))

    def longsit(self, on: bool, minutes: int = 60) -> dict:
        return self._write(longsit_packet(on, minutes))
