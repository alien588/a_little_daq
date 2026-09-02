#!/usr/bin/env python3
"""
Hardware test: the sniffer runs and the device still connects normally.

Every check here exists because something was actually broken:

  stale_session   A session file left behind by a killed sniffer must not
                  send the device to an address nobody is listening on.
  redirect        Discovery must advertise the proxy, labelled, while the
                  sniffer holds the port.
  discovered_add  Adding the discovered entry must stream -- this is the
                  whole point: no special connection string to type.
  handtyped_add   Adding daqjam://COM6 by hand must redirect too, including
                  immediately after a previous device was removed. This one
                  failed for a long time, and the cause was neither of the
                  things it looked like: an abruptly closed host connection
                  raised out of the sniffer's relay loop and killed the whole
                  process, so the endpoint stopped listening and the device's
                  next connect was refused -- reported, thanks to a second
                  bug, as "The operation completed successfully".
  rst_survival    A host that aborts with an RST must not take the sniffer
                  with it -- when it is asked to stay up. openDAQ removing a
                  device, and the module's own liveness probe, both leave
                  exactly that way.
  restored        Once the sniffer stops, discovery must go back to the port.
  follows_host    By default the sniffer's life is the session's: when the
                  host closes the connection it stops, releases the port and
                  closes its capture, so a direct connection works again
                  immediately with nothing to clean up.

The multi-session checks run a sniffer started with --stay, because a default
sniffer would -- correctly -- have stopped after the first of them.

Needs a real board. Set DAQJAM_TEST_PORT to use a port other than COM6;
the test skips rather than fails if the port is not there.

Standard library plus the openDAQ Python bindings, nothing else.
"""

from __future__ import annotations

import os
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SNIFFER = REPO_ROOT / "USB_sniffer" / "usb_sniffer.py"

PORT = os.environ.get("DAQJAM_TEST_PORT", "COM6")
ENDPOINT = ("127.0.0.1", 9001)
TRANSPORT = f"tcp://{ENDPOINT[0]}:{ENDPOINT[1]}"
REDIRECTED = f"daqjam://tcp:{ENDPOINT[0]}:{ENDPOINT[1]}"
DIRECT = f"daqjam://{PORT}"

failures: list[str] = []


def check(name: str, ok: bool, detail: str = "") -> bool:
    print(f"  {'ok  ' if ok else 'FAIL'}  {name}{'  -- ' + detail if detail else ''}")
    if not ok:
        failures.append(name)
    return ok


def session_file() -> Path:
    root = os.environ.get("LOCALAPPDATA")
    if not root:
        root = str(Path.home() / ".daqjam")
    return Path(root) / "DAQJam" / "sniffer" / f"{PORT}.session"


def daqjam_devices(instance) -> list[tuple[str, str]]:
    return [
        (info.connection_string, info.name)
        for info in instance.available_devices
        if info.connection_string.startswith("daqjam://")
    ]


def read_samples(daq, device, wanted: int, seconds: float) -> list[float]:
    reader = daq.StreamReader(device.channels[0].signals[0])
    got: list[float] = []
    deadline = time.time() + seconds
    while len(got) < wanted and time.time() < deadline:
        chunk = reader.read(wanted - len(got), 250)
        if chunk is not None and len(chunk):
            got.extend(float(value) for value in chunk)
    return got


def add_and_stream(daq, instance, connection: str, wanted: int) -> tuple[int, str]:
    """Add a device, read from it, remove it. Returns (samples, status)."""
    device_type = daq.IDeviceType.cast_from(instance.available_device_types["daqjam"])
    device = instance.add_device(connection, device_type.create_default_config())
    try:
        time.sleep(3)
        samples = read_samples(daq, device, wanted, 8)
        status = device.status_container.get_status_message("ComponentStatus")
        return len(samples), str(status)
    finally:
        instance.remove_device(device)


def abort_connection() -> None:
    """Close a connection with an RST rather than a clean shutdown."""
    sock = socket.socket()
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("hh", 1, 0))
    sock.connect(ENDPOINT)
    sock.sendall(b"\x00\x0b\x00\x00\x00")
    time.sleep(0.3)
    sock.close()


def start_sniffer(stay: bool, name: str = "test_sniffer_redirect") -> subprocess.Popen:
    command = [sys.executable, "-u", str(SNIFFER),
               "--device", PORT, "--name", name, "--quiet"]
    if stay:
        command.append("--stay")
    return subprocess.Popen(
        command,
        cwd=str(REPO_ROOT),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.STDOUT,
    )


