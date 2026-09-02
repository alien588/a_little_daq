#!/usr/bin/env python3
"""
Device simulator for the DAQ Jam USB transport.

Stands in for the Arduino Uno R3 so the host-side openDAQ module can be
developed and tested without hardware, and so the firmware has an executable
specification of the protocol to match.

Two transports:

  --listen tcp://127.0.0.1:9001   accept one TCP client. No driver, no setup,
                                  but the module's serial code is not
                                  exercised -- point it at tcp://... instead.
  --serial COM21                  hold one end of a virtual COM pair (com0com
                                  or similar) while the module opens the
                                  other. The connection string on the module
                                  side is then a genuine COMn, so the real
                                  serial path runs. One port per process:
                                  never the same port as the module.

Serial support here is standard-library only: ctypes against kernel32 on
Windows, os + termios on POSIX. No pip install needed.

Add --boot-delay 2.0 in either mode to reproduce the Uno's DTR auto-reset,
where opening the port resets the board and the bootloader eats roughly two
seconds of input. A simulator that answers instantly is not testing that.

The state machine is deliberately the same shape the firmware should have:

    wait for INIT_REQUEST
      -> send DAQJAM_DEVICE_INFO    (identity + firmware version, rev 2+)
      -> send DAQJAM_SIGNAL_CONFIG
      -> send INIT_DONE
    wait for SUBSCRIBE_COMMAND
      -> send SUBSCRIBE_ACK
      -> stream DAQJAM_DATA at the configured rate
    on UNSUBSCRIBE_COMMAND
      -> send UNSUBSCRIBE_ACK, stop streaming
"""

from __future__ import annotations

import argparse
import selectors
import socket
import struct
import sys
import time

from native_wire import (
    INIT_DONE,
    INIT_REQUEST,
    SUBSCRIBE_COMMAND,
    UNSUBSCRIBE_COMMAND,
    make_native_message,
    parse_native_message,
)
from usb_framing import (
    SAMPLE_TYPE_UINT16,
    UNIT_COUNTS,
    UNIT_VOLT,
    DeviceInfo,
    FrameReader,
    SignalConfig,
    encode_frame,
    make_data_message,
)

SUBSCRIBE_ACK = 7
UNSUBSCRIBE_ACK = 8


class Channel:
    """Minimal byte-stream abstraction over a socket or a serial port."""

    def read(self, timeout: float) -> bytes:
        raise NotImplementedError

    def write(self, data: bytes) -> None:
        raise NotImplementedError

    def close(self) -> None:
        raise NotImplementedError


class SocketChannel(Channel):
    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.selector = selectors.DefaultSelector()
        self.selector.register(sock, selectors.EVENT_READ)

    def read(self, timeout: float) -> bytes:
        if not self.selector.select(timeout):
            return b""
        data = self.sock.recv(4096)
        if not data:
            raise ConnectionError("peer closed the connection")
        return data

    def write(self, data: bytes) -> None:
        self.sock.sendall(data)

    def close(self) -> None:
        self.selector.close()
        self.sock.close()


