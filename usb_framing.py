#!/usr/bin/env python3
"""
DAQ Jam USB transport for openDAQ Native Streaming (transport revision 2).

The TCP reference path in this repository carries Native Streaming messages
inside RFC6455 WebSocket frames. That is the wrong shape for an Arduino Uno R3
reached over USB CDC serial: the HTTP upgrade, SHA-1 and Base64 cost roughly
1.5 kB of the 32 kB flash and ~300 B of the 2 kB SRAM, and buy nothing on a
point-to-point link that has no origin policy and no proxies.

This module replaces only the transport. A frame is:

    COBS-encoded body containing no 0x00, terminated by one 0x00 delimiter

and the decoded body is:

    [ 4-byte Native Streaming transport header ][ payload ][ CRC-16 ]

The 4-byte header is bit-identical to the TCP path (see native_wire), so the
Native Streaming layer and the server state machine are unchanged. COBS gives
byte stuffing with 0x00 reserved purely as a delimiter, which means a receiver
resynchronises at the next delimiter after any corruption. TCP provided that
property for free; a raw serial link does not.

Three payload types are DAQ Jam extensions. openDAQ's PayloadType enum
currently uses 1..11 of the 4-bit space; these take the top of the range so
upstream additions do not collide (12 is left free):

    13  DAQJAM_DEVICE_INFO    device identity and firmware version (rev 2+)
    14  DAQJAM_DATA           compact data packet
    15  DAQJAM_SIGNAL_CONFIG  binary signal self-description

DAQJAM_DATA exists because the host side of this link is a custom openDAQ
module. That module constructs real DataPacket objects through the openDAQ API,
so it never needs to parse a wire DataPacketHeader. Sending openDAQ's 48-byte
x86-64 DataPacketHeader would spend 48 bytes of header on as little as 32 bytes
of samples, on the scarcest resource in the system. The compact form spends 10.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass

from native_wire import make_native_message, parse_native_message

# --- DAQ Jam payload type extensions -------------------------------------

DAQJAM_DEVICE_INFO = 13
DAQJAM_DATA = 14
DAQJAM_SIGNAL_CONFIG = 15

# Revision 2 added DAQJAM_DEVICE_INFO. Revision 1 devices are still accepted:
# they simply never send it, and the host falls back to identity derived from
# the USB descriptor. Rejecting them outright would turn a cosmetic gap into a
# dead link for no good reason.
TRANSPORT_REVISION = 2
SUPPORTED_REVISIONS = (1, 2)

# openDAQ SampleType enum values (verified against opendaq 3.40.0)
SAMPLE_TYPE_FLOAT32 = 1
SAMPLE_TYPE_FLOAT64 = 2
SAMPLE_TYPE_UINT8 = 3
SAMPLE_TYPE_INT8 = 4
SAMPLE_TYPE_UINT16 = 5
SAMPLE_TYPE_INT16 = 6
SAMPLE_TYPE_UINT32 = 7
SAMPLE_TYPE_INT32 = 8

_SAMPLE_TYPE_WIDTH = {
    SAMPLE_TYPE_FLOAT32: 4,
    SAMPLE_TYPE_FLOAT64: 8,
    SAMPLE_TYPE_UINT8: 1,
    SAMPLE_TYPE_INT8: 1,
    SAMPLE_TYPE_UINT16: 2,
    SAMPLE_TYPE_INT16: 2,
    SAMPLE_TYPE_UINT32: 4,
    SAMPLE_TYPE_INT32: 4,
}

_SAMPLE_TYPE_FORMAT = {
    SAMPLE_TYPE_FLOAT32: "f",
    SAMPLE_TYPE_FLOAT64: "d",
    SAMPLE_TYPE_UINT8: "B",
    SAMPLE_TYPE_INT8: "b",
    SAMPLE_TYPE_UINT16: "H",
    SAMPLE_TYPE_INT16: "h",
    SAMPLE_TYPE_UINT32: "I",
    SAMPLE_TYPE_INT32: "i",
}


def sample_width(sample_type: int) -> int:
    if sample_type not in _SAMPLE_TYPE_WIDTH:
        raise ValueError(f"unsupported sample type {sample_type}")
    return _SAMPLE_TYPE_WIDTH[sample_type]


# Unit codes. Deliberately a tiny enum rather than a UCUM string: the device
# has no room to carry unit text, and the host module owns the mapping.
UNIT_NONE = 0
UNIT_VOLT = 1
UNIT_MILLIVOLT = 2
UNIT_AMPERE = 3
UNIT_MILLIAMPERE = 4
UNIT_COUNTS = 5
UNIT_DEGREE_CELSIUS = 6
UNIT_HERTZ = 7

UNIT_SYMBOLS = {
    UNIT_NONE: "",
    UNIT_VOLT: "V",
    UNIT_MILLIVOLT: "mV",
    UNIT_AMPERE: "A",
    UNIT_MILLIAMPERE: "mA",
    UNIT_COUNTS: "counts",
    UNIT_DEGREE_CELSIUS: "degC",
    UNIT_HERTZ: "Hz",
}

# SignalConfig.flags
CONFIG_FLAG_RAW_COUNTS = 0x01  # samples are unscaled ADC counts

# --- CRC-16/CCITT-FALSE ---------------------------------------------------
# poly 0x1021, init 0xFFFF, no input/output reflection, no final xor.
# Chosen over CRC-32 because the AVR implementation is ~50 bytes of flash and
# the frames are short enough that 16 bits of check is ample.


def crc16(data: bytes, crc: int = 0xFFFF) -> int:
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


# --- COBS ----------------------------------------------------------------


def cobs_encode(data: bytes) -> bytes:
    """Consistent Overhead Byte Stuffing. Output contains no 0x00."""
    out = bytearray()
    code_index = 0
    out.append(0)  # placeholder for the code byte of the first group
    code = 1
    for byte in data:
        if byte != 0:
            out.append(byte)
            code += 1
            if code == 0xFF:
                out[code_index] = code
                code_index = len(out)
                out.append(0)
                code = 1
        else:
            out[code_index] = code
            code_index = len(out)
            out.append(0)
            code = 1
    out[code_index] = code
    return bytes(out)


def cobs_decode(encoded: bytes) -> bytes:
    """Inverse of cobs_encode. Raises ValueError on a malformed frame."""
    out = bytearray()
    index = 0
    length = len(encoded)
    while index < length:
        code = encoded[index]
        if code == 0:
            raise ValueError("0x00 inside a COBS frame body")
        index += 1
        end = index + code - 1
        if end > length:
            raise ValueError("truncated COBS group")
        out.extend(encoded[index:end])
        index = end
        if code != 0xFF and index < length:
            out.append(0)
    return bytes(out)


# --- Frame layer ---------------------------------------------------------

FRAME_DELIMITER = b"\x00"


def encode_frame(native_message: bytes) -> bytes:
    """
    Wrap one complete Native Streaming message for the serial link.

    A delimiter is emitted both before and after the body. The trailing one
    ends this frame; the leading one costs a single byte and bounds the damage
    when a receiver attaches mid-transmission or the line drops bytes. Without
    it, leftover garbage glues itself onto the front of the next frame and takes
    that frame down with it -- so the first *two* frames are lost instead of
    just the partial one.
    """
    body = native_message + struct.pack("<H", crc16(native_message))
    return FRAME_DELIMITER + cobs_encode(body) + FRAME_DELIMITER


def decode_frame(encoded_body: bytes) -> bytes:
    """Unwrap one COBS body (delimiter already stripped) to a native message."""
    body = cobs_decode(encoded_body)
    if len(body) < 6:
        raise ValueError("frame shorter than a 4-byte header plus CRC")
    native_message, crc_bytes = body[:-2], body[-2:]
    expected = struct.unpack("<H", crc_bytes)[0]
    actual = crc16(native_message)
    if actual != expected:
        raise ValueError(
            f"CRC mismatch: frame={expected:#06x} computed={actual:#06x}"
        )
    return native_message


class FrameReader:
    """
    Incremental, resynchronising frame reader.

    feed() accepts arbitrary chunks from a serial port and yields complete
    native messages. Corrupt frames are reported through on_error and skipped;
    the reader is back in sync at the next delimiter, which is the whole reason
    for choosing COBS.
    """

    def __init__(self, on_error=None, max_frame_bytes: int = 4096):
        self._buffer = bytearray()
        self._on_error = on_error
        self._max = max_frame_bytes

    def feed(self, chunk: bytes):
        self._buffer.extend(chunk)
        while True:
            index = self._buffer.find(0x00)
            if index < 0:
                if len(self._buffer) > self._max:
                    # No delimiter within a plausible frame length: drop the
                    # oldest bytes rather than grow without bound.
                    self._report(
                        f"no delimiter within {self._max} bytes, discarding"
                    )
                    del self._buffer[: -self._max]
                return
            encoded = bytes(self._buffer[:index])
            del self._buffer[: index + 1]
            if not encoded:
                continue  # back-to-back delimiters, or leading padding
            try:
                yield decode_frame(encoded)
            except ValueError as exc:
                self._report(str(exc))

    def _report(self, message: str):
        if self._on_error is not None:
            self._on_error(message)


# --- DAQJAM_DEVICE_INFO --------------------------------------------------

_DEVICE_INFO_FIXED = struct.Struct("<BBBBBB")
DEVICE_INFO_FIXED_SIZE = _DEVICE_INFO_FIXED.size  # 6


@dataclass
class DeviceInfo:
    """
    A device's identity, sent once after INIT_REQUEST and before the signal
    configs (transport revision 2 and later).

    The host can already derive a serial number, manufacturer and model from
    the USB descriptor, so this exists for the things the descriptor cannot
    answer: the firmware version, and identity on boards whose USB bridge has
    no unique serial. A CH340 clone typically reports none at all, which makes
    two such boards indistinguishable to the host; a serial the sketch defines
    fixes that.

    Layout:
        u8   protocolVersion
        u8   firmwareMajor
        u8   firmwareMinor
        u8   firmwarePatch
        u8   modelLength
        u8   serialLength
        char[modelLength]   model
        char[serialLength]  serial
    """

    model: str = "Arduino Uno R3"
    serial: str = ""
    firmware_major: int = 1
    firmware_minor: int = 0
    firmware_patch: int = 0
    protocol_version: int = TRANSPORT_REVISION

    @property
    def firmware_version(self) -> str:
        return f"{self.firmware_major}.{self.firmware_minor}.{self.firmware_patch}"

    def to_payload(self) -> bytes:
        model = self.model.encode("utf-8")
        serial = self.serial.encode("utf-8")
        if len(model) > 0xFF:
            raise ValueError("model string too long for a single length byte")
        if len(serial) > 0xFF:
            raise ValueError("serial string too long for a single length byte")
        return (
            _DEVICE_INFO_FIXED.pack(
                self.protocol_version,
                self.firmware_major,
                self.firmware_minor,
                self.firmware_patch,
                len(model),
                len(serial),
            )
            + model
            + serial
        )

    @classmethod
    def from_payload(cls, payload: bytes) -> "DeviceInfo":
        if len(payload) < DEVICE_INFO_FIXED_SIZE:
            raise ValueError("DEVICE_INFO payload shorter than its fixed block")
        (
            version,
            major,
            minor,
            patch,
            model_len,
            serial_len,
        ) = _DEVICE_INFO_FIXED.unpack_from(payload, 0)

        start = DEVICE_INFO_FIXED_SIZE
        if len(payload) < start + model_len + serial_len:
            raise ValueError("DEVICE_INFO payload truncated")
        if version not in SUPPORTED_REVISIONS:
            raise ValueError(f"unsupported transport revision {version}")

        model = payload[start : start + model_len].decode("utf-8")
        serial = payload[
            start + model_len : start + model_len + serial_len
        ].decode("utf-8")
        return cls(
            model=model,
            serial=serial,
            firmware_major=major,
            firmware_minor=minor,
            firmware_patch=patch,
            protocol_version=version,
        )

    def to_message(self) -> bytes:
        return make_native_message(DAQJAM_DEVICE_INFO, self.to_payload())


# --- DAQJAM_SIGNAL_CONFIG ------------------------------------------------

_CONFIG_STRUCT = struct.Struct("<BBBBIIffHH")
CONFIG_SIZE = _CONFIG_STRUCT.size  # 24


@dataclass
class SignalConfig:
    """
    A device's binary self-description, sent once per signal after
    INIT_REQUEST. Replaces the captured signal.json / descriptor_event.json
    blobs of the TCP path, which cost 1-3 kB of flash and were pinned to one
    SDK serializer version.

    The sample rate is a rational (num/den) rather than an integer or a float
    so it maps exactly onto an openDAQ Ratio tick resolution. Uno timer rates
    are usually not integers: a 16 MHz clock with a /1024 prescaler gives
    15625/1 Hz, but a free-running ADC gives 16000000/(128*13) = 125000/13 Hz,
    which only a rational represents without error.
    """

    numeric_id: int
    name: str
    sample_type: int = SAMPLE_TYPE_UINT16
    unit_code: int = UNIT_COUNTS
    flags: int = CONFIG_FLAG_RAW_COUNTS
    sample_rate_num: int = 1000
    sample_rate_den: int = 1
    range_low: float = 0.0
    range_high: float = 1023.0
    samples_per_packet: int = 16
    protocol_version: int = TRANSPORT_REVISION

    @property
    def sample_rate_hz(self) -> float:
        return self.sample_rate_num / self.sample_rate_den

    @property
    def bytes_per_sample(self) -> int:
        return sample_width(self.sample_type)

    def to_payload(self) -> bytes:
        name = self.name.encode("utf-8")
        if len(name) > 0xFF:
            raise ValueError("signal name too long for a single length byte")
        if self.sample_rate_den == 0:
            raise ValueError("sample_rate_den must be non-zero")
        return (
            struct.pack("<IB", self.numeric_id, len(name))
            + name
            + _CONFIG_STRUCT.pack(
                self.protocol_version,
                self.sample_type,
                self.unit_code,
                self.flags,
                self.sample_rate_num,
                self.sample_rate_den,
                self.range_low,
                self.range_high,
                self.samples_per_packet,
                0,
            )
        )

    @classmethod
    def from_payload(cls, payload: bytes) -> "SignalConfig":
        if len(payload) < 5:
            raise ValueError("SIGNAL_CONFIG payload too short")
        numeric_id, name_len = struct.unpack_from("<IB", payload, 0)
        start = 5
        if len(payload) < start + name_len + CONFIG_SIZE:
            raise ValueError("SIGNAL_CONFIG payload truncated")
        name = payload[start : start + name_len].decode("utf-8")
        fields = _CONFIG_STRUCT.unpack_from(payload, start + name_len)
        (
            version,
            sample_type,
            unit_code,
            flags,
            rate_num,
            rate_den,
            range_low,
            range_high,
            samples_per_packet,
            _reserved,
        ) = fields
        if rate_den == 0:
            raise ValueError("SIGNAL_CONFIG sample_rate_den is zero")
        if version not in SUPPORTED_REVISIONS:
            raise ValueError(f"unsupported transport revision {version}")
        sample_width(sample_type)  # rejects unsupported types early
        return cls(
            numeric_id=numeric_id,
            name=name,
            sample_type=sample_type,
            unit_code=unit_code,
            flags=flags,
            sample_rate_num=rate_num,
            sample_rate_den=rate_den,
            range_low=range_low,
            range_high=range_high,
            samples_per_packet=samples_per_packet,
            protocol_version=version,
        )

    def to_message(self) -> bytes:
        return make_native_message(DAQJAM_SIGNAL_CONFIG, self.to_payload())


# --- DAQJAM_DATA ---------------------------------------------------------

_DATA_HEADER = struct.Struct("<IIH")
DATA_HEADER_SIZE = _DATA_HEADER.size  # 10


def make_data_message(
    signal_numeric_id: int, packet_id: int, samples, sample_type: int
) -> bytes:
    """Compact data packet: 10 bytes of header instead of openDAQ's 48."""
    fmt = _SAMPLE_TYPE_FORMAT[sample_type]
    raw = struct.pack("<" + fmt * len(samples), *samples)
    payload = (
        _DATA_HEADER.pack(signal_numeric_id, packet_id & 0xFFFFFFFF, len(samples))
        + raw
    )
    return make_native_message(DAQJAM_DATA, payload)


