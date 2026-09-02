#!/usr/bin/env python3
"""
DAQ Jam USB traffic sniffer.

Sits between the Arduino and the openDAQ host, relays every byte in both
directions, and writes a decoded, timestamped, directional capture -- the
serial-link equivalent of watching a Wireshark trace.

WHAT THIS IS NOT
----------------
It is not a USB *bus* sniffer. Capturing SETUP/IN/OUT tokens, descriptors and
endpoint traffic requires a kernel driver -- that is what USBPcap provides for
Wireshark -- and no pure-Python program can tap the bus.

What it does capture is the entire USB *payload*: on this link the CDC serial
stream carries nothing but the DAQ Jam protocol, so every application-level
byte the Arduino and the host exchange appears here, decoded. The only thing
missing is USB's own framing, which for debugging this project tells you
nothing you cannot get from the device manager.

WHY A PROXY
-----------
A serial port is exclusive: exactly one process may hold COM6. So a sniffer
cannot quietly watch a port the host has already opened. Instead the sniffer
holds the real port and offers the host a different endpoint to connect to:

  proxy mode (default, no drivers needed)
      sniffer  ->  COM6 (the Arduino)
      sniffer  <-  tcp://127.0.0.1:9001  <-  the openDAQ host
      The host connects with  daqjam://tcp:127.0.0.1:9001

  pair mode (needs a virtual COM pair such as com0com)
      sniffer  ->  COM6 (the Arduino)
      sniffer  <-  COM20, the host opens COM21
      The host connects with  daqjam://COM21

  passive mode (no host at all)
      sniffer  ->  COM6, listening only, sending nothing.
      The device only speaks after an INIT_REQUEST, so this shows traffic only
      from a device left streaming by an earlier session. Useful for exactly
      that: seeing what a device is still emitting after a host went away.

USAGE
-----
Start the sniffer first, then add the device in the GUI as usual: while the
sniffer runs it announces a session, and the module redirects the discovered
entry through the proxy, so nothing needs typing.

    python USB_sniffer/usb_sniffer.py --device COM6
    # then in the GUI, add:  Arduino Uno (COM6) [via USB sniffer]
    # or connect explicitly to:  daqjam://tcp:127.0.0.1:9001

The capture ends with the session: when the host closes the connection -- you
remove the device in the GUI, or the GUI exits -- the sniffer stops, releases
the port and closes its files. Pass --stay to keep it up and capture several
sessions into one file.

    python USB_sniffer/usb_sniffer.py --device COM6 --pair COM20
    # then in the GUI:  daqjam://COM21

    python USB_sniffer/usb_sniffer.py --device COM6 --passive

Stop with Ctrl+C; a summary is printed and the capture files are closed.

Standard library only. Protocol decoding is imported from usb_framing.py in
the repository root rather than reimplemented, so the sniffer can never
disagree with the host and the firmware about what a frame means.
"""

from __future__ import annotations

import argparse
import os
import selectors
import socket
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

# Reuse the project's own protocol implementation and serial helper. Importing
# them keeps one source of truth: a sniffer with its own copy of the decoder
# would eventually disagree with the code it is meant to be observing.
from usb_framing import (  # noqa: E402
    DAQJAM_DATA,
    DAQJAM_DEVICE_INFO,
    DAQJAM_SIGNAL_CONFIG,
    UNIT_SYMBOLS,
    DeviceInfo,
    FrameReader,
    SignalConfig,
    parse_data_payload,
    parse_native_message,
)
from fake_uno import make_serial_channel  # noqa: E402

HOST_TO_DEVICE = ">>"
DEVICE_TO_HOST = "<<"

PAYLOAD_NAMES = {
    1: "STREAMING_PACKET",
    2: "SIGNAL_AVAILABLE",
    3: "SIGNAL_UNAVAILABLE",
    4: "SUBSCRIBE_COMMAND",
    5: "UNSUBSCRIBE_COMMAND",
    6: "INIT_DONE",
    7: "SUBSCRIBE_ACK",
    8: "UNSUBSCRIBE_ACK",
    9: "CONFIGURATION_PACKET",
    10: "TRANSPORT_LAYER_PROPERTIES",
    11: "INIT_REQUEST",
    DAQJAM_DEVICE_INFO: "DAQJAM_DEVICE_INFO",
    DAQJAM_DATA: "DAQJAM_DATA",
    DAQJAM_SIGNAL_CONFIG: "DAQJAM_SIGNAL_CONFIG",
}

