#!/usr/bin/env python3
import unittest

from native_wire import (
    INIT_REQUEST,
    make_native_message,
    parse_native_message,
    make_u16_data_packet,
)


class WireTests(unittest.TestCase):
    def test_init_request_bytes(self):
        self.assertEqual(
            make_native_message(INIT_REQUEST),
            bytes.fromhex("00 00 00 b0"),
        )

    def test_native_roundtrip(self):
        message = make_native_message(7, b"\x01\x00\x00\x00")
        kind, payload = parse_native_message(message)
        self.assertEqual(kind, 7)
        self.assertEqual(payload, b"\x01\x00\x00\x00")

    def test_data_packet_header(self):
        message = make_u16_data_packet(1, 1, list(range(16)))
        kind, payload = parse_native_message(message)
        self.assertEqual(kind, 1)
        self.assertEqual(len(payload), 48 + 32)
        self.assertEqual(payload[0], 48)      # DataPacketHeader size
        self.assertEqual(payload[1], 1)       # packet type DATA
        self.assertEqual(payload[4:8], b"\x01\x00\x00\x00")
        self.assertEqual(payload[8:12], b"\x20\x00\x00\x00")


if __name__ == "__main__":
    unittest.main()
