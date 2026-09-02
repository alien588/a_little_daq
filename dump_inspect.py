#!/usr/bin/env python3
"""
Inspect or convert a raw wire dump produced by the DAQ Jam openDAQ module.

The module's "Raw wire bytes" dump format is the exact device-to-host byte
stream, captured before any decoding. That makes it replayable: this tool feeds
it back through the same FrameReader the host uses, so a dump can be decoded
long after the Arduino has been unplugged, and a framing or CRC fault can be
diagnosed offline.

    python dump_inspect.py dumps/hw_raw.bin              # summary
    python dump_inspect.py dumps/hw_raw.bin --messages   # per-message trace
    python dump_inspect.py dumps/hw_raw.bin --csv out.csv # decode to samples
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from native_wire import parse_native_message
from usb_framing import (
    DAQJAM_DATA,
    DAQJAM_DEVICE_INFO,
    DAQJAM_SIGNAL_CONFIG,
    UNIT_SYMBOLS,
    DeviceInfo,
    FrameReader,
    SignalConfig,
    parse_data_payload,
)

PAYLOAD_NAMES = {
    1: "STREAMING_PACKET",
    2: "SIGNAL_AVAILABLE",
    3: "SIGNAL_UNAVAILABLE",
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


SAMPLE_TYPE_NAMES = {
    1: "Float32", 2: "Float64", 3: "UInt8", 4: "Int8",
    5: "UInt16", 6: "Int16", 7: "UInt32", 8: "Int32",
}


def annotate_config(out, config: SignalConfig) -> None:
    """Render a DAQJAM_SIGNAL_CONFIG the way the module's annotated dump does."""
    w = out.write
    w(f"    numericId        = {config.numeric_id}\n")
    w(f'    name             = "{config.name}" ({len(config.name)} B)\n')
    w(f"    protocolVersion  = {config.protocol_version}\n")
    w(f"    sampleType       = {config.sample_type} "
      f"({SAMPLE_TYPE_NAMES.get(config.sample_type, 'UNKNOWN')}, "
      f"{config.bytes_per_sample} B)\n")
    w(f"    unitCode         = {config.unit_code} "
      f"({UNIT_SYMBOLS.get(config.unit_code, '?')})\n")
    w(f"    flags            = 0x{config.flags:x}"
      + (" (raw ADC counts)" if config.flags & 1 else "") + "\n")
    w(f"    sampleRateNum    = {config.sample_rate_num}\n")
    w(f"    sampleRateDen    = {config.sample_rate_den}  -> "
      f"{config.sample_rate_hz:g} S/s exact\n")
    w(f"    rangeLow         = {config.range_low:g}\n")
    w(f"    rangeHigh        = {config.range_high:g}\n")
    w(f"    samplesPerPacket = {config.samples_per_packet}\n")


def annotate_device_info(out, info: DeviceInfo) -> None:
    w = out.write
    w(f"    protocolVersion  = {info.protocol_version}\n")
    w(f"    firmwareVersion  = {info.firmware_version}\n")
    w(f'    model            = "{info.model}" ({len(info.model)} B)\n')
    w(f'    serial           = "{info.serial}" ({len(info.serial)} B)'
      + ("  <- none reported; host uses the USB descriptor" if not info.serial else "")
      + "\n")


def annotate_samples(out, samples) -> None:
    """Wrapped sample list, 8 per line, matching the module's layout."""
    out.write("    samples          =")
    for n, value in enumerate(samples):
        if n and n % 8 == 0:
            out.write("\n                      ")
        out.write(f" {value}")
    out.write("\n")