class Win32SerialChannel(Channel):
    """
    Serial port over ctypes, so the simulator needs no third-party package.

    This exists because the project is standard-library-only, and because
    pairing the simulator with the module over a virtual COM pair is the only
    way to exercise the module's real serial code path (DCB setup, timeouts,
    DTR) without an Arduino running the firmware.
    """

    MAXDWORD = 0xFFFFFFFF

    def __init__(self, port: str, baud: int):
        import ctypes
        from ctypes import wintypes

        self.ctypes = ctypes
        self.wintypes = wintypes
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

        class DCB(ctypes.Structure):
            _fields_ = [
                ("DCBlength", wintypes.DWORD),
                ("BaudRate", wintypes.DWORD),
                ("fBits", wintypes.DWORD),  # packed bitfield, see below
                ("wReserved", wintypes.WORD),
                ("XonLim", wintypes.WORD),
                ("XoffLim", wintypes.WORD),
                ("ByteSize", ctypes.c_byte),
                ("Parity", ctypes.c_byte),
                ("StopBits", ctypes.c_byte),
                ("XonChar", ctypes.c_char),
                ("XoffChar", ctypes.c_char),
                ("ErrorChar", ctypes.c_char),
                ("EofChar", ctypes.c_char),
                ("EvtChar", ctypes.c_char),
                ("wReserved1", wintypes.WORD),
            ]

        class COMMTIMEOUTS(ctypes.Structure):
            _fields_ = [
                ("ReadIntervalTimeout", wintypes.DWORD),
                ("ReadTotalTimeoutMultiplier", wintypes.DWORD),
                ("ReadTotalTimeoutConstant", wintypes.DWORD),
                ("WriteTotalTimeoutMultiplier", wintypes.DWORD),
                ("WriteTotalTimeoutConstant", wintypes.DWORD),
            ]

        self.COMMTIMEOUTS = COMMTIMEOUTS

        path = port if port.startswith("\\\\.\\") else "\\\\.\\" + port
        GENERIC_READ, GENERIC_WRITE = 0x80000000, 0x40000000
        OPEN_EXISTING = 3
        INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

        self.kernel32.CreateFileW.restype = wintypes.HANDLE
        handle = self.kernel32.CreateFileW(
            path, GENERIC_READ | GENERIC_WRITE, 0, None, OPEN_EXISTING, 0, None
        )
        if handle == INVALID_HANDLE_VALUE or handle is None:
            code = ctypes.get_last_error()
            raise SystemExit(
                f"cannot open {path}: Windows error {code}"
                + (
                    "  (error 2 = no such port; error 5 = port already in use)"
                    if code in (2, 5)
                    else ""
                )
            )
        self.handle = handle

        dcb = DCB()
        dcb.DCBlength = ctypes.sizeof(DCB)
        if not self.kernel32.GetCommState(handle, ctypes.byref(dcb)):
            raise SystemExit(f"GetCommState failed on {path}")

        dcb.BaudRate = baud
        dcb.ByteSize = 8
        dcb.Parity = 0  # NOPARITY
        dcb.StopBits = 0  # ONESTOPBIT
        # fBinary(bit0) | fDtrControl=ENABLE(bits4-5) | fRtsControl=ENABLE(bits12-13).
        # Every flow-control bit stays clear: the Uno's CDC bridge implements
        # none, and leaving handshaking on is a classic cause of a port that
        # opens but never delivers a byte.
        dcb.fBits = 0x1 | (1 << 4) | (1 << 12)

        if not self.kernel32.SetCommState(handle, ctypes.byref(dcb)):
            raise SystemExit(f"SetCommState failed on {path} at {baud} baud")

        self.kernel32.SetupComm(handle, 8192, 8192)
        self.kernel32.PurgeComm(handle, 0x0004 | 0x0008)  # RXCLEAR | TXCLEAR

    def read(self, timeout: float) -> bytes:
        ctypes = self.ctypes
        timeouts = self.COMMTIMEOUTS(
            ReadIntervalTimeout=self.MAXDWORD,
            ReadTotalTimeoutMultiplier=self.MAXDWORD,
            ReadTotalTimeoutConstant=max(1, int(timeout * 1000)),
            WriteTotalTimeoutMultiplier=0,
            WriteTotalTimeoutConstant=1000,
        )
        self.kernel32.SetCommTimeouts(self.handle, ctypes.byref(timeouts))

        buffer = ctypes.create_string_buffer(4096)
        read = self.wintypes.DWORD(0)
        if not self.kernel32.ReadFile(
            self.handle, buffer, 4096, ctypes.byref(read), None
        ):
            raise ConnectionError("ReadFile failed on the serial port")
        return buffer.raw[: read.value]

    def write(self, data: bytes) -> None:
        ctypes = self.ctypes
        written = self.wintypes.DWORD(0)
        offset = 0
        while offset < len(data):
            chunk = data[offset:]
            if not self.kernel32.WriteFile(
                self.handle, chunk, len(chunk), ctypes.byref(written), None
            ):
                raise ConnectionError("WriteFile failed on the serial port")
            if written.value == 0:
                raise ConnectionError("serial write made no progress")
            offset += written.value

    def close(self) -> None:
        if getattr(self, "handle", None):
            self.kernel32.CloseHandle(self.handle)
            self.handle = None


class PosixSerialChannel(Channel):
    """Serial port over os + termios, both standard library."""

    def __init__(self, port: str, baud: int):
        import os
        import select
        import termios

        self.os = os
        self.select = select
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)

        attrs = termios.tcgetattr(self.fd)
        # raw mode
        attrs[0] = 0  # iflag
        attrs[1] = 0  # oflag
        attrs[3] = 0  # lflag
        attrs[2] = termios.CS8 | termios.CLOCAL | termios.CREAD  # cflag
        speed = getattr(termios, f"B{baud}", None)
        if speed is None:
            raise SystemExit(f"unsupported baud rate {baud} on this platform")
        attrs[4] = speed  # ispeed
        attrs[5] = speed  # ospeed
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def read(self, timeout: float) -> bytes:
        readable, _, _ = self.select.select([self.fd], [], [], timeout)
        if not readable:
            return b""
        return self.os.read(self.fd, 4096)

    def write(self, data: bytes) -> None:
        offset = 0
        while offset < len(data):
            offset += self.os.write(self.fd, data[offset:])

    def close(self) -> None:
        if self.fd is not None:
            self.os.close(self.fd)
            self.fd = None


