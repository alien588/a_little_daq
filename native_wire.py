#!/usr/bin/env python3
"""
Small helpers for the legacy openDAQ Native Streaming wire protocol.

This module intentionally uses only the Python standard library so the logic
can later be translated to an embedded TCP/WebSocket implementation.
"""

from __future__ import annotations

import base64
import hashlib
import os
import socket
import struct
from typing import Tuple

# Native Streaming payload types
STREAMING_PACKET = 1
SIGNAL_AVAILABLE = 2
SIGNAL_UNAVAILABLE = 3
SUBSCRIBE_COMMAND = 4
UNSUBSCRIBE_COMMAND = 5
INIT_DONE = 6
SUBSCRIBE_ACK = 7
UNSUBSCRIBE_ACK = 8
CONFIGURATION_PACKET = 9
TRANSPORT_LAYER_PROPERTIES = 10
INIT_REQUEST = 11

# Packet Streaming packet types
PACKET_EVENT = 0
PACKET_DATA = 1
PACKET_RELEASE = 2
PACKET_ALREADY_SENT = 3

PACKET_FLAG_CAN_RELEASE = 0x01

_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def recv_exact(sock: socket.socket, count: int) -> bytes:
    data = bytearray()
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise ConnectionError("peer closed the connection")
        data.extend(chunk)
    return bytes(data)


def recv_http_headers(sock: socket.socket, max_bytes: int = 16384) -> bytes:
    data = bytearray()
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(1024)
        if not chunk:
            raise ConnectionError("peer closed during HTTP handshake")
        data.extend(chunk)
        if len(data) > max_bytes:
            raise ValueError("HTTP header too large")
    header, _, _ = data.partition(b"\r\n\r\n")
    return bytes(header) + b"\r\n\r\n"


def _parse_http_headers(raw: bytes) -> Tuple[str, dict[str, str]]:
    text = raw.decode("latin-1")
    lines = text.split("\r\n")
    first = lines[0]
    headers: dict[str, str] = {}
    for line in lines[1:]:
        if not line:
            continue
        if ":" not in line:
            continue
        key, value = line.split(":", 1)
        headers[key.strip().lower()] = value.strip()
    return first, headers


def websocket_server_handshake(sock: socket.socket) -> None:
    raw = recv_http_headers(sock)
    request_line, headers = _parse_http_headers(raw)

    if not request_line.startswith("GET "):
        raise ValueError(f"expected WebSocket GET, got: {request_line}")
    if headers.get("upgrade", "").lower() != "websocket":
        raise ValueError("missing Upgrade: websocket")
    key = headers.get("sec-websocket-key")
    if not key:
        raise ValueError("missing Sec-WebSocket-Key")

    accept = base64.b64encode(
        hashlib.sha1((key + _WS_GUID).encode("ascii")).digest()
    ).decode("ascii")

    response = (
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Accept: {accept}\r\n"
        "\r\n"
    )
    sock.sendall(response.encode("ascii"))


def websocket_client_handshake(
    sock: socket.socket, host: str, port: int, path: str = "/"
) -> None:
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    request = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n"
    )
    sock.sendall(request.encode("ascii"))
    raw = recv_http_headers(sock)
    status_line, headers = _parse_http_headers(raw)

    if " 101 " not in status_line:
        raise ValueError(f"WebSocket upgrade failed: {status_line}")

    expected = base64.b64encode(
        hashlib.sha1((key + _WS_GUID).encode("ascii")).digest()
    ).decode("ascii")
    actual = headers.get("sec-websocket-accept")
    if actual != expected:
        raise ValueError("invalid Sec-WebSocket-Accept")


def send_ws_frame(
    sock: socket.socket,
    payload: bytes = b"",
    *,
    opcode: int = 0x2,
    mask: bool = False,
) -> None:
    """Send one unfragmented RFC6455 frame."""
    first = 0x80 | (opcode & 0x0F)  # FIN=1
    length = len(payload)

    frame = bytearray([first])
    mask_bit = 0x80 if mask else 0

    if length <= 125:
        frame.append(mask_bit | length)
    elif length <= 0xFFFF:
        frame.append(mask_bit | 126)
        frame.extend(struct.pack(">H", length))
    else:
        frame.append(mask_bit | 127)
        frame.extend(struct.pack(">Q", length))

    if mask:
        key = os.urandom(4)
        frame.extend(key)
        frame.extend(bytes(b ^ key[i & 3] for i, b in enumerate(payload)))
    else:
        frame.extend(payload)

    sock.sendall(frame)


def recv_ws_frame(sock: socket.socket) -> tuple[int, bytes]:
    """Receive one unfragmented RFC6455 frame."""
    first, second = recv_exact(sock, 2)
    fin = bool(first & 0x80)
    opcode = first & 0x0F
    masked = bool(second & 0x80)
    length = second & 0x7F

    if not fin:
        raise NotImplementedError("fragmented WebSocket messages are not supported")

    if length == 126:
        length = struct.unpack(">H", recv_exact(sock, 2))[0]
    elif length == 127:
        length = struct.unpack(">Q", recv_exact(sock, 8))[0]

    mask_key = recv_exact(sock, 4) if masked else None
    payload = recv_exact(sock, length)

    if mask_key is not None:
        payload = bytes(b ^ mask_key[i & 3] for i, b in enumerate(payload))

    return opcode, payload


