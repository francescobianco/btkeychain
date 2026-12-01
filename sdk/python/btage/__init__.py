"""BTAGE: remote access to nearby BLE devices through ESP32 edge gateways."""

from .edge import Edge, EdgeError

__all__ = ["Edge", "EdgeError"]
__version__ = "0.1.0"
