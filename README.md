# Minimal openDAQ Native Streaming reference server

This is a deliberately small, standard-library-only implementation of the
legacy openDAQ Native Streaming wire protocol, written as a reference for an
Arduino Uno R3 port.

## Two transports

The device is reached over **USB serial**. That is the primary path, and it has
its own transport and host-side openDAQ module:

| | TCP path (this directory) | USB path |
|---|---|---|
| Transport | TCP + RFC6455 WebSocket | USB CDC serial + COBS/CRC-16 |
| Host side | any stock openDAQ client | `opendaq_module/` device (required) |
| Device metadata | replayed `signal.json` blobs (1–3 kB flash) | 24-byte binary config |
| Data packet header | openDAQ's 48-byte x86-64 header | 10-byte compact header |
| Files | `native_wire.py`, `minimal_native_server.py` | `usb_framing.py`, `fake_uno.py` |
| Device firmware | not implemented | `arduino/daqjam_uno/` (working) |
| openDAQ shape | streaming endpoint | a Device: `daqjam://COM6` |

The TCP path is the protocol study and stays valid as a reference and as a
stock-client-compatible fallback. The USB path is what the Uno actually
implements — see [`opendaq_module/README.md`](opendaq_module/README.md) for the
wire format, the design reasoning and the build.

Run everything:

```bash
python -m unittest test_protocol.py        # TCP wire protocol
python -m unittest test_usb_framing.py     # USB transport
opendaq_module/build/Release/daqjam_usb_wire_tests.exe
python opendaq_module/tests/run_integration_test.py
```

## Scope

Implemented:

- TCP server
- RFC6455 WebSocket upgrade
- masked client / unmasked server WebSocket frames
- Native Streaming 4-byte transport header
- `TRANSPORT_LAYER_PROPERTIES` (ignored)
- `INIT_REQUEST`
- `SIGNAL_AVAILABLE`
- `INIT_DONE`
- `SUBSCRIBE_COMMAND`
- initial Packet Streaming event packet
- `SUBSCRIBE_ACK`
- UInt16 DataPackets
- `UNSUBSCRIBE_COMMAND`
- `UNSUBSCRIBE_ACK`
- periodic WebSocket PONG heartbeat
- one client
- one signal

Not implemented:

- Native Configuration (`daq.nd://`)
- mDNS discovery
- authentication/TLS
- multiple signals
- domain/time signal
- client-to-device streaming
- fragmented WebSocket messages

## Why metadata is captured

The Native Streaming server serializes an openDAQ `Signal` into JSON and the
Packet Streaming layer serializes the initial descriptor-change `EventPacket`
into JSON. Reimplementing the entire openDAQ serializer would defeat the point
of the embedded experiment.

Instead, `capture_native_metadata.py` talks to a normal openDAQ Native Streaming
server once and stores the exact serialized blobs. The minimal server then
replays those blobs and generates only the dynamic binary DataPackets.

## 1. Run the wire tests

```bash
python3 -m unittest -v test_protocol.py
```

## 2. Capture metadata from a normal openDAQ Native Streaming server

Start an openDAQ server that exposes the signal type you want the embedded
server to mimic.

Then:

```bash
python3 capture_native_metadata.py 192.168.1.100 --port 7420
```

The helper prints all `SIGNAL_AVAILABLE` messages and, by default, chooses the
first signal.

To select a specific signal:

```bash
python3 capture_native_metadata.py 192.168.1.100 \
    --signal-id "/your/exact/global/signal/id"
```

It creates:

```text
metadata/
├── metadata.json
├── signal.json
└── descriptor_event.json
```

For the Arduino experiment, capture metadata for a signal whose descriptor is
`UInt16`, because this reference server emits UInt16 samples.

## 3. Start the minimal server

```bash
python3 minimal_native_server.py \
    --metadata-dir metadata \
    --port 7420 \
    --sample-rate 100 \
    --samples-per-packet 16
```

The server emits a 0..1023 repeating ramp.

## 4. Connect an openDAQ Native Streaming client

Use the server machine's IP address:

```text
daq.ns://<server-ip>:7420
```

This is a streaming endpoint only. It is not a complete `daq.nd://` device and
does not implement Native Configuration.

## Important compatibility assumptions

### Native Streaming transport header

The current openDAQ protocol uses a native `uint32_t` whose upper 4 bits are
payload type and lower 28 bits are payload length. This implementation emits
the current desktop-compatible little-endian representation.

### Packet Streaming DataPacketHeader

The current Packet Streaming implementation copies the native C++ packet header
to the wire. This reference deliberately emits the x86-64 layout expected by
normal desktop clients:

```text
GenericPacketHeader     12 bytes
ABI padding              4 bytes
packetId                 8 bytes
domainPacketId           8 bytes
sampleCount              8 bytes
offset                    8 bytes
--------------------------------
total                    48 bytes
```

Do not serialize an AVR C struct directly when porting this to Arduino.

## Arduino port mapping

**The USB path is the one to implement.** Its mapping is much smaller, because
the WebSocket handshake and the JSON blobs both disappear:

```text
usb_framing.encode_frame()   -> COBS encoder + CRC-16 (~150 B flash)
usb_framing.FrameReader      -> incremental COBS/CRC parser
make_native_message()        -> four-byte header writer
SignalConfig.to_payload()    -> 24-byte struct, built at compile time
make_data_message()          -> 10-byte header + ADC buffer
fake_uno.py serve()          -> the firmware's main loop, one for one
```

`fake_uno.py` is an executable specification of that state machine: the
firmware should match it message for message.

### The original Ethernet mapping (superseded)

Kept for reference. This is what the TCP path would need on a W5500 shield, and
it is the comparison that motivated moving to USB — roughly 1.5 kB more flash
and ~300 B more of the Uno's 2 kB SRAM, for a handshake that means nothing on a
point-to-point link:

```text
socket.accept()              -> EthernetServer.available()
websocket_server_handshake() -> HTTP + SHA1 + Base64 routine  (~1.5 kB flash)
recv_ws_frame()              -> W5500 receive parser
send_ws_frame()              -> W5500 write routine
signal.json                  -> PROGMEM byte array            (0.5-1.5 kB)
descriptor_event.json        -> PROGMEM byte array            (0.5-1.5 kB)
make_u16_data_packet()       -> fixed 48-byte header + ADC buffer
```

Do not serialize an AVR C struct directly for that 48-byte header; it is an
x86-64 ABI layout.
