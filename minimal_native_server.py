#!/usr/bin/env python3
"""
Minimal openDAQ Native Streaming reference server.

Purpose:
- one WebSocket client
- one pre-serialized openDAQ signal
- one descriptor event
- one UInt16 synthetic signal
- no Native Configuration
- no discovery
- no TLS/authentication

The protocol logic is intentionally simple so it can later be ported to an
Arduino/W5500 implementation.

Before running this server, create metadata with:
    python3 capture_native_metadata.py HOST --signal-id '<signal-global-id>'
"""

from __future__ import annotations

import argparse
import json
import select
import socket
import time
from pathlib import Path

from native_wire import (
    TRANSPORT_LAYER_PROPERTIES,
    INIT_REQUEST,
    SUBSCRIBE_COMMAND,
    UNSUBSCRIBE_COMMAND,
    STREAMING_PACKET,
    make_native_message,
    parse_native_message,
    make_signal_available,
    make_subscription_ack,
    parse_subscription_command,
    make_event_packet,
    make_u16_data_packet,
    websocket_server_handshake,
    recv_ws_frame,
    send_ws_frame,
)


def load_metadata(directory: Path):
    info_path = directory / "metadata.json"
    signal_path = directory / "signal.json"
    event_path = directory / "descriptor_event.json"

    for path in (info_path, signal_path, event_path):
        if not path.exists():
            raise FileNotFoundError(
                f"Missing {path}. Run capture_native_metadata.py first."
            )

    info = json.loads(info_path.read_text(encoding="utf-8"))
    return {
        "numeric_id": int(info["signal_numeric_id"]),
        "string_id": str(info["signal_string_id"]),
        "signal_json": signal_path.read_bytes(),
        "descriptor_event_json": event_path.read_bytes(),
    }


def send_native(sock: socket.socket, message: bytes) -> None:
    # libNativeStreaming's AsyncWriter writes each scheduled Native message as
    # one binary WebSocket message.
    send_ws_frame(sock, message, opcode=0x2, mask=False)


