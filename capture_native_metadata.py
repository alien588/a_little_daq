#!/usr/bin/env python3
"""
Capture one signal's canonical Native Streaming metadata from an existing
openDAQ Native Streaming server.

The output is:
    metadata/metadata.json
    metadata/signal.json
    metadata/descriptor_event.json

No openDAQ Python package is required.
"""

from __future__ import annotations

import argparse
import json
import socket
from pathlib import Path

from native_wire import (
    SIGNAL_AVAILABLE,
    INIT_DONE,
    SUBSCRIBE_ACK,
    STREAMING_PACKET,
    INIT_REQUEST,
    SUBSCRIBE_COMMAND,
    PACKET_EVENT,
    make_native_message,
    parse_native_message,
    parse_signal_available,
    parse_packet_streaming_packet,
    websocket_client_handshake,
    recv_ws_frame,
    send_ws_frame,
)


def send_native_client(sock: socket.socket, message: bytes):
    # A WebSocket client MUST mask frames.
    send_ws_frame(sock, message, opcode=0x2, mask=True)


def recv_next_native(sock: socket.socket):
    while True:
        opcode, payload = recv_ws_frame(sock)

        if opcode == 0x9:  # Ping
            send_ws_frame(sock, payload, opcode=0xA, mask=True)
            continue
        if opcode == 0xA:  # Pong
            continue
        if opcode == 0x8:
            raise ConnectionError("server closed WebSocket")
        if opcode != 0x2:
            continue

        return parse_native_message(payload)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("host", help="reference openDAQ Native Streaming server")
    parser.add_argument("--port", type=int, default=7420)
    parser.add_argument("--path", default="/")
    parser.add_argument(
        "--signal-id",
        default=None,
        help="exact signal global ID; default: first available signal",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=Path("metadata"),
        help="output directory (default: metadata)",
    )
    args = parser.parse_args()

    available = []

    with socket.create_connection((args.host, args.port), timeout=5.0) as sock:
        sock.settimeout(10.0)
        websocket_client_handshake(sock, args.host, args.port, args.path)
        print("[+] WebSocket connected")

        # The current server accepts INIT_REQUEST independently of whether a
        # TRANSPORT_LAYER_PROPERTIES message was sent first.
        send_native_client(sock, make_native_message(INIT_REQUEST))
        print("[->] INIT_REQUEST")

        while True:
            payload_type, payload = recv_next_native(sock)

            if payload_type == SIGNAL_AVAILABLE:
                numeric_id, string_id, signal_json = parse_signal_available(payload)
                available.append((numeric_id, string_id, signal_json))
                print(f"[<-] SIGNAL_AVAILABLE {numeric_id} {string_id}")

            elif payload_type == INIT_DONE:
                print("[<-] INIT_DONE")
                break

        if not available:
            raise SystemExit("Reference server announced no signals")

        if args.signal_id is None:
            selected = available[0]
        else:
            matches = [item for item in available if item[1] == args.signal_id]
            if not matches:
                print("Available signal IDs:")
                for _, string_id, _ in available:
                    print(f"  {string_id}")
                raise SystemExit(f"signal not found: {args.signal_id}")
            selected = matches[0]

        numeric_id, string_id, signal_json = selected
        print(f"[+] Selected: {numeric_id} {string_id}")

        subscribe_payload = (
            numeric_id.to_bytes(4, "little")
            + string_id.encode("utf-8")
        )
        send_native_client(
            sock,
            make_native_message(SUBSCRIBE_COMMAND, subscribe_payload),
        )
        print("[->] SUBSCRIBE")

        descriptor_event_json = None
        got_ack = False

        while descriptor_event_json is None or not got_ack:
            payload_type, payload = recv_next_native(sock)

            if payload_type == SUBSCRIBE_ACK:
                ack_id = int.from_bytes(payload[:4], "little")
                if ack_id == numeric_id:
                    got_ack = True
                    print("[<-] SUBSCRIBE_ACK")

            elif payload_type == STREAMING_PACKET:
                packet = parse_packet_streaming_packet(payload)
                if (
                    packet["packet_type"] == PACKET_EVENT
                    and packet["signal_id"] == numeric_id
                ):
                    event_payload = packet["payload"]
                    if event_payload.endswith(b"\x00"):
                        event_payload = event_payload[:-1]
                    descriptor_event_json = event_payload
                    print("[<-] Initial EVENT packet captured")

        args.output.mkdir(parents=True, exist_ok=True)
        (args.output / "signal.json").write_bytes(signal_json)
        (args.output / "descriptor_event.json").write_bytes(
            descriptor_event_json
        )
        (args.output / "metadata.json").write_text(
            json.dumps(
                {
                    "signal_numeric_id": numeric_id,
                    "signal_string_id": string_id,
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )

        print(f"[+] Metadata written to {args.output}")


if __name__ == "__main__":
    main()