def annotate_header(out, source: Path) -> None:
    out.write("# DAQ Jam annotated packet dump\n")
    out.write(f"# rendered from {source}\n")
    out.write("#\n")
    out.write("# One record per Native Streaming message, in arrival order:\n")
    out.write("#   [#seq] NAME (type N, P B payload)\n")
    out.write("# followed by that payload's decoded fields. Frames rejected by\n")
    out.write("# CRC or COBS appear as BAD FRAME lines.\n")
    out.write("#\n")
    out.write("# No elapsed times: this is rendered from a capture, so the\n")
    out.write("# original arrival timing is not recoverable. A dump written\n")
    out.write("# live by the module in 'Annotated packets' format has them.\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dump", type=Path, help="raw dump file (.bin)")
    parser.add_argument("--messages", action="store_true",
                        help="print one line per decoded message")
    parser.add_argument("--annotate", type=Path, default=None,
                        help="write an annotated packet trace (same layout as the "
                             "module's 'Annotated packets' dump format) to this file, "
                             "or - for stdout")
    parser.add_argument("--csv", type=Path, default=None,
                        help="write decoded samples to this CSV file")
    parser.add_argument("--limit", type=int, default=0,
                        help="stop after this many messages (0 = all)")
    args = parser.parse_args()

    if not args.dump.exists():
        print(f"no such file: {args.dump}", file=sys.stderr)
        return 2

    raw = args.dump.read_bytes()
    print(f"{args.dump}: {len(raw)} bytes")

    # Bad frames are split by whether they appear before or after the device
    # described itself. Attaching to a live port normally costs a few frames:
    # a previous session's bytes may still be in flight, and the DTR reset
    # truncates whatever was mid-transmission. That is expected and bounded.
    # Corruption *after* the handshake is the real signal, so only that sets a
    # failing exit code.
    errors_before: list[str] = []
    errors_after: list[str] = []
    seen_config = False

    def on_error(reason: str) -> None:
        (errors_after if seen_config else errors_before).append(reason)

    reader = FrameReader(on_error=on_error)

    counts: dict[int, int] = {}
    config: SignalConfig | None = None
    device_info: DeviceInfo | None = None
    total_samples = 0
    packet_ids: list[int] = []
    csv_rows: list[tuple[int, float]] = []
    tick = 0
    stopped_early = False
    seq = 0

    annotate = None
    if args.annotate is not None:
        if str(args.annotate) == "-":
            annotate = sys.stdout
        else:
            args.annotate.parent.mkdir(parents=True, exist_ok=True)
            annotate = args.annotate.open("w", encoding="utf-8")
        annotate_header(annotate, args.dump)

    for message in reader.feed(raw):
        payload_type, payload = parse_native_message(message)
        counts[payload_type] = counts.get(payload_type, 0) + 1
        seq += 1

        if annotate is not None:
            name = PAYLOAD_NAMES.get(payload_type, "UNKNOWN")
            annotate.write(f"\n[#{seq}] {name} (type {payload_type}, "
                           f"{len(payload)} B payload)\n")

        if payload_type == DAQJAM_DEVICE_INFO:
            device_info = DeviceInfo.from_payload(payload)
            if annotate is not None:
                annotate_device_info(annotate, device_info)
            if args.messages:
                print(f"  DAQJAM_DEVICE_INFO model={device_info.model!r} "
                      f"serial={device_info.serial!r} fw={device_info.firmware_version}")

        elif payload_type == DAQJAM_SIGNAL_CONFIG:
            config = SignalConfig.from_payload(payload)
            seen_config = True
            if annotate is not None:
                annotate_config(annotate, config)
            if args.messages:
                print(f"  DAQJAM_SIGNAL_CONFIG id={config.numeric_id} "
                      f"name={config.name!r} "
                      f"rate={config.sample_rate_num}/{config.sample_rate_den} Hz")

        elif payload_type == DAQJAM_DATA:
            if config is None:
                # Cannot decode samples without knowing the sample type. This
                # happens when the dump was started mid-stream, after the
                # device had already described itself.
                if annotate is not None:
                    annotate.write("    <no signal config in this capture: sample type "
                                   "unknown, samples not decoded>\n")
                if args.messages:
                    print("  DAQJAM_DATA (no config seen yet: cannot decode samples)")
                continue
            signal_id, packet_id, samples = parse_data_payload(payload, config.sample_type)
            if annotate is not None:
                annotate.write(f"    signalId         = {signal_id}\n")
                annotate.write(f"    packetId         = {packet_id}\n")
                annotate.write(f"    sampleCount      = {len(samples)}\n")
                annotate.write(f"    sampleBytes      = "
                               f"{len(samples) * config.bytes_per_sample}\n")
                annotate_samples(annotate, samples)
            packet_ids.append(packet_id)
            total_samples += len(samples)
            if args.csv is not None:
                for value in samples:
                    csv_rows.append((tick, value))
                    tick += 1
            else:
                tick += len(samples)
            if args.messages:
                print(f"  DAQJAM_DATA id={packet_id} n={len(samples)} "
                      f"first={samples[0]} last={samples[-1]}")

        else:
            if annotate is not None:
                if payload_type in (4, 5, 7, 8) and len(payload) >= 4:
                    ack_id = int.from_bytes(payload[:4], "little")
                    annotate.write(f"    signalId         = {ack_id}\n")
                elif len(payload) == 0:
                    annotate.write("    (no payload)\n")
                else:
                    annotate.write(f"    ({len(payload)} undecoded payload bytes)\n")
            if args.messages:
                name = PAYLOAD_NAMES.get(payload_type, f"type{payload_type}")
                print(f"  {name} ({len(payload)} B)")

        if args.limit and sum(counts.values()) >= args.limit:
            stopped_early = True
            break

    print()
    print("=== messages ===")
    for payload_type in sorted(counts):
        name = PAYLOAD_NAMES.get(payload_type, f"type{payload_type}")
        print(f"  {name:24s} {counts[payload_type]}")
    if not counts:
        print("  (none decoded)")

    print()
    if not errors_before and not errors_after:
        print("=== no framing or CRC errors ===")
    else:
        if errors_before:
            print(f"=== {len(errors_before)} bad frame(s) before the handshake "
                  f"(expected when attaching to a live port) ===")
            for reason in errors_before[:5]:
                print(f"  {reason}")
            if len(errors_before) > 5:
                print(f"  ... and {len(errors_before) - 5} more")
        if errors_after:
            print(f"=== {len(errors_after)} bad frame(s) DURING streaming "
                  f"(real link corruption) ===")
            for reason in errors_after[:10]:
                print(f"  {reason}")
            if len(errors_after) > 10:
                print(f"  ... and {len(errors_after) - 10} more")
        else:
            print("=== no bad frames during streaming ===")

    if config is not None:
        print()
        print("=== signal, as the device described itself ===")
        print(f"  id          : {config.numeric_id}")
        print(f"  name        : {config.name}")
        print(f"  sample type : {config.sample_type}")
        print(f"  unit        : {UNIT_SYMBOLS.get(config.unit_code, '?')}")
        print(f"  raw counts  : {bool(config.flags & 1)}")
        print(f"  sample rate : {config.sample_rate_num}/{config.sample_rate_den} Hz"
              f" ({config.sample_rate_hz:.6f} S/s)")
        print(f"  range       : {config.range_low} .. {config.range_high}")
        print(f"  samples/pkt : {config.samples_per_packet}")

    if device_info is not None:
        print()
        print("=== device, as it identified itself ===")
        print(f"  model       : {device_info.model}")
        print(f"  serial      : {device_info.serial or '(none reported)'}")
        print(f"  firmware    : {device_info.firmware_version}")
        print(f"  transport   : revision {device_info.protocol_version}")

    if packet_ids:
        gaps = sum(1 for k in range(1, len(packet_ids))
                   if packet_ids[k] != packet_ids[k - 1] + 1)
        print()
        print("=== data ===")
        print(f"  data packets : {len(packet_ids)}")
        print(f"  samples      : {total_samples}")
        print(f"  packetId gaps: {gaps}" + ("" if gaps else "  (contiguous)"))
        if config is not None and config.sample_rate_hz > 0:
            print(f"  duration     : {total_samples / config.sample_rate_hz:.3f} s")

    if args.csv is not None:
        args.csv.parent.mkdir(parents=True, exist_ok=True)
        with args.csv.open("w", encoding="utf-8", newline="") as handle:
            if config is not None:
                handle.write("# decoded from " + str(args.dump) + "\n")
                handle.write(f"# signal={config.name} id={config.numeric_id}\n")
                handle.write(f"# sample_rate={config.sample_rate_num}/"
                             f"{config.sample_rate_den} Hz\n")
            handle.write("tick,value\n")
            for t, value in csv_rows:
                handle.write(f"{t},{value}\n")
        print()
        print(f"wrote {len(csv_rows)} samples to {args.csv}")

    if annotate is not None:
        # Bad frames carry no position, so they are listed at the end rather
        # than interleaved where they actually occurred.
        for reason in errors_before:
            annotate.write(f"\n[#--] BAD FRAME (before handshake): {reason}\n")
        for reason in errors_after:
            annotate.write(f"\n[#--] BAD FRAME (during streaming): {reason}\n")
        if annotate is not sys.stdout:
            annotate.close()
            print()
            print(f"wrote annotated trace to {args.annotate}")

    if stopped_early:
        print(f"\n(stopped after --limit {args.limit} messages)")

    stale = counts.get(DAQJAM_DATA, 0) - len(packet_ids)
    if stale > 0:
        print()
        print(f"note: {stale} data frame(s) arrived before the device described "
              f"itself, so their samples were not decoded. That is a previous "
              f"session still transmitting when the port was opened.")

    return 1 if errors_after else 0


if __name__ == "__main__":
    sys.exit(main())