def stop(process: subprocess.Popen) -> None:
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()


def main() -> int:
    try:
        import opendaq as daq
    except ImportError:
        print("skipped: the openDAQ Python bindings are not installed")
        return 0

    session = session_file()
    session.unlink(missing_ok=True)

    instance = daq.Instance()
    if not any(cs == DIRECT for cs, _ in daqjam_devices(instance)):
        print(f"skipped: no DAQ Jam device on {PORT}")
        print("         (set DAQJAM_TEST_PORT if the board is elsewhere)")
        return 0
    del instance

    print(f"testing against a real device on {PORT}")

    print("\nstale session file, no sniffer running")
    session.parent.mkdir(parents=True, exist_ok=True)
    session.write_text(
        f"port={PORT}\nendpoint=tcp://127.0.0.1:9099\npid=999999\n", encoding="utf-8")
    instance = daq.Instance()
    found = daqjam_devices(instance)
    check("a dead endpoint is ignored", bool(found) and found[0][0] == DIRECT,
          found[0][0] if found else "nothing discovered")
    del instance
    session.unlink(missing_ok=True)

    sniffer = start_sniffer(stay=True)
    try:
        time.sleep(3)

        print("\nsniffer holding the port (--stay)")
        instance = daq.Instance()
        found = daqjam_devices(instance)
        redirected = bool(found) and found[0][0] == REDIRECTED
        check("discovery advertises the proxy", redirected,
              found[0][0] if found else "nothing discovered")
        check("the entry says it is proxied",
              bool(found) and "via USB sniffer" in found[0][1],
              found[0][1] if found else "")

        if redirected:
            samples, status = add_and_stream(daq, instance, found[0][0], 200)
            check("the discovered entry streams", samples >= 200,
                  f"{samples} samples, status: {status}")

            samples, status = add_and_stream(daq, instance, DIRECT, 100)
            check("a hand-typed port redirects too", samples >= 100,
                  f"{samples} samples, status: {status}")

        print("\nhosts that abort rudely")
        for _ in range(3):
            abort_connection()
        time.sleep(0.5)
        alive = sniffer.poll() is None
        check("the sniffer outlives an aborted host", alive,
              "" if alive else f"exited with {sniffer.returncode}")

        if alive:
            found = daqjam_devices(instance)
            if found and found[0][0] == REDIRECTED:
                samples, status = add_and_stream(daq, instance, found[0][0], 150)
                check("still usable afterwards", samples >= 150,
                      f"{samples} samples, status: {status}")
            else:
                check("still usable afterwards", False, "no longer advertising the proxy")
        del instance
    finally:
        stop(sniffer)

    time.sleep(1)
    print("\nthe default sniffer's life is the session's")
    sniffer = start_sniffer(stay=False, name="test_sniffer_follows_host")
    try:
        time.sleep(3)
        instance = daq.Instance()
        found = daqjam_devices(instance)
        if found and found[0][0] == REDIRECTED:
            samples, status = add_and_stream(daq, instance, found[0][0], 100)
            check("streams once", samples >= 100, f"{samples} samples, status: {status}")

            # add_and_stream removes the device, so the host has already gone.
            stopped = False
            deadline = time.time() + 10
            while time.time() < deadline:
                if sniffer.poll() is not None:
                    stopped = True
                    break
                time.sleep(0.25)
            check("stops when the host disconnects", stopped,
                  f"exited with {sniffer.returncode}" if stopped
                  else "still running after 10 s")
            check("cleans up its session file", not session.exists(),
                  "left behind" if session.exists() else "")
        else:
            check("streams once", False, "no redirect to test with")
        del instance
    finally:
        if sniffer.poll() is None:
            stop(sniffer)

    print("\nafter the sniffer stops")
    instance = daq.Instance()
    found = daqjam_devices(instance)
    back = bool(found) and found[0][0] == DIRECT
    check("discovery is back to the real port", back,
          found[0][0] if found else "nothing discovered")
    if back:
        # The port must be genuinely free, not merely advertised: a sniffer
        # that exits without releasing it would still pass the check above.
        samples, status = add_and_stream(daq, instance, DIRECT, 100)
        check("the port is free for a direct connection", samples >= 100,
              f"{samples} samples, status: {status}")
    del instance

    print()
    if failures:
        print(f"{len(failures)} check(s) failed: " + ", ".join(failures))
        return 1
    print("all sniffer redirect checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
