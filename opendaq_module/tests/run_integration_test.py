#!/usr/bin/env python3
"""
End-to-end test: Python device simulator -> C++ openDAQ module -> StreamReader.

Starts fake_uno.py on a free TCP port, then runs the module host against it.
The host loads the built module into a real openDAQ Instance and reads samples
back out, so a pass means the whole chain works: framing, decode, descriptor
construction, domain synthesis and packet publication.

Usage:
    python opendaq_module/tests/run_integration_test.py [--samples 256]
"""

from __future__ import annotations

import argparse
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
MODULE_ROOT = REPO_ROOT / "opendaq_module"
DEFAULT_SDK_ROOT = Path("C:/Projects/test/openDAQ/build/_sdk_install")


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--samples", type=int, default=256)
    parser.add_argument("--sample-rate", default="2000/1")
    parser.add_argument(
        "--boot-delay",
        default="0",
        help="seconds the simulator discards input after connect, mimicking the "
        "Uno's DTR auto-reset and bootloader window (try 2.0)",
    )
    parser.add_argument("--sdk-root", type=Path, default=DEFAULT_SDK_ROOT)
    parser.add_argument(
        "--build-config", default="Release", help="Release or Debug (default: Release)"
    )
    args = parser.parse_args()

    host_exe = MODULE_ROOT / "build" / args.build_config / "daqjam_module_host.exe"
    module_dir = MODULE_ROOT / "build" / args.build_config

    if not host_exe.exists():
        print(f"missing {host_exe}\nBuild it first:", file=sys.stderr)
        print(
            f"  cmake --build {MODULE_ROOT / 'build'} --config {args.build_config} "
            "--target daqjam_module_host",
            file=sys.stderr,
        )
        return 2

    sdk_bin = args.sdk_root / "bin"
    if not sdk_bin.exists():
        print(f"missing SDK runtime at {sdk_bin}", file=sys.stderr)
        return 2

    port = free_port()
    env = dict(os.environ)
    env["PATH"] = str(sdk_bin) + os.pathsep + env.get("PATH", "")
    env["PYTHONUNBUFFERED"] = "1"

    print(f"[+] starting device simulator on port {port}")
    simulator = subprocess.Popen(
        [
            sys.executable,
            "-u",
            str(REPO_ROOT / "fake_uno.py"),
            "--listen",
            f"tcp://127.0.0.1:{port}",
            "--sample-rate",
            args.sample_rate,
            "--samples-per-packet",
            "16",
            "--boot-delay",
            str(args.boot_delay),
            "--quiet",
            # deliberately NOT --once: the host removes the device and adds it
            # again, so the simulator has to accept a second client.
        ],
        cwd=str(REPO_ROOT),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )

    try:
        # Wait for the simulator's READY line before connecting.
        ready = False
        deadline = time.time() + 15
        while time.time() < deadline:
            line = simulator.stdout.readline()
            if not line:
                break
            print(f"    simulator: {line.rstrip()}")
            if line.startswith("READY"):
                ready = True
                break
        if not ready:
            print("[-] simulator never became ready", file=sys.stderr)
            return 1

        print(f"[+] running module host against tcp://127.0.0.1:{port}\n")
        result = subprocess.run(
            [str(host_exe), str(module_dir), f"daqjam://tcp:127.0.0.1:{port}", str(args.samples), "ramp"],
            cwd=str(MODULE_ROOT),
            env=env,
            timeout=120,
        )
        return result.returncode
    except subprocess.TimeoutExpired:
        print("[-] module host timed out", file=sys.stderr)
        return 1
    finally:
        simulator.terminate()
        try:
            simulator.wait(timeout=5)
        except subprocess.TimeoutExpired:
            simulator.kill()


if __name__ == "__main__":
    sys.exit(main())
