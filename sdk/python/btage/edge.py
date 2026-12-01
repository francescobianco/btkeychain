"""HTTP client for a BTAGE edge (the keychain's local API).

The edge exposes generic Remote BLE primitives only: it knows nothing about
specific devices. Device drivers (see btage.drivers) build the payloads and
call these primitives.
"""

from __future__ import annotations

import json
import os
import urllib.error
import urllib.request
from typing import Any, Iterable, Optional

DEFAULT_URL = "http://192.168.4.1"


class EdgeError(Exception):
    """The edge refused the request or the BLE operation failed."""

    def __init__(self, message: str, status: Optional[int] = None, code: Optional[int] = None):
        super().__init__(message)
        self.status = status  # HTTP status
        self.code = code      # NimBLE / ATT status reported by the edge


class Edge:
    """A BTAGE edge reachable over HTTP.

    url defaults to $BTAGE_EDGE, then to the hotspot address 192.168.4.1.
    BLE operations connect, act and disconnect: they take a few seconds,
    more with a weak signal, hence the generous default timeout.
    """

    def __init__(self, url: Optional[str] = None, timeout: float = 30.0):
        self.url = (url or os.environ.get("BTAGE_EDGE") or DEFAULT_URL).rstrip("/")
        if "://" not in self.url:
            self.url = "http://" + self.url
        self.timeout = timeout

    # ---- transport ----

    def _call(self, path: str, body: Optional[dict] = None) -> dict:
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.url + path, data=data, method="GET" if data is None else "POST")
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                return json.load(r)
        except urllib.error.HTTPError as e:
            try:
                payload = json.load(e)
            except ValueError:
                payload = {}
            raise EdgeError(payload.get("error") or str(e), status=e.code, code=payload.get("code")) from None
        except urllib.error.URLError as e:
            raise EdgeError(f"edge unreachable at {self.url}: {e.reason}") from None

    # ---- edge ----

    def status(self) -> dict:
        return self._call("/api/status")

    def devices(self) -> list[dict]:
        """BLE devices the edge has seen, most recent data first."""
        return self._call("/api/devices")["devices"]

    def find_device(self, name_or_address: str) -> dict:
        """Look a device up by MAC address or advertised name (exact, then prefix)."""
        devices = self.devices()
        key = name_or_address.upper()
        for match in (
            lambda d: d["address"].upper() == key,
            lambda d: d["name"].upper() == key,
            lambda d: d["name"].upper().startswith(key),
        ):
            found = sorted((d for d in devices if match(d)), key=lambda d: d["last_seen_s"])
            if found:
                return found[0]
        raise EdgeError(f"device {name_or_address!r} not seen by the edge")

    # ---- Remote BLE primitives ----

    def write(self, address: str, service_uuid: str, characteristic_uuid: str,
              packets: Iterable[bytes], address_type: str = "public", response: bool = True) -> dict:
        """Connect, write each packet (max 8, 20 bytes each) in order, disconnect."""
        body: dict[str, Any] = {
            "address": address,
            "address_type": address_type,
            "service_uuid": service_uuid,
            "characteristic_uuid": characteristic_uuid,
            "values": [bytes(p).hex() for p in packets],
            "response": response,
        }
        return self._checked(self._call("/api/ble/write", body))

    def read(self, address: str, service_uuid: str, characteristic_uuid: str,
             address_type: str = "public") -> bytes:
        """Connect, read the characteristic value, disconnect."""
        body = {
            "address": address,
            "address_type": address_type,
            "service_uuid": service_uuid,
            "characteristic_uuid": characteristic_uuid,
        }
        return bytes.fromhex(self._checked(self._call("/api/ble/read", body))["value"])

    @staticmethod
    def _checked(result: dict) -> dict:
        if not result.get("ok"):
            raise EdgeError(result.get("error", "operation failed"), code=result.get("code"))
        return result