SAMPLE_TYPE_NAMES = {
    1: "Float32", 2: "Float64", 3: "UInt8", 4: "Int8",
    5: "UInt16", 6: "Int16", 7: "UInt32", 8: "Int32",
}


class Capture:
    """
    The output side: a human-readable trace plus one raw file per direction.

    The raw files are byte-exact, so a device-to-host capture can be replayed
    later through dump_inspect.py. That matters more than it sounds: a decoded
    text log is a view, and if the decoder itself is what you are debugging you
    need the original bytes.
    """

    def __init__(self, out_dir: Path, stem: str, quiet: bool):
        out_dir.mkdir(parents=True, exist_ok=True)
        self.trace_path = out_dir / f"{stem}.txt"
        self.d2h_path = out_dir / f"{stem}_device_to_host.bin"
        self.h2d_path = out_dir / f"{stem}_host_to_device.bin"

        self.trace = self.trace_path.open("w", encoding="utf-8")
        self.d2h = self.d2h_path.open("wb")
        self.h2d = self.h2d_path.open("wb")
        self.quiet = quiet

        self.started = time.monotonic()
        self.bytes = {HOST_TO_DEVICE: 0, DEVICE_TO_HOST: 0}
        self.frames = {HOST_TO_DEVICE: 0, DEVICE_TO_HOST: 0}
        self.errors = {HOST_TO_DEVICE: 0, DEVICE_TO_HOST: 0}
        self.messages: dict[tuple[str, int], int] = {}
        self.last_flush = 0.0

    # --- writing ---

    def header(self, lines: list[str]) -> None:
        for line in lines:
            self.trace.write(f"# {line}\n")
            if not self.quiet:
                print(f"# {line}")
        self.trace.write("#\n")

    def elapsed(self) -> float:
        return time.monotonic() - self.started

    def banner(self, endpoint: str, device_port: str, announced: bool, stay: bool) -> None:
        """
        Say what to connect to.

        When the session was announced, the module redirects the *discovered*
        entry through this sniffer, so the normal Add Device flow just works and
        there is nothing to type. When announcing failed, the discovered entry
        still points at the port this process is holding, and connecting to it
        cannot work -- so say which situation you are in rather than printing
        advice that may be wrong.
        """
        if announced:
            lines = [
                "",
                "=" * 68,
                f"  Holding {device_port}.  Session announced to openDAQ.",
                "",
                f"  In the GUI, just add the discovered device as usual:",
                f'      "... ({device_port}) [via USB sniffer]"',
                "  It is redirected through this sniffer automatically, and its",
                "  traffic is captured on the way past.",
                "",
                f"  Adding {device_port} by hand works too -- same redirect.",
                f"  Or connect explicitly to:  {endpoint}",
                "",
                ("  Capturing until you stop it (--stay)." if stay else
                 "  Stops on its own when the host closes the connection."),
                "=" * 68,
                "",
            ]
        else:
            lines = [
                "",
                "=" * 68,
                "  CONNECT THE openDAQ HOST TO:",
                f"      {endpoint}",
                "",
                "  The session could NOT be announced, so the discovered entry",
                f"  for {device_port} will not redirect. Adding it will fail with",
                '  "Access is denied": this sniffer holds the port and a serial',
                "  port is exclusive.",
                "=" * 68,
                "",
            ]
        # Printed even with --quiet: it is the one thing that must be read, and
        # suppressing it is how people end up stuck on "Access is denied".
        for line in lines:
            self.trace.write(line + "\n")
            print(line)

    def note(self, text: str) -> None:
        line = f"[{self.elapsed():9.3f}    ] {text}"
        self.trace.write(line + "\n")
        if not self.quiet:
            print(line)

    def raw(self, direction: str, data: bytes) -> None:
        """Record bytes exactly as they crossed the link."""
        (self.h2d if direction == HOST_TO_DEVICE else self.d2h).write(data)
        self.bytes[direction] += len(data)

        now = time.monotonic()
        if now - self.last_flush > 0.5:
            self.flush()
            self.last_flush = now

    def message(self, direction: str, payload_type: int, body: list[str]) -> None:
        name = PAYLOAD_NAMES.get(payload_type, f"UNKNOWN({payload_type})")
        head = f"[{self.elapsed():9.3f} {direction}] {name}"
        self.trace.write(head + "\n")
        for line in body:
            self.trace.write("      " + line + "\n")

        self.frames[direction] += 1
        key = (direction, payload_type)
        self.messages[key] = self.messages.get(key, 0) + 1

        if not self.quiet:
            # Data packets are the bulk of the traffic; printing every one
            # buries the interesting messages, so only every 50th is echoed.
            if payload_type == DAQJAM_DATA and self.messages[key] % 50 != 1:
                return
            print(head)
            for line in body:
                print("      " + line)

    def bad_frame(self, direction: str, reason: str) -> None:
        self.errors[direction] += 1
        line = f"[{self.elapsed():9.3f} {direction}] BAD FRAME: {reason}"
        self.trace.write(line + "\n")
        if not self.quiet:
            print(line)

    def flush(self) -> None:
        self.trace.flush()
        self.d2h.flush()
        self.h2d.flush()

    def close(self) -> None:
        self.summary()
        self.trace.close()
        self.d2h.close()
        self.h2d.close()

    def summary(self) -> None:
        elapsed = self.elapsed()
        lines = [
            "",
            "=== capture summary ===",
            f"  duration            : {elapsed:.2f} s",
            f"  host -> device      : {self.bytes[HOST_TO_DEVICE]} bytes, "
            f"{self.frames[HOST_TO_DEVICE]} frames, {self.errors[HOST_TO_DEVICE]} bad",
            f"  device -> host      : {self.bytes[DEVICE_TO_HOST]} bytes, "
            f"{self.frames[DEVICE_TO_HOST]} frames, {self.errors[DEVICE_TO_HOST]} bad",
        ]
        if elapsed > 0:
            lines.append(
                f"  device throughput   : {self.bytes[DEVICE_TO_HOST] / elapsed:.0f} B/s"
            )
        lines.append("  messages:")
        for (direction, ptype) in sorted(self.messages, key=lambda k: (k[0], k[1])):
            name = PAYLOAD_NAMES.get(ptype, f"UNKNOWN({ptype})")
            lines.append(f"    {direction} {name:26s} {self.messages[(direction, ptype)]}")
        lines += [
            "",
            f"  trace               : {self.trace_path}",
            f"  raw device -> host  : {self.d2h_path}",
            f"  raw host -> device  : {self.h2d_path}",
            "",
            "  Replay the device-to-host capture with:",
            f"    python dump_inspect.py {self.d2h_path}",
        ]
        for line in lines:
            self.trace.write(line + "\n")
            print(line)


