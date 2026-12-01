"""Offline tests for the ID115 Plus driver: packets and parsers.

Reference values come from the id115 project (verified on a real band) and
from reads of the MSF0 band through the edge.
"""

import datetime as dt
import unittest

from btage.drivers import id115


class Packets(unittest.TestCase):
    def test_find(self):
        self.assertEqual(id115.find_packet().hex(), "0801")

    def test_notify_ciao_matches_id115_readme(self):
        # bluetoothctl example in the id115 README: WhatsApp "ciao"
        self.assertEqual([p.hex() for p in id115.notify_packets("ciao")],
                         ["f21504006300690061006f000000000000000000"])

    def test_notify_ciao_sent_to_msf0(self):
        # the packet that showed "Ciao!" on the MSF0 through the keychain
        self.assertEqual([p.hex() for p in id115.notify_packets("Ciao!")],
                         ["f21505004300690061006f002100000000000000"])

    def test_notify_splits_every_8_chars(self):
        packets = id115.notify_packets("abcdefghij", "sms")
        self.assertEqual(len(packets), 2)
        self.assertEqual(packets[0][:4], bytes([0xF2, 0x10, 10, 0]))
        self.assertEqual(packets[1][:4], bytes([0xF2, 0x10, 10, 1]))
        self.assertTrue(all(len(p) == 20 for p in packets))
        self.assertEqual(packets[1][4:8], "ij".encode("utf-16-le"))

    def test_notify_truncates_to_48(self):
        packets = id115.notify_packets("x" * 60)
        self.assertEqual(len(packets), 6)
        self.assertEqual(packets[0][2], 48)

    def test_notify_replaces_non_bmp(self):
        self.assertEqual(id115.notify_packets("a😀")[0][4:8], "a?".encode("utf-16-le"))

    def test_notify_rejects_bad_input(self):
        with self.assertRaises(ValueError):
            id115.notify_packets("")
        with self.assertRaises(ValueError):
            id115.notify_packets("hi", "telegram")
        with self.assertRaises(ValueError):
            id115.notify_packets("hi", "call")

    def test_call(self):
        self.assertEqual(id115.call_packets("Mamma")[0][:4], bytes([0xF2, 0x03, 5, 0]))
        self.assertEqual(id115.end_call_packet().hex(), "f20300")

    def test_time(self):
        self.assertEqual(id115.time_packet(dt.datetime(2026, 12, 1, 13, 45, 7)).hex(), "04001a0c010d2d07")

    def test_settings(self):
        self.assertEqual(id115.vibration_packet(True).hex(), "0101")
        self.assertEqual(id115.longsit_packet(True, 300).hex(), "07012c01")


class Parsers(unittest.TestCase):
    def test_battery_from_msf0(self):
        value = bytes.fromhex("501a0b1e0a070a03000f0001181000150000fd16")
        self.assertEqual(id115.parse_battery(value), {"percent": 80, "state": "not charging"})

    def test_info_from_msf0(self):
        value = bytes.fromhex("000000000000000000000080276700030000fd16")
        info = id115.parse_info(value)
        self.assertEqual(info["firmware"], "27.67.00.80")  # as documented in the id115 README
        # The README lists flags 03 00 00 00; through the edge byte 18 reads 0xfd.
        # cc03 ends with the same "fd16" bytes, so it may be a constant trailer:
        # only the documented part is asserted until a read from BlueZ confirms it.
        self.assertEqual(info["flags"][:6], "030000")
        self.assertEqual(info["features"][:2], ["kmd", "multi-sport"])


if __name__ == "__main__":
    unittest.main()
