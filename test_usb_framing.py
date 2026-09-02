#!/usr/bin/env python3
"""Tests for the DAQ Jam USB transport (COBS + CRC-16 + binary signal config)."""

import struct
import unittest

from native_wire import (
    INIT_REQUEST,
    SUBSCRIBE_COMMAND,
    make_native_message,
    parse_native_message,
)
from usb_framing import (
    CONFIG_FLAG_RAW_COUNTS,
    CONFIG_SIZE,
    DAQJAM_DATA,
    DAQJAM_DEVICE_INFO,
    DAQJAM_SIGNAL_CONFIG,
    DATA_HEADER_SIZE,
    DEVICE_INFO_FIXED_SIZE,
    TRANSPORT_REVISION,
    SAMPLE_TYPE_INT16,
    SAMPLE_TYPE_UINT16,
    UNIT_COUNTS,
    UNIT_VOLT,
    DeviceInfo,
    FrameReader,
    SignalConfig,
    cobs_decode,
    cobs_encode,
    crc16,
    decode_frame,
    encode_frame,
    make_data_message,
    parse_data_payload,
)


class Crc16Tests(unittest.TestCase):
    def test_known_vector(self):
        # CRC-16/CCITT-FALSE of "123456789" is 0x29B1 (catalogue check value).
        self.assertEqual(crc16(b"123456789"), 0x29B1)

    def test_empty_is_init_value(self):
        self.assertEqual(crc16(b""), 0xFFFF)

    def test_detects_single_bit_flip(self):
        data = bytes(range(64))
        flipped = bytearray(data)
        flipped[17] ^= 0x01
        self.assertNotEqual(crc16(data), crc16(bytes(flipped)))