class Decoder:
    """One direction's frame decoder, rendering each message into the trace."""

    def __init__(self, capture: Capture, direction: str):
        self.capture = capture
        self.direction = direction
        self.config: SignalConfig | None = None
        self.reader = FrameReader(
            on_error=lambda reason: capture.bad_frame(direction, reason)
        )

    def feed(self, data: bytes) -> None:
        for message in self.reader.feed(data):
            try:
                payload_type, payload = parse_native_message(message)
            except ValueError as exc:
                self.capture.bad_frame(self.direction, str(exc))
                continue
            self.capture.message(self.direction, payload_type, self.render(payload_type, payload))

    def render(self, payload_type: int, payload: bytes) -> list[str]:
        """Break a payload into named fields, the way the module's dump does."""
        if payload_type == DAQJAM_DEVICE_INFO:
            try:
                info = DeviceInfo.from_payload(payload)
            except ValueError as exc:
                return [f"<malformed: {exc}>"]
            serial = info.serial or "(none reported; host uses the USB descriptor)"
            return [
                f"protocolVersion  = {info.protocol_version}",
                f"firmwareVersion  = {info.firmware_version}",
                f'model            = "{info.model}"',
                f"serial           = {serial}",
            ]

        if payload_type == DAQJAM_SIGNAL_CONFIG:
            try:
                self.config = SignalConfig.from_payload(payload)
            except ValueError as exc:
                return [f"<malformed: {exc}>"]
            cfg = self.config
            return [
                f"numericId        = {cfg.numeric_id}",
                f'name             = "{cfg.name}"',
                f"sampleType       = {cfg.sample_type} "
                f"({SAMPLE_TYPE_NAMES.get(cfg.sample_type, 'UNKNOWN')})",
                f"unit             = {UNIT_SYMBOLS.get(cfg.unit_code, '?')}"
                + ("  (raw ADC counts)" if cfg.flags & 1 else ""),
                f"sampleRate       = {cfg.sample_rate_num}/{cfg.sample_rate_den} Hz"
                f"  ({cfg.sample_rate_hz:g} S/s exact)",
                f"range            = {cfg.range_low:g} .. {cfg.range_high:g}",
                f"samplesPerPacket = {cfg.samples_per_packet}",
            ]

        if payload_type == DAQJAM_DATA:
            if self.config is None:
                # Without a config the sample type is unknown. Say so rather
                # than guess: a wrong width would print plausible nonsense.
                return ["<no signal config seen yet: samples not decoded>"]
            try:
                signal_id, packet_id, samples = parse_data_payload(
                    payload, self.config.sample_type
                )
            except ValueError as exc:
                return [f"<malformed: {exc}>"]
            preview = " ".join(str(v) for v in samples[:8])
            more = " ..." if len(samples) > 8 else ""
            return [
                f"signalId={signal_id} packetId={packet_id} sampleCount={len(samples)}",
                f"samples          = {preview}{more}",
            ]

        if payload_type in (4, 5, 7, 8) and len(payload) >= 4:
            return [f"signalId         = {int.from_bytes(payload[:4], 'little')}"]

        if not payload:
            return ["(no payload)"]
        return [f"({len(payload)} undecoded payload bytes)"]