def make_serial_channel(port: str, baud: int) -> Channel:
    if sys.platform == "win32":
        return Win32SerialChannel(port, baud)
    return PosixSerialChannel(port, baud)


def serve(
    channel: Channel,
    config: SignalConfig,
    ramp_max: int,
    verbose: bool,
    boot_delay: float = 0.0,
    device_info: DeviceInfo | None = None,
) -> None:
    subscribed = False
    packet_id = 1
    sample_value = 0

    period = config.samples_per_packet / config.sample_rate_hz
    next_packet_at = time.monotonic() + period

    def log(message: str) -> None:
        if verbose:
            print(message, flush=True)

    def send(message: bytes) -> None:
        channel.write(encode_frame(message))

    def on_error(reason: str) -> None:
        log(f"[!] frame error: {reason}")

    reader = FrameReader(on_error=on_error)

    if boot_delay > 0:
        # Mimic the Arduino Uno's auto-reset: opening the port asserts DTR,
        # which pulls RESET, and the bootloader then runs for one to two
        # seconds before the sketch starts. Everything the host sends in that
        # window is lost, so a host that asks only once hangs forever.
        log(f"[i] simulating {boot_delay:.1f}s bootloader window, discarding input")
        deadline = time.monotonic() + boot_delay
        while time.monotonic() < deadline:
            channel.read(min(0.05, max(0.0, deadline - time.monotonic())))
        log("[i] sketch running")

    while True:
        timeout = 0.05
        if subscribed:
            timeout = min(timeout, max(0.0, next_packet_at - time.monotonic()))

        chunk = channel.read(timeout)
        for message in reader.feed(chunk):
            payload_type, payload = parse_native_message(message)

            if payload_type == INIT_REQUEST:
                log("[<-] INIT_REQUEST")
                if device_info is not None:
                    # Identity first: the host wants to know what it is talking
                    # to before it starts interpreting signals.
                    send(device_info.to_message())
                    log(f"[->] DAQJAM_DEVICE_INFO model={device_info.model!r} "
                        f"serial={device_info.serial!r} fw={device_info.firmware_version}")
                send(config.to_message())
                log(f"[->] DAQJAM_SIGNAL_CONFIG id={config.numeric_id} name={config.name!r}")
                send(make_native_message(INIT_DONE))
                log("[->] INIT_DONE")

            elif payload_type == SUBSCRIBE_COMMAND:
                if len(payload) < 4:
                    log("[!] SUBSCRIBE_COMMAND payload too short")
                    continue
                requested = struct.unpack_from("<I", payload, 0)[0]
                log(f"[<-] SUBSCRIBE_COMMAND id={requested}")
                if requested != config.numeric_id:
                    log("[!] subscribe for an unknown signal, ignoring")
                    continue
                send(make_native_message(SUBSCRIBE_ACK, struct.pack("<I", config.numeric_id)))
                log("[->] SUBSCRIBE_ACK")
                subscribed = True
                packet_id = 1
                next_packet_at = time.monotonic() + period

            elif payload_type == UNSUBSCRIBE_COMMAND:
                log("[<-] UNSUBSCRIBE_COMMAND")
                subscribed = False
                send(make_native_message(UNSUBSCRIBE_ACK, struct.pack("<I", config.numeric_id)))
                log("[->] UNSUBSCRIBE_ACK")

            else:
                log(f"[!] unexpected payload type {payload_type}")

        if subscribed and time.monotonic() >= next_packet_at:
            samples = []
            for _ in range(config.samples_per_packet):
                samples.append(sample_value)
                sample_value = (sample_value + 1) % (ramp_max + 1)

            send(make_data_message(config.numeric_id, packet_id, samples, config.sample_type))
            if verbose and packet_id % 25 == 1:
                print(
                    f"[->] DAQJAM_DATA id={packet_id} n={len(samples)} first={samples[0]}",
                    flush=True,
                )
            packet_id = (packet_id + 1) & 0xFFFFFFFF

            next_packet_at += period
            # Do not try to catch up after a long stall; a real device would
            # have dropped those samples too.
            if next_packet_at < time.monotonic() - period:
                next_packet_at = time.monotonic() + period


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    transport = parser.add_mutually_exclusive_group(required=True)
    transport.add_argument("--listen", help="tcp://host:port to accept one client on")
    transport.add_argument("--serial", help="serial port to speak over, e.g. COM5")
    parser.add_argument("--baud", type=int, default=115200)

    parser.add_argument("--signal-id", type=int, default=1)
    parser.add_argument("--name", default="AI0")
    parser.add_argument(
        "--sample-rate",
        default="1000/1",
        help="exact rational num/den, e.g. 1000/1 or 125000/13 (default: 1000/1)",
    )
    parser.add_argument("--samples-per-packet", type=int, default=16)
    parser.add_argument(
        "--volts",
        action="store_true",
        help="declare volts over 0..5 V instead of raw 0..1023 ADC counts",
    )
    parser.add_argument(
        "--boot-delay",
        type=float,
        default=0.0,
        help="seconds to discard input after connect, mimicking the Uno's "
        "DTR auto-reset and bootloader window (try 2.0)",
    )
    parser.add_argument("--model", default="Arduino Uno R3",
                        help="model string reported in DAQJAM_DEVICE_INFO")
    parser.add_argument("--device-serial", dest="device_serial",
                        default="DAQJAM-SIM-0001",
                        help="device serial reported in DAQJAM_DEVICE_INFO "
                             "(--serial is the transport, not this)")
    parser.add_argument("--firmware", default="1.0.0",
                        help="firmware version major.minor.patch (default: 1.0.0)")
    parser.add_argument("--legacy-rev1", action="store_true",
                        help="behave as a transport revision 1 device: send no "
                             "DAQJAM_DEVICE_INFO, so the host must fall back to "
                             "USB-descriptor identity")
    parser.add_argument("--quiet", action="store_true")
    parser.add_argument(
        "--once",
        action="store_true",
        help="serve a single client then exit (used by the integration test)",
    )
    args = parser.parse_args()

    if "/" in args.sample_rate:
        num_text, den_text = args.sample_rate.split("/", 1)
        rate_num, rate_den = int(num_text), int(den_text)
    else:
        rate_num, rate_den = int(args.sample_rate), 1
    if rate_num <= 0 or rate_den <= 0:
        raise SystemExit("--sample-rate must be a positive rational")

    ramp_max = 1023
    config = SignalConfig(
        numeric_id=args.signal_id,
        name=args.name,
        sample_type=SAMPLE_TYPE_UINT16,
        unit_code=UNIT_VOLT if args.volts else UNIT_COUNTS,
        flags=0 if args.volts else 1,
        sample_rate_num=rate_num,
        sample_rate_den=rate_den,
        range_low=0.0,
        range_high=5.0 if args.volts else float(ramp_max),
        samples_per_packet=args.samples_per_packet,
    )

    if args.legacy_rev1:
        device_info = None
        config.protocol_version = 1
    else:
        try:
            fw_major, fw_minor, fw_patch = (int(x) for x in args.firmware.split("."))
        except ValueError:
            raise SystemExit("--firmware must look like major.minor.patch")
        device_info = DeviceInfo(
            model=args.model,
            serial=args.device_serial,
            firmware_major=fw_major,
            firmware_minor=fw_minor,
            firmware_patch=fw_patch,
        )

    verbose = not args.quiet
    if verbose:
        print(
            f"[+] simulating signal {config.numeric_id} {config.name!r} at "
            f"{rate_num}/{rate_den} Hz ({config.sample_rate_hz:.3f} S/s), "
            f"{config.samples_per_packet} samples/packet",
            flush=True,
        )

    if args.serial:
        channel = make_serial_channel(args.serial, args.baud)
        if verbose:
            print(f"[+] serving on {args.serial} @ {args.baud}", flush=True)
        try:
            serve(channel, config, ramp_max, verbose, args.boot_delay, device_info)
        except (KeyboardInterrupt, ConnectionError) as exc:
            print(f"[-] {exc}", flush=True)
        finally:
            channel.close()
        return

    if not args.listen.startswith("tcp://"):
        raise SystemExit("--listen must look like tcp://host:port")
    host_port = args.listen[len("tcp://") :]
    host, _, port_text = host_port.rpartition(":")
    listen_addr = (host or "127.0.0.1", int(port_text))

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as server:
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind(listen_addr)
        server.listen(1)
        if verbose:
            print(f"[+] listening on tcp://{listen_addr[0]}:{listen_addr[1]}", flush=True)
        else:
            # The integration test waits for this line before connecting.
            print(f"READY {listen_addr[1]}", flush=True)

        while True:
            client, peer = server.accept()
            if verbose:
                print(f"[+] client {peer}", flush=True)
            client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            channel = SocketChannel(client)
            try:
                serve(channel, config, ramp_max, verbose, args.boot_delay, device_info)
            except (ConnectionError, OSError) as exc:
                if verbose:
                    print(f"[-] client gone: {exc}", flush=True)
            except KeyboardInterrupt:
                return
            finally:
                channel.close()
            if args.once:
                return


if __name__ == "__main__":
    sys.exit(main())
