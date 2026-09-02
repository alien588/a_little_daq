# AGENTS.md

## Mission

Maintain the minimal openDAQ Native Streaming reference server used as an embedded-porting target for the DAQ Jam project.

## Project overview

The device is reached over **USB serial**, not Ethernet. There are two
transports; see `README.md` for the comparison table.

TCP reference path (protocol study, stock-client compatible):

- `native_wire.py` contains the wire protocol helpers, WebSocket framing, packet parsing, and message construction.
- `minimal_native_server.py` implements the minimal TCP/WebSocket server and emits dynamic data packets.
- `capture_native_metadata.py` captures canonical metadata from a real openDAQ Native Streaming server so the embedded implementation can replay the exact serialized payloads.
- `test_protocol.py` verifies the native protocol behavior.

USB path (what the Uno implements):

- `usb_framing.py` is the reference implementation of the USB transport: COBS framing, CRC-16, the binary `SignalConfig`, and the compact data packet. It is the source of truth for the wire format.
- `fake_uno.py` simulates the device over TCP or a real serial port, and is an executable specification of the firmware state machine.
- `test_usb_framing.py` verifies the USB transport.
- `opendaq_module/` is the host-side openDAQ module (C++) providing the `daqjam` **device** type, added as `daqjam://COM6`. It replaced an earlier `DaqJamUsbStreaming` function block, which no longer exists. It has its own `README.md` covering the wire format, device identity, discovery, design reasoning, build and tests.
- `arduino/daqjam_uno/` is the Uno R3 firmware implementing the device side of the USB transport. 3.1 kB flash, 646 B SRAM. It has its own `README.md`.
- `dump_inspect.py` decodes a raw wire dump written by the device's `DumpActive` / `StartDump` controls, replaying it through the same `FrameReader` the host uses. Dumps land in `dumps/`.
- `USB_sniffer/usb_sniffer.py` is a man-in-the-middle sniffer: it holds the real serial port and proxies the host over TCP (or a virtual COM pair), writing a decoded bidirectional trace plus byte-exact raw captures to `USB_sniffer/captures/`. It is not a USB *bus* sniffer -- that needs a kernel driver such as USBPcap -- but it captures the whole USB payload. Standard library only; it imports the decoders from `usb_framing.py` rather than duplicating them.
- `README.md` describes the protocol assumptions, compatibility constraints, and embedded porting notes.

## Working rules

- Keep compatibility with the current desktop openDAQ Native Streaming protocol described in the README.
- Preserve the exact wire framing and packet layouts; do not silently change the binary payload format.
- Prefer standard-library-only changes unless the task explicitly requires a dependency.
- Keep the implementation minimal and focused; this repo is a reference implementation rather than a full device stack.
- When changing protocol or server behavior, validate with the project’s protocol tests before concluding the work is complete.

## Key validation commands

- Run the protocol suite:
  `python3 -m unittest -v test_protocol.py`
- Run the USB transport suite:
  `python3 -m unittest -v test_usb_framing.py`
- Run the C++ wire tests (golden vectors generated from `usb_framing.py`, so a
  divergence between the two implementations fails here):
  `opendaq_module/build/Release/daqjam_usb_wire_tests.exe`
- Run the module integration test (simulator to openDAQ StreamReader, no hardware):
  `python3 opendaq_module/tests/run_integration_test.py`
- Run the same test against real hardware:
  `opendaq_module/build/Release/daqjam_module_host.exe opendaq_module/build/Release daqjam://COM6 512`
- Sniff a live session (start it BEFORE the GUI; the discovered device is then
  redirected through the proxy automatically, so add it as usual). It stops
  when the host disconnects; add `--stay` to capture several sessions:
  `python3 USB_sniffer/usb_sniffer.py --device COM6`
- Verify that the redirect works and that the sniffer survives a rudely
  disconnected host (needs a real board; skips politely without one):
  `python3 USB_sniffer/test_sniffer_redirect.py`
  The integration host takes an explicit `ramp`/`noramp` argument, because a real board proxied through the sniffer also has a `tcp:` connection string:
  `daqjam_module_host.exe <module-dir> daqjam://tcp:127.0.0.1:9001 256 noramp`
- If `usb_framing.py` changes, regenerate the golden vectors:
  `python3 opendaq_module/tests/generate_golden_vectors.py`
- Compile and upload the firmware (arduino-cli is bundled inside Arduino IDE 2.x; board settings are in `.vscode/settings.json`):
  `"C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe" compile --fqbn arduino:avr:uno arduino/daqjam_uno`
  `"C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe" upload -p COM6 --fqbn arduino:avr:uno arduino/daqjam_uno`
- Capture metadata from a live server:
  `python3 capture_native_metadata.py 192.168.1.100 --port 7420`
- Start the minimal server:
  `python3 minimal_native_server.py --metadata-dir metadata --port 7420 --sample-rate 100 --samples-per-packet 16`

## Debugging guidance

- Treat the wire format as the source of truth; protocol bugs usually come from byte ordering, length encoding, or frame masking.
- Preserve the one-client, one-signal scope unless the task explicitly broadens the project.
- If the task involves metadata replay, keep the captured JSON blobs canonical and avoid reserializing them with alternate formatting.
- Prefer small diffs and targeted protocol tests over large refactors.