def serve_client(
    client: socket.socket,
    peer,
    metadata,
    sample_rate: float,
    samples_per_packet: int,
):
    print(f"[+] TCP client: {peer}")
    websocket_server_handshake(client)
    print("[+] WebSocket upgrade complete")

    numeric_id = metadata["numeric_id"]
    string_id = metadata["string_id"]

    subscribed = False
    packet_id = 1
    sample_value = 0

    packet_period = samples_per_packet / sample_rate
    next_packet_at = time.monotonic() + packet_period
    next_heartbeat_at = time.monotonic() + 1.0

    while True:
        now = time.monotonic()

        timeout = 0.25
        if subscribed:
            timeout = min(timeout, max(0.0, next_packet_at - now))
        timeout = min(timeout, max(0.0, next_heartbeat_at - now))

        readable, _, _ = select.select([client], [], [], timeout)

        if readable:
            opcode, ws_payload = recv_ws_frame(client)

            if opcode == 0x8:  # Close
                send_ws_frame(client, ws_payload, opcode=0x8, mask=False)
                print("[-] WebSocket close")
                return

            if opcode == 0x9:  # Ping
                send_ws_frame(client, ws_payload, opcode=0xA, mask=False)
                continue

            if opcode == 0xA:  # Pong
                continue

            if opcode != 0x2:
                print(f"[!] Ignoring WebSocket opcode {opcode}")
                continue

            payload_type, payload = parse_native_message(ws_payload)
            print(f"[<-] Native type={payload_type} size={len(payload)}")

            if payload_type == TRANSPORT_LAYER_PROPERTIES:
                # For the embedded prototype we deliberately do not deserialize
                # the openDAQ PropertyObject JSON.
                print("[i] Transport properties received and ignored")

            elif payload_type == INIT_REQUEST:
                send_native(
                    client,
                    make_signal_available(
                        numeric_id,
                        string_id,
                        metadata["signal_json"],
                    ),
                )
                print(f"[->] SIGNAL_AVAILABLE {numeric_id} {string_id}")

                send_native(client, make_native_message(6))
                print("[->] INIT_DONE")

            elif payload_type == SUBSCRIBE_COMMAND:
                req_numeric, req_string = parse_subscription_command(payload)
                print(f"[i] Subscribe request: {req_numeric} {req_string}")

                if req_numeric == numeric_id and req_string == string_id:
                    # Initial descriptor event first, then ACK. The official
                    # server can queue the initial event during subscription.
                    send_native(
                        client,
                        make_event_packet(
                            numeric_id,
                            metadata["descriptor_event_json"],
                        ),
                    )
                    print("[->] DATA_DESCRIPTOR_CHANGED event")

                    send_native(
                        client,
                        make_subscription_ack(numeric_id, subscribed=True),
                    )
                    print("[->] SUBSCRIBE_ACK")

                    subscribed = True
                    next_packet_at = time.monotonic() + packet_period
                else:
                    print("[!] Subscribe request does not match our signal")

            elif payload_type == UNSUBSCRIBE_COMMAND:
                req_numeric, req_string = parse_subscription_command(payload)
                if req_numeric == numeric_id and req_string == string_id:
                    subscribed = False
                    send_native(
                        client,
                        make_subscription_ack(numeric_id, subscribed=False),
                    )
                    print("[->] UNSUBSCRIBE_ACK")

            elif payload_type == STREAMING_PACKET:
                # This minimal source server does not accept client-to-device
                # streaming packets.
                print("[i] Incoming STREAMING_PACKET ignored")

            else:
                print(f"[!] Unsupported Native payload type {payload_type}")

        now = time.monotonic()

        if now >= next_heartbeat_at:
            # libNativeStreaming sends an unsolicited WebSocket PONG periodically.
            send_ws_frame(
                client,
                b"ping from server",
                opcode=0xA,
                mask=False,
            )
            next_heartbeat_at = now + 1.0

        if subscribed and now >= next_packet_at:
            samples = []
            for _ in range(samples_per_packet):
                samples.append(sample_value & 0xFFFF)
                sample_value = (sample_value + 1) & 0x03FF  # 10-bit-like ramp

            send_native(
                client,
                make_u16_data_packet(
                    numeric_id,
                    packet_id,
                    samples,
                ),
            )
            print(
                f"[->] DATA packet id={packet_id} "
                f"samples={len(samples)} first={samples[0]}"
            )
            packet_id += 1

            # Avoid drift if processing occasionally takes longer than one period.
            next_packet_at += packet_period
            if next_packet_at < now - packet_period:
                next_packet_at = now + packet_period


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--host",
        default="0.0.0.0",
        help="listen address (default: 0.0.0.0)",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=7420,
        help="listen port (default: 7420)",
    )
    parser.add_argument(
        "--metadata-dir",
        type=Path,
        default=Path("metadata"),
        help="directory containing metadata.json, signal.json and descriptor_event.json",
    )
    parser.add_argument(
        "--sample-rate",
        type=float,
        default=100.0,
        help="synthetic sample rate in samples/s (default: 100)",
    )
    parser.add_argument(
        "--samples-per-packet",
        type=int,
        default=16,
        help="UInt16 samples per DataPacket (default: 16)",
    )
    args = parser.parse_args()

    if args.sample_rate <= 0:
        raise SystemExit("--sample-rate must be > 0")
    if args.samples_per_packet <= 0:
        raise SystemExit("--samples-per-packet must be > 0")

    metadata = load_metadata(args.metadata_dir)

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as server:
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind((args.host, args.port))
        server.listen(1)

        print(f"[+] Listening on {args.host}:{args.port}")
        print(
            f"[+] Signal: {metadata['numeric_id']} "
            f"{metadata['string_id']}"
        )

        while True:
            client, peer = server.accept()
            with client:
                try:
                    client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    serve_client(
                        client,
                        peer,
                        metadata,
                        args.sample_rate,
                        args.samples_per_packet,
                    )
                except (ConnectionError, BrokenPipeError, OSError, ValueError) as exc:
                    print(f"[-] Client disconnected/error: {exc}")


if __name__ == "__main__":
    main()