def make_native_message(payload_type: int, payload: bytes = b"") -> bytes:
    if not (0 <= payload_type <= 0xF):
        raise ValueError("payload type must fit in 4 bits")
    if len(payload) > 0x0FFFFFFF:
        raise ValueError("Native Streaming payload too large")

    # Current openDAQ code writes PackedHeaderType directly. On the usual
    # desktop target this is little-endian, which is what this reference emits.
    packed = (payload_type << 28) | len(payload)
    return struct.pack("<I", packed) + payload


def parse_native_message(message: bytes) -> tuple[int, bytes]:
    if len(message) < 4:
        raise ValueError("Native Streaming message shorter than 4-byte header")
    packed = struct.unpack_from("<I", message, 0)[0]
    payload_type = (packed >> 28) & 0xF
    payload_size = packed & 0x0FFFFFFF
    payload = message[4:]
    if len(payload) != payload_size:
        raise ValueError(
            f"Native payload length mismatch: header={payload_size}, actual={len(payload)}"
        )
    return payload_type, payload


def make_signal_available(
    numeric_id: int, string_id: str, serialized_signal: bytes
) -> bytes:
    signal_id = string_id.encode("utf-8")
    if len(signal_id) > 0xFFFF:
        raise ValueError("signal string ID too long")
    payload = (
        struct.pack("<IH", numeric_id, len(signal_id))
        + signal_id
        + serialized_signal
    )
    return make_native_message(SIGNAL_AVAILABLE, payload)


def parse_signal_available(payload: bytes) -> tuple[int, str, bytes]:
    if len(payload) < 6:
        raise ValueError("SIGNAL_AVAILABLE payload too short")
    numeric_id, id_len = struct.unpack_from("<IH", payload, 0)
    if len(payload) < 6 + id_len:
        raise ValueError("truncated SIGNAL_AVAILABLE string ID")
    string_id = payload[6 : 6 + id_len].decode("utf-8")
    signal_json = payload[6 + id_len :]
    return numeric_id, string_id, signal_json


def make_subscription_ack(numeric_id: int, subscribed: bool) -> bytes:
    kind = SUBSCRIBE_ACK if subscribed else UNSUBSCRIBE_ACK
    return make_native_message(kind, struct.pack("<I", numeric_id))


def parse_subscription_command(payload: bytes) -> tuple[int, str]:
    if len(payload) < 4:
        raise ValueError("subscription payload too short")
    numeric_id = struct.unpack_from("<I", payload, 0)[0]
    string_id = payload[4:].decode("utf-8")
    return numeric_id, string_id


def make_event_packet(
    signal_numeric_id: int, serialized_event_json: bytes
) -> bytes:
    # GenericPacketHeader is 12 bytes:
    # size, type, version, flags, signalId, payloadSize
    event_payload = serialized_event_json
    if not event_payload.endswith(b"\x00"):
        event_payload += b"\x00"

    generic = struct.pack(
        "<BBBBII",
        12,                    # sizeof(GenericPacketHeader) on desktop
        PACKET_EVENT,
        0,                     # version
        0,                     # flags
        signal_numeric_id,
        len(event_payload),
    )
    return make_native_message(STREAMING_PACKET, generic + event_payload)


def make_u16_data_packet(
    signal_numeric_id: int,
    packet_id: int,
    samples: list[int],
) -> bytes:
    raw = struct.pack("<" + "H" * len(samples), *samples)

    # x86-64 layout of openDAQ DataPacketHeader:
    # GenericPacketHeader (12)
    # ABI padding          (4)
    # packetId             (8)
    # domainPacketId       (8)
    # sampleCount          (8)
    # offset union         (8)
    # Total                48
    generic = struct.pack(
        "<BBBBII",
        48,
        PACKET_DATA,
        0,
        PACKET_FLAG_CAN_RELEASE,
        signal_numeric_id,
        len(raw),
    )

    header = (
        generic
        + b"\x00" * 4
        + struct.pack(
            "<qqqq",
            packet_id,
            -1,             # no domain packet
            len(samples),
            0,              # ignored because offset-type flag is NONE
        )
    )
    assert len(header) == 48
    return make_native_message(STREAMING_PACKET, header + raw)


def parse_packet_streaming_packet(payload: bytes):
    if len(payload) < 12:
        raise ValueError("Packet Streaming payload shorter than generic header")
    header_size, packet_type, version, flags, signal_id, payload_size = struct.unpack_from(
        "<BBBBII", payload, 0
    )
    if header_size < 12 or len(payload) < header_size + payload_size:
        raise ValueError("truncated Packet Streaming packet")
    packet_payload = payload[header_size : header_size + payload_size]
    return {
        "header_size": header_size,
        "packet_type": packet_type,
        "version": version,
        "flags": flags,
        "signal_id": signal_id,
        "payload_size": payload_size,
        "payload": packet_payload,
    }