class CobsTests(unittest.TestCase):
    def test_roundtrip_of_awkward_payloads(self):
        cases = [
            b"",
            b"\x00",
            b"\x00\x00",
            b"\x01",
            b"\x01\x00",
            b"\x00\x01",
            bytes(range(256)),
            b"\xff" * 253,
            b"\xff" * 254,  # exactly one full COBS group
            b"\xff" * 255,  # forces a group split
            b"\xff" * 600,
            b"\x00" * 300,
            bytes(range(256)) * 3,
        ]
        for payload in cases:
            with self.subTest(length=len(payload)):
                encoded = cobs_encode(payload)
                self.assertNotIn(0, encoded, "encoded body must be 0x00-free")
                self.assertEqual(cobs_decode(encoded), payload)

    def test_overhead_is_bounded(self):
        # COBS costs one byte per 254 bytes of data, plus the leading code byte.
        for length in (1, 100, 254, 255, 508, 1000):
            payload = b"\xaa" * length
            overhead = len(cobs_encode(payload)) - length
            self.assertLessEqual(overhead, 1 + (length // 254) + 1)

    def test_rejects_embedded_zero(self):
        with self.assertRaises(ValueError):
            cobs_decode(b"\x03a\x00b")

    def test_rejects_truncated_group(self):
        with self.assertRaises(ValueError):
            cobs_decode(b"\x09ab")


class FrameTests(unittest.TestCase):
    def test_roundtrip_native_message(self):
        message = make_native_message(SUBSCRIBE_COMMAND, struct.pack("<I", 7))
        frame = encode_frame(message)
        self.assertTrue(frame.startswith(b"\x00") and frame.endswith(b"\x00"))
        self.assertNotIn(0, frame[1:-1], "only the delimiters may be 0x00")
        self.assertEqual(decode_frame(frame[1:-1]), message)

    def test_empty_payload_message_survives(self):
        # INIT_REQUEST is a bare 4-byte header whose bytes are 00 00 00 b0,
        # i.e. three zeros -- the case naive framing gets wrong.
        message = make_native_message(INIT_REQUEST)
        self.assertEqual(message, bytes.fromhex("00 00 00 b0"))
        frame = encode_frame(message)
        self.assertNotIn(0, frame[1:-1])
        self.assertEqual(decode_frame(frame[1:-1]), message)

    def test_corrupted_byte_is_rejected(self):
        message = make_native_message(DAQJAM_DATA, bytes(range(40)))
        frame = bytearray(encode_frame(message)[1:-1])
        frame[5] ^= 0x08  # flip a bit inside the encoded body
        with self.assertRaises(ValueError):
            decode_frame(bytes(frame))

    def test_too_short_frame_is_rejected(self):
        with self.assertRaises(ValueError):
            decode_frame(cobs_encode(b"\x01\x02"))


class FrameReaderTests(unittest.TestCase):
    def setUp(self):
        self.errors = []
        self.reader = FrameReader(on_error=self.errors.append)

    def test_reassembles_across_arbitrary_chunk_boundaries(self):
        messages = [
            make_native_message(INIT_REQUEST),
            SignalConfig(numeric_id=1, name="AI0").to_message(),
            make_data_message(1, 1, list(range(16)), SAMPLE_TYPE_UINT16),
        ]
        stream = b"".join(encode_frame(m) for m in messages)

        for chunk_size in (1, 2, 3, 7, 64, len(stream)):
            with self.subTest(chunk_size=chunk_size):
                reader = FrameReader(on_error=self.errors.append)
                received = []
                for start in range(0, len(stream), chunk_size):
                    received.extend(reader.feed(stream[start : start + chunk_size]))
                self.assertEqual(received, messages)
        self.assertEqual(self.errors, [])

    def test_resynchronises_after_corruption(self):
        good_a = make_native_message(DAQJAM_DATA, bytes(range(20)))
        good_b = make_native_message(DAQJAM_DATA, bytes(range(20, 40)))

        corrupt = bytearray(encode_frame(good_a))
        corrupt[3] ^= 0xFF  # damage the first frame beyond CRC repair

        stream = bytes(corrupt) + encode_frame(good_b)
        received = list(self.reader.feed(stream))

        self.assertEqual(received, [good_b], "the good frame after damage must arrive")
        self.assertEqual(len(self.errors), 1)

    def test_survives_leading_garbage_from_a_mid_stream_attach(self):
        # Opening the port mid-transmission hands us a partial frame first.
        # The leading delimiter of the next frame separates that garbage from
        # it, so no *complete* frame is lost -- this is what the extra byte in
        # encode_frame buys.
        good = make_native_message(DAQJAM_DATA, bytes(range(30)))
        stream = b"\x11\x22\x33\x44" + encode_frame(good)
        received = list(self.reader.feed(stream))
        self.assertEqual(received, [good])
        self.assertEqual(len(self.errors), 1, "the garbage itself is reported")

    def test_partial_frame_then_good_frames(self):
        # A truncated frame with no trailing delimiter, then two good frames.
        a = make_native_message(DAQJAM_DATA, bytes(range(20)))
        b = make_native_message(DAQJAM_DATA, bytes(range(20, 40)))
        truncated = encode_frame(a)[:12]  # cut mid-body
        stream = truncated + encode_frame(a) + encode_frame(b)
        received = list(self.reader.feed(stream))
        self.assertEqual(received, [a, b], "both complete frames must survive")

    def test_back_to_back_delimiters_are_ignored(self):
        good = make_native_message(INIT_REQUEST)
        stream = b"\x00\x00" + encode_frame(good) + b"\x00\x00"
        self.assertEqual(list(self.reader.feed(stream)), [good])
        self.assertEqual(self.errors, [])

    def test_buffer_does_not_grow_without_bound(self):
        reader = FrameReader(on_error=self.errors.append, max_frame_bytes=128)
        for _ in range(20):
            list(reader.feed(b"\xaa" * 64))  # never a delimiter
        self.assertTrue(self.errors)
        self.assertLessEqual(len(reader._buffer), 128)


class SignalConfigTests(unittest.TestCase):
    def test_payload_size_is_fixed_plus_name(self):
        config = SignalConfig(numeric_id=3, name="AI0")
        self.assertEqual(len(config.to_payload()), 4 + 1 + 3 + CONFIG_SIZE)
        self.assertEqual(CONFIG_SIZE, 24)

    def test_roundtrip(self):
        config = SignalConfig(
            numeric_id=42,
            name="Analog In 0",
            sample_type=SAMPLE_TYPE_INT16,
            unit_code=UNIT_VOLT,
            flags=0,
            sample_rate_num=125000,
            sample_rate_den=13,
            range_low=-5.0,
            range_high=5.0,
            samples_per_packet=32,
        )
        restored = SignalConfig.from_payload(config.to_payload())
        self.assertEqual(restored, config)

    def test_free_running_adc_rate_is_exact(self):
        # 16 MHz / (128 prescaler * 13 cycles) = 125000/13 Hz, which is not
        # representable as an integer and loses precision as a float32.
        config = SignalConfig(
            numeric_id=1, name="AI0", sample_rate_num=125000, sample_rate_den=13
        )
        restored = SignalConfig.from_payload(config.to_payload())
        self.assertEqual((restored.sample_rate_num, restored.sample_rate_den), (125000, 13))
        self.assertAlmostEqual(restored.sample_rate_hz, 9615.384615384615)

    def test_message_wraps_in_the_right_payload_type(self):
        message = SignalConfig(numeric_id=1, name="AI0").to_message()
        payload_type, payload = parse_native_message(message)
        self.assertEqual(payload_type, DAQJAM_SIGNAL_CONFIG)
        self.assertEqual(SignalConfig.from_payload(payload).name, "AI0")

    def test_defaults_describe_an_uno_adc(self):
        config = SignalConfig(numeric_id=1, name="AI0")
        self.assertEqual(config.sample_type, SAMPLE_TYPE_UINT16)
        self.assertEqual(config.unit_code, UNIT_COUNTS)
        self.assertEqual(config.flags & CONFIG_FLAG_RAW_COUNTS, CONFIG_FLAG_RAW_COUNTS)
        self.assertEqual((config.range_low, config.range_high), (0.0, 1023.0))

    def test_rejects_zero_denominator(self):
        with self.assertRaises(ValueError):
            SignalConfig(numeric_id=1, name="AI0", sample_rate_den=0).to_payload()

    def test_rejects_truncated_payload(self):
        payload = SignalConfig(numeric_id=1, name="AI0").to_payload()
        with self.assertRaises(ValueError):
            SignalConfig.from_payload(payload[:-1])

    def test_rejects_unsupported_sample_type(self):
        payload = bytearray(SignalConfig(numeric_id=1, name="AI0").to_payload())
        payload[4 + 1 + 3 + 1] = 99  # sample_type field
        with self.assertRaises(ValueError):
            SignalConfig.from_payload(bytes(payload))


class DeviceInfoTests(unittest.TestCase):
    def test_roundtrip(self):
        info = DeviceInfo(
            model="Arduino Uno R3",
            serial="DAQJAM-0001",
            firmware_major=1,
            firmware_minor=2,
            firmware_patch=3,
        )
        restored = DeviceInfo.from_payload(info.to_payload())
        self.assertEqual(restored, info)
        self.assertEqual(restored.firmware_version, "1.2.3")

    def test_payload_size_is_fixed_plus_strings(self):
        info = DeviceInfo(model="Uno", serial="ABC")
        self.assertEqual(len(info.to_payload()), DEVICE_INFO_FIXED_SIZE + 3 + 3)
        self.assertEqual(DEVICE_INFO_FIXED_SIZE, 6)

    def test_message_wraps_in_the_right_payload_type(self):
        message = DeviceInfo(model="Uno", serial="X").to_message()
        payload_type, payload = parse_native_message(message)
        self.assertEqual(payload_type, DAQJAM_DEVICE_INFO)
        self.assertEqual(DeviceInfo.from_payload(payload).model, "Uno")

    def test_empty_serial_is_allowed(self):
        # A board whose USB bridge has no unique serial may legitimately send
        # none, leaving the host to fall back to the USB descriptor.
        info = DeviceInfo(model="Clone", serial="")
        restored = DeviceInfo.from_payload(info.to_payload())
        self.assertEqual(restored.serial, "")

    def test_defaults_declare_the_current_revision(self):
        self.assertEqual(DeviceInfo().protocol_version, TRANSPORT_REVISION)
        self.assertEqual(TRANSPORT_REVISION, 2)

    def test_rejects_truncation(self):
        payload = DeviceInfo(model="Uno", serial="ABC").to_payload()
        with self.assertRaises(ValueError):
            DeviceInfo.from_payload(payload[:-1])
        with self.assertRaises(ValueError):
            DeviceInfo.from_payload(payload[:3])

    def test_rejects_unknown_revision(self):
        payload = bytearray(DeviceInfo(model="Uno", serial="A").to_payload())
        payload[0] = 99
        with self.assertRaises(ValueError):
            DeviceInfo.from_payload(bytes(payload))

    def test_revision_1_signal_config_still_accepted(self):
        # A revision 1 device never sends DEVICE_INFO but must still stream.
        config = SignalConfig(numeric_id=1, name="AI0", protocol_version=1)
        restored = SignalConfig.from_payload(config.to_payload())
        self.assertEqual(restored.protocol_version, 1)

    def test_signal_config_rejects_unknown_revision(self):
        payload = bytearray(SignalConfig(numeric_id=1, name="AI0").to_payload())
        payload[4 + 1 + 3] = 99  # protocolVersion field
        with self.assertRaises(ValueError):
            SignalConfig.from_payload(bytes(payload))


class DataMessageTests(unittest.TestCase):
    def test_header_is_ten_bytes_not_fortyeight(self):
        self.assertEqual(DATA_HEADER_SIZE, 10)
        message = make_data_message(1, 1, list(range(16)), SAMPLE_TYPE_UINT16)
        _, payload = parse_native_message(message)
        self.assertEqual(len(payload), 10 + 32)

    def test_roundtrip(self):
        samples = [0, 1, 512, 1023, 65535]
        message = make_data_message(9, 12345, samples, SAMPLE_TYPE_UINT16)
        payload_type, payload = parse_native_message(message)
        self.assertEqual(payload_type, DAQJAM_DATA)
        signal_id, packet_id, restored = parse_data_payload(payload, SAMPLE_TYPE_UINT16)
        self.assertEqual((signal_id, packet_id), (9, 12345))
        self.assertEqual(restored, samples)

    def test_signed_samples_roundtrip(self):
        samples = [-32768, -1, 0, 1, 32767]
        message = make_data_message(1, 1, samples, SAMPLE_TYPE_INT16)
        _, payload = parse_native_message(message)
        _, _, restored = parse_data_payload(payload, SAMPLE_TYPE_INT16)
        self.assertEqual(restored, samples)

    def test_sample_count_mismatch_is_caught(self):
        message = make_data_message(1, 1, [1, 2, 3], SAMPLE_TYPE_UINT16)
        _, payload = parse_native_message(message)
        with self.assertRaises(ValueError):
            parse_data_payload(payload[:-2], SAMPLE_TYPE_UINT16)

    def test_wire_cost_versus_the_tcp_path(self):
        # The point of the compact form: 16 UInt16 samples cost 32 B of data.
        samples = list(range(16))
        compact = make_data_message(1, 1, samples, SAMPLE_TYPE_UINT16)
        framed = encode_frame(compact)
        # 4 native header + 10 compact header + 32 data + 2 CRC = 48 bytes,
        # plus COBS overhead and the delimiter.
        self.assertLessEqual(len(framed), 53)
        # openDAQ's own DataPacketHeader alone is 48 bytes, before any samples.
        from native_wire import make_u16_data_packet

        self.assertEqual(len(make_u16_data_packet(1, 1, samples)), 4 + 48 + 32)


if __name__ == "__main__":
    unittest.main()