def session_dir() -> Path:
    """
    Where the module looks for a sniffer announcement.

    Per-user and independent of this repository, because a loaded openDAQ
    module has no idea where the repo is. Must stay in step with
    snifferSessionDir() in opendaq_module/src/sniffer_session.cpp.
    """
    if sys.platform == "win32":
        base = os.environ.get("LOCALAPPDATA") or os.environ.get("TEMP") or "."
        return Path(base) / "DAQJam" / "sniffer"
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    if runtime:
        return Path(runtime) / "daqjam" / "sniffer"
    return Path("/tmp/daqjam-sniffer")


def session_path(port: str) -> Path:
    safe = "".join(c if c.isalnum() else "_" for c in port)
    return session_dir() / f"{safe}.session"


class SessionAnnouncement:
    """
    Tells the openDAQ module that this sniffer is holding a port.

    Without it, discovery advertises the port itself and clicking the
    discovered device fails with "Access is denied" -- the port is exclusive
    and this process has it. With it, discovery advertises the proxy endpoint
    instead, so the discovered device connects normally and its traffic is
    captured on the way past.

    key=value rather than JSON because both readers are in this project and a
    hand-rolled parser on the C++ side would be more ways to be wrong than the
    format deserves.
    """

    def __init__(self, port: str, endpoint: str):
        self.path = session_path(port)
        self.port = port
        self.endpoint = endpoint
        self.written = False

    def __enter__(self) -> "SessionAnnouncement":
        try:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            started = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
            self.path.write_text(
                f"port={self.port}\n"
                f"endpoint={self.endpoint}\n"
                f"pid={os.getpid()}\n"
                f"started={started}\n",
                encoding="utf-8",
            )
            self.written = True
        except OSError as exc:
            # Not fatal: the sniffer still works, the discovered entry just
            # will not redirect. Say so rather than failing silently.
            print(f"! could not announce the session ({exc}); the GUI's discovered "
                  f"entry for {self.port} will not redirect through this sniffer")
        return self

    def __exit__(self, *_) -> None:
        # Best effort. A file left behind by a killed process is why the module
        # proves liveness by connecting to the endpoint rather than trusting
        # the file.
        if self.written:
            try:
                self.path.unlink()
            except OSError:
                pass


def open_device(port: str, baud: int):
    try:
        return make_serial_channel(port, baud)
    except SystemExit as exc:
        # make_serial_channel raises SystemExit with a Windows error code; turn
        # it into something that names the usual cause.
        message = str(exc)
        if "error 5" in message.lower() or "access is denied" in message.lower():
            message += (
                "\n\nA serial port is exclusive. Close whatever already holds "
                f"{port} -- an openDAQ GUI with the device added, a serial "
                "monitor, or another sniffer -- and start the sniffer first."
            )
        raise SystemExit(message)