def parse_data_payload(payload: bytes, sample_type: int):
    """Returns (signal_id, packet_id, samples)."""
    if len(payload) < DATA_HEADER_SIZE:
        raise ValueError("DAQJAM_DATA payload shorter than its 10-byte header")
    signal_id, packet_id, count = _DATA_HEADER.unpack_from(payload, 0)
    width = sample_width(sample_type)
    raw = payload[DATA_HEADER_SIZE:]
    if len(raw) != count * width:
        raise ValueError(
            f"DAQJAM_DATA sample block mismatch: header says {count} samples "
            f"({count * width} B), got {len(raw)} B"
        )
    fmt = _SAMPLE_TYPE_FORMAT[sample_type]
    samples = list(struct.unpack("<" + fmt * count, raw))
    return signal_id, packet_id, samples


def describe_message(native_message: bytes) -> str:
    """Human-readable one-liner, for tracing a live link."""
    payload_type, payload = parse_native_message(native_message)
    names = {
        1: "STREAMING_PACKET",
        2: "SIGNAL_AVAILABLE",
        4: "SUBSCRIBE_COMMAND",
        5: "UNSUBSCRIBE_COMMAND",
        6: "INIT_DONE",
        7: "SUBSCRIBE_ACK",
        8: "UNSUBSCRIBE_ACK",
        11: "INIT_REQUEST",
        DAQJAM_DEVICE_INFO: "DAQJAM_DEVICE_INFO",
        DAQJAM_DATA: "DAQJAM_DATA",
        DAQJAM_SIGNAL_CONFIG: "DAQJAM_SIGNAL_CONFIG",
    }
    return f"{names.get(payload_type, f'type{payload_type}')}({len(payload)} B)"