def run_proxy(device,
              capture: Capture,
              listen: tuple[str, int],
              device_port: str,
              stay: bool) -> None:
    """Hold the real port; hand the host a TCP endpoint to connect to."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as server:
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind(listen)
        # Backlog > 1 because connections do arrive in bursts here: the
        # module probes this endpoint to tell a live sniffer from a stale
        # session file, so a probe and the real connect can be in flight at
        # once and neither should be refused.
        server.listen(4)

        endpoint = f"daqjam://tcp:{listen[0]}:{listen[1]}"
        transport = f"tcp://{listen[0]}:{listen[1]}"
        capture.note(f"waiting for the host on {transport}")

        with SessionAnnouncement(device_port, transport) as announcement:
            capture.banner(endpoint, device_port, announcement.written, stay)
            serve_hosts(device, capture, server, stay)


def serve_hosts(device, capture: Capture, server: socket.socket, stay: bool) -> None:
    """
    Accept hosts one at a time, relaying and capturing while each is attached.

    The capture's lifetime follows the host's: when the openDAQ host closes
    the connection -- removing the device in the GUI, or exiting -- the sniffer
    stops too, releases the port and closes its files. There is nothing left
    to observe once the session it was observing has ended, and a sniffer still
    holding the port afterwards only gets in the way of connecting directly.
    Pass stay=True to keep going and capture several sessions in one file.

    A failure caused by one host must not be confused with the host leaving.
    Crashing here is much worse than it sounds: the port is released and the
    announced endpoint stops listening, so the device's *next* connect is
    refused -- which is how an unhandled connection reset surfaced as the
    device being unable to reconnect, seconds and one misleading error message
    away from the real cause. So every host failure is contained, and only a
    completed session stops the loop.
    """
    selector = selectors.DefaultSelector()
    selector.register(server, selectors.EVENT_READ)

    while True:
        # Relay device -> host even before a host arrives, so a device left
        # streaming by a previous session is captured rather than silently
        # discarded.
        data = device.read(0.01)
        if data:
            capture.raw(DEVICE_TO_HOST, data)
            device_decoder.feed(data)

        if not selector.select(0.01):
            continue

        try:
            client, peer = server.accept()
        except OSError as error:
            capture.note(f"accept failed ({error}); still listening")
            continue

        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        capture.note(f"host connected from {peer[0]}:{peer[1]}")
        drain_device(device, capture)
        reason = "host disconnected"
        session = False
        try:
            session = relay_socket(device, client, capture)
        except OSError as error:
            # An abrupt close is ordinary, not exceptional. openDAQ removing a
            # device, and the module's own liveness probe, both leave with an
            # RST rather than a clean shutdown, so recv/sendall raise here
            # instead of reporting end-of-stream. An RST after the host has
            # been talking still ends a real session -- that is exactly how
            # the GUI closes one -- so it is not treated as a failure to
            # recover from.
            reason = f"host connection dropped ({error})"
            session = bool(capture.frames[HOST_TO_DEVICE])
        finally:
            try:
                client.close()
            except OSError:
                pass

        if session and not stay:
            capture.note(f"{reason}; the session is over, so stopping too")
            return

        capture.note(f"{reason}; still watching the device")


def drain_device(device, capture: Capture, seconds: float = 0.15) -> None:
    """
    Discard whatever the device was still sending before this host arrived.

    Opening a serial port directly starts from a clean slate -- the module
    calls PurgeComm -- so a proxied host should start from one too. Without
    this, the tail of the previous session is delivered as the new session's
    first packets, and the packet ids then jump backwards when the device
    restarts its counter. That looked like billions of dropped packets.

    The drained bytes are still captured: they were really on the wire, and a
    capture that hides them would be lying about the link.
    """
    discarded = 0
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        data = device.read(0.01)
        if not data:
            continue
        capture.raw(DEVICE_TO_HOST, data)
        device_decoder.feed(data)
        discarded += len(data)
    if discarded:
        capture.note(f"discarded {discarded} byte(s) left over from the previous session")


def relay_socket(device, client: socket.socket, capture: Capture) -> bool:
    """
    Pump both directions until the host goes away.

    Returns True if this connection was a real session -- meaning the host
    actually said something to the device. The module also connects here
    briefly just to check that the endpoint is alive, and those probes send
    nothing; telling the two apart matters because a session ending is what
    stops the sniffer, and a probe ending must not.
    """
    selector = selectors.DefaultSelector()
    selector.register(client, selectors.EVENT_READ)
    spoke = False
    try:
        while True:
            data = device.read(0.01)
            if data:
                capture.raw(DEVICE_TO_HOST, data)
                device_decoder.feed(data)
                client.sendall(data)

            if selector.select(0.005):
                chunk = client.recv(4096)
                if not chunk:
                    return spoke
                spoke = True
                capture.raw(HOST_TO_DEVICE, chunk)
                host_decoder.feed(chunk)
                device.write(chunk)
    finally:
        selector.close()


def run_pair(device, capture: Capture, pair_port: str, baud: int) -> None:
    """Hold both the real port and one end of a virtual COM pair."""
    host = open_device(pair_port, baud)
    other = pair_port
    capture.note(f"holding {pair_port}; connect the GUI to the OTHER end of the pair")
    capture.note(f"e.g. if {other} pairs with COM21, use:  daqjam://COM21")
    try:
        while True:
            data = device.read(0.01)
            if data:
                capture.raw(DEVICE_TO_HOST, data)
                device_decoder.feed(data)
                host.write(data)

            chunk = host.read(0.005)
            if chunk:
                capture.raw(HOST_TO_DEVICE, chunk)
                host_decoder.feed(chunk)
                device.write(chunk)
    finally:
        host.close()


def run_passive(device, capture: Capture) -> None:
    """Listen to the device without ever writing to it."""
    capture.note("passive: listening only, nothing is sent to the device")
    capture.note(
        "the device answers only an INIT_REQUEST, so expect traffic only from "
        "a session left streaming earlier"
    )
    while True:
        data = device.read(0.05)
        if data:
            capture.raw(DEVICE_TO_HOST, data)
            device_decoder.feed(data)


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--device", required=True,
                        help="serial port the Arduino is on, e.g. COM6")
    parser.add_argument("--baud", type=int, default=115200,
                        help="must match the sketch and the module (default: 115200)")

    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--listen", default="127.0.0.1:9001",
                      help="proxy mode: host:port the openDAQ host connects to "
                           "(default: 127.0.0.1:9001)")
    mode.add_argument("--pair",
                      help="pair mode: the sniffer's end of a virtual COM pair, "
                           "e.g. COM20 (needs com0com or similar)")
    mode.add_argument("--passive", action="store_true",
                      help="listen to the device only; never write to it")

    parser.add_argument("--out", type=Path, default=None,
                        help="capture directory (default: USB_sniffer/captures)")
    parser.add_argument("--name", default=None,
                        help="capture file stem (default: a timestamp)")
    parser.add_argument("--quiet", action="store_true",
                        help="write the capture but do not echo it to the console")
    parser.add_argument("--stay", action="store_true",
                        help="keep running after the host disconnects, capturing "
                             "several sessions into one file (proxy mode only; by "
                             "default the sniffer stops with the session and "
                             "releases the port)")
    args = parser.parse_args()

    out_dir = args.out if args.out is not None else Path(__file__).resolve().parent / "captures"
    stem = args.name or "capture_" + datetime.now().strftime("%Y%m%d_%H%M%S")

    capture = Capture(out_dir, stem, args.quiet)

    global device_decoder, host_decoder
    device_decoder = Decoder(capture, DEVICE_TO_HOST)
    host_decoder = Decoder(capture, HOST_TO_DEVICE)

    if args.pair:
        mode_text = f"pair via {args.pair}"
    elif args.passive:
        mode_text = "passive"
    else:
        mode_text = f"proxy on tcp://{args.listen}"
        if args.stay:
            mode_text += " (staying up across sessions)"

    capture.header([
        "DAQ Jam USB sniffer capture",
        f"started   : {datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')}",
        f"device    : {args.device} @ {args.baud} baud",
        f"mode      : {mode_text}",
        "",
        f'"{HOST_TO_DEVICE}" host -> device      "{DEVICE_TO_HOST}" device -> host',
        "Times are seconds since the capture started.",
        "",
        "This captures the USB *payload* (the DAQ Jam protocol), not USB bus",
        "framing. Bus-level capture needs a kernel driver such as USBPcap.",
    ])

    device = open_device(args.device, args.baud)
    try:
        if args.pair:
            run_pair(device, capture, args.pair, args.baud)
        elif args.passive:
            run_passive(device, capture)
        else:
            host, _, port = args.listen.rpartition(":")
            run_proxy(device, capture, (host or "127.0.0.1", int(port)), args.device, args.stay)
    except KeyboardInterrupt:
        capture.note("stopped by user")
    except (OSError, ConnectionError) as exc:
        capture.note(f"link error: {exc}")
    finally:
        device.close()
        capture.close()

    return 0


if __name__ == "__main__":
    sys.exit(main())
