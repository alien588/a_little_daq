# DAQ Jam USB openDAQ module

An openDAQ module that exposes a DAQ Jam board (an Arduino running the firmware
in [`../arduino`](../arduino)) as an openDAQ **device**, reached over USB serial.

Device type id / connection-string prefix: **`daqjam`**

```
daqjam://COM6                  Windows
daqjam:///dev/ttyACM0          POSIX
daqjam://tcp:127.0.0.1:9001    the fake_uno.py test seam
```

Structure it publishes:

```
Device  DaqJamUsb_<serial>
  IO/AI/AI0            (channel)
      Values           UInt16 samples
      Time             Int64, implicit linear rule, one tick per sample
```

## This replaced a function block

Earlier versions provided a function block (`DaqJamUsbStreaming`) that you
pointed at a port. That is gone. A Device is the honest shape: the Arduino *is*
a device, so it belongs in openDAQ's Add Device path with a connection string
and a `DeviceInfo`, not as a transform configured by a property.

What the change buys:

- **Discovery.** The board appears by itself in a GUI's Add Device dialog.
- **Identity.** `DeviceInfo` carries manufacturer, model and serial number.
- **Structure.** Signals live under a channel under an IO folder, which is
  where openDAQ consumers expect to find them.

If you have scripts that added the function block, they need updating:
`add_function_block("DaqJamUsbStreaming", cfg)` becomes
`add_device("daqjam://COM6", cfg)`, and the signals move from `fb.signals` to
`device.channels[0].signals`.

## Device identity, and where each field comes from

Two sources, because neither alone is sufficient.

| `DeviceInfo` field | Source | Example |
|---|---|---|
| serialNumber | USB descriptor, else firmware | `342333034393512030A1` |
| manufacturer | USB descriptor | `Arduino LLC (www.arduino.cc)` |
| model | USB descriptor | `Arduino Uno` |
| connectionString | verbatim, as added | `daqjam://COM6` |
| `FirmwareVersion` property | `DAQJAM_DEVICE_INFO` | `1.0.0` |
| `FirmwareModel` property | `DAQJAM_DEVICE_INFO` | `Arduino Uno R3` |

The USB descriptor needs no cooperation from the firmware, and on a genuine Uno
R3 its serial is factory-unique — a better identifier than a constant compiled
into every copy of the sketch, which is why the firmware's serial is used only
when the descriptor gives none. But a CH340 clone reports **no serial at all**,
which would make two such boards indistinguishable, and no descriptor can ever
report a firmware version. Hence both.

`FirmwareVersion` and `FirmwareModel` are read-only properties rather than only
`DeviceInfo` fields because openDAQ caches `DeviceInfo` from the first
`onGetInfo` call, which happens before the handshake completes. Without the
properties the firmware's own identity would never be visible.

## Discovery

`onGetAvailableDevices` enumerates serial ports and keeps those whose USB
vendor/product id is on an allowlist: genuine Arduino ids plus the CH340, FTDI
and CP210x bridges that clones use.

It is an allowlist rather than a probe because probing means opening every port
and sending an `INIT_REQUEST` — which asserts DTR and so **resets any Arduino
behind it**, and opening a Bluetooth virtual port can block for a long time.
Measured on this machine, the allowlist excludes exactly what you would want
excluded:

```
COM6   vid=2341 pid=0043 serial=342333034393512030A1  Arduino Uno       <- discovered
COM1   vid=0000 pid=0000 serial=(none)                legacy ACPI port
COM3   vid=0000 pid=0000 serial=(none)                Bluetooth serial
COM4   vid=0000 pid=0000 serial=(none)                Bluetooth serial
```

Nothing is ever unreachable because of the allowlist: `addDevice("daqjam://COM9")`
works whether or not COM9 was discovered.

## Why a custom module changes the device design

The TCP reference server in the repository root has no openDAQ dependency, so
it has to replay JSON blobs captured from a real openDAQ server
(`capture_native_metadata.py`). Once a *custom* module sits on the host, that
constraint disappears: the module is inside openDAQ and constructs
`DataDescriptor` objects natively. Two consequences shape the wire format:

- **No JSON on the device.** Instead of 1–3 kB of PROGMEM holding
  `signal.json` and `descriptor_event.json`, the device sends a 24-byte binary
  `SignalConfig` and the module turns it into a descriptor. The device stays
  self-describing at roughly 20 bytes of flash rather than kilobytes, and
  nothing is pinned to one SDK's serializer output.
- **No 48-byte packet header.** The module builds real `DataPacket` objects
  through the openDAQ API, so it never parses a wire `DataPacketHeader`.
  Sending openDAQ's x86-64 48-byte header would spend 48 bytes of header on as
  little as 32 bytes of samples, on the scarcest resource in the system. The
  compact DAQ Jam data packet spends 10.

The trade-off is deliberate and worth stating plainly: a **stock** openDAQ
client can no longer talk to the device directly. This module is required. The
TCP path in the repository root remains the answer if stock-client
compatibility ever matters more than device footprint.

## Wire format

Transport revision 2. `usb_framing.py` in the repository root is the reference
implementation and the executable specification; `usb_wire.h/.cpp` here is the
host-side counterpart, and the two are held together by golden vectors (below).

```
0x00  <COBS-encoded body>  0x00
        |
        +-- [ 4-byte Native Streaming transport header ][ payload ][ CRC-16 ]
```

- The 4-byte header is **bit-identical** to openDAQ's `TransportHeader`, which
  writes a host-order `uint32_t` with the payload type in the top 4 bits and
  the size in the low 28. x86-64 and AVR are both little-endian, so no byte
  swapping is needed at either end.
- **COBS** reserves `0x00` purely as a frame delimiter, so a receiver
  resynchronises at the next delimiter after any corruption. TCP gave the
  reference server that property for free; a raw serial link does not.
- A delimiter is emitted **before and after** each frame. The leading one costs
  one byte and means that attaching mid-transmission, or dropping bytes, costs
  only the partial frame instead of also taking down the next good one.
- **CRC-16/CCITT-FALSE** over the native message. Roughly 50 bytes of AVR flash.

### Payload types

openDAQ's `PayloadType` enum uses 1–11 of the 4-bit space. The DAQ Jam
extensions take the top of the range so upstream additions do not collide (12
is left free deliberately):

| Value | Name | Direction | Meaning |
|---|---|---|---|
| 11 | `INIT_REQUEST` | host → device | ask the device to describe itself |
| 13 | `DAQJAM_DEVICE_INFO` | device → host | identity and firmware version (rev 2+) |
| 15 | `DAQJAM_SIGNAL_CONFIG` | device → host | binary signal self-description |
| 6 | `INIT_DONE` | device → host | end of the description phase |
| 4 | `SUBSCRIBE_COMMAND` | host → device | `uint32` signal id |
| 7 | `SUBSCRIBE_ACK` | device → host | `uint32` signal id |
| 14 | `DAQJAM_DATA` | device → host | compact data packet |
| 5 / 8 | `UNSUBSCRIBE_COMMAND` / `_ACK` | | stop streaming |

There is no `TRANSPORT_LAYER_PROPERTIES` exchange: on a point-to-point USB link
there is nothing to negotiate.

### `DAQJAM_SIGNAL_CONFIG` payload

```
uint32  numericId
uint8   nameLength
char[]  name                     (UTF-8)
--- 24-byte fixed block ---
uint8   protocolVersion          (2)
uint8   sampleType               (openDAQ SampleType; UInt16 = 5)
uint8   unitCode                 (0 none, 1 V, 2 mV, 3 A, 4 mA, 5 counts, ...)
uint8   flags                    (bit0: samples are raw ADC counts)
uint32  sampleRateNum
uint32  sampleRateDen            (rate = num/den samples per second)
float   rangeLow
float   rangeHigh
uint16  samplesPerPacket
uint16  reserved
```

The sample rate is an **exact rational**, not an integer or a float, because
Uno timer rates usually are not integers. A free-running ADC at 16 MHz with a
/128 prescaler runs at 16000000/(128·13) = **125000/13 Hz**. The module maps
num/den straight onto an openDAQ `Ratio` tick resolution, so one domain tick is
exactly one sample period and timestamps cannot drift. Any fixed resolution
(1 µs, 1 ns) would have to round the sample period, and the error would
accumulate without bound over a long acquisition.

### `DAQJAM_DEVICE_INFO` payload

```
uint8   protocolVersion          (2)
uint8   firmwareMajor
uint8   firmwareMinor
uint8   firmwarePatch
uint8   modelLength
uint8   serialLength
char[]  model                    (UTF-8)
char[]  serial                   (UTF-8, may be empty)
```

An empty serial is normal and correct on a genuine Uno: the USB descriptor
already carries a factory-unique one, and the firmware should not override it.
Set the firmware serial only for a board whose bridge reports none.

Revision 1 devices, which never send this message, are still accepted — the
host falls back to USB-descriptor identity rather than refusing to stream.

### `DAQJAM_DATA` payload

```
uint32  signalId
uint32  packetId                 (monotonic; gaps reveal dropped frames)
uint16  sampleCount
...     sampleCount * width bytes of little-endian samples
```

## The domain (time) signal

Synthesised on the host, not carried on the wire. The Uno has no real-time
clock, and explicit domain packets would cost 8 bytes per sample on the USB
link. Instead the module publishes an implicit domain signal:

- `SampleType::Int64`, unit seconds
- tick resolution = `Ratio(sampleRateDen, sampleRateNum)` — one tick per sample
- `LinearDataRule(1, 0)` — one tick per sample, no per-sample timestamps
- origin = host wall clock at connect, as an ISO-8601 UTC string

When the device's `packetId` skips, the module counts the loss and advances the
domain by the samples it believes were dropped, so timestamps stay aligned with
the device's real acquisition instead of silently pretending nothing was lost.

## Building

You need an **installed** openDAQ SDK. A build tree is not enough: openDAQ's
build-tree `openDAQConfig.cmake` includes an `openDAQ.cmake` that only exists in
an install tree, so `find_package` against a build directory always fails.

```bash
# once, from an existing openDAQ build directory
cmake --install <opendaq-build-dir> --config Release --prefix <sdk-prefix>

# then
cmake -S opendaq_module -B opendaq_module/build -G "Visual Studio 17 2022" -A x64 \
      -DOPENDAQ_SDK_ROOT=<sdk-prefix>
cmake --build opendaq_module/build --config Release
```

Currently built against **openDAQ 3.40.3**, installed from
`C:\Projects	est\openDAQ` to `C:/Projects/test/openDAQ/build/_sdk_install`.

On MSVC the build sets `/utf-8` globally. openDAQ 3.40+ bundles a version of
fmt whose `base.h` contains a hard
`static_assert: 'Unicode support requires compiling with /utf-8'`. openDAQ's own
build sets that flag project-wide, so an in-tree module never notices; an
out-of-tree one must set it, or every translation unit that includes an openDAQ
header fails to compile.

`cmake/OpenDaqDeps.cmake` declares the imported targets `openDAQConfig` expects
(`fmt`, `fmt-header-only`, `tsl::ordered_map`, `date::date`, `xxHash::xxhash`)
from the install tree's own bundled headers and libs, because an install
bundles those dependencies without shipping their CMake packages.

The build also sets `BUILDING_SHARED_LIBRARY`,
`OPENDAQ_TRACK_SHARED_LIB_OBJECT_COUNT` and `OPENDAQ_MODULE_EXPORTS`, which is
what openDAQ's in-tree `opendaq_set_module_properties()` would have done.
Without `OPENDAQ_MODULE_EXPORTS` the entry-point macros resolve to
`__declspec(dllimport)` and nothing compiles.

The built module is copied to `<sdk-prefix>/bin/modules` so the SDK's
`ModuleManager` finds it.

> The module and the openDAQ runtime that loads it must be the same SDK
> **major.minor** version. Patch differences are fine: the module is built
> against 3.40.3 and verified working in the pip `opendaq` 3.40.0 runtime.
> A major.minor gap is not -- see the troubleshooting section below.

## Testing

Three layers, all runnable without an Arduino.

```bash
# 1. the Python reference implementation of the wire format
python -m unittest test_usb_framing.py

# 2. the C++ host decoder, against golden vectors generated from the Python
opendaq_module/build/Release/daqjam_usb_wire_tests.exe

# 3. end to end: Python device simulator -> module -> openDAQ StreamReader
python opendaq_module/tests/run_integration_test.py --samples 256
python opendaq_module/tests/run_integration_test.py --sample-rate 125000/13
```

Layer 2 is the important one for correctness: `generate_golden_vectors.py`
emits the bytes from `usb_framing.py` and the C++ tests assert against exactly
those bytes. Testing each implementation against its own expectations would let
the two drift apart while both stayed green.

Layer 3 proves more than decoding: it loads the module into a real openDAQ
`Instance` and reads samples back through an ordinary `StreamReader`, so a pass
means the descriptors, domain signal and packets are well-formed enough for a
normal openDAQ consumer.

### Simulating the device

`fake_uno.py` stands in for the Uno. There are two ways to run it, and they
exercise different amounts of the stack.

**Option A — TCP. No setup, but does not touch the serial code.**

```bash
python fake_uno.py --listen tcp://127.0.0.1:9001 --sample-rate 1000/1 --boot-delay 2.0
```

Then set `ConnectionString` to `tcp://127.0.0.1:9001`. This covers framing,
decoding, descriptor construction, domain synthesis and packet publication —
everything except `WindowsSerialLink` itself (DCB setup, `COMMTIMEOUTS`, DTR).
It is what the automated integration test uses.

**Option B — a virtual COM pair. Exercises the real serial path.**

The module opens one end, the simulator holds the other, so the connection
string is a genuine `COMn` and the actual serial code runs. This needs a
null-modem driver; [com0com](https://sourceforge.net/projects/com0com/) is the
free one on Windows (use a signed release, or Windows will refuse to load it).

```
# once, in com0com's setup: create a pair, e.g. COM20 <-> COM21
python fake_uno.py --serial COM21 --baud 115200 --boot-delay 2.0
```

Then add the device as `daqjam://COM20`. One port per process: the simulator
takes COM21 and the module takes COM20, never the same one.

The simulator's serial support is standard-library only — `ctypes` against
`kernel32` on Windows, `os` + `termios` on POSIX — so no pip install is needed.

> `--baud` must match on both ends and match the module's `BaudRate`. A virtual
> pair ignores the rate, but a real link does not, and matching them keeps the
> virtual test honest.

Use `--boot-delay 2.0` in either mode to reproduce the Uno's DTR auto-reset (see
below). Without it the simulator answers instantly, which a real board never
does.

**Option C — the real Arduino.** Once firmware exists, plug it in and point
`ConnectionString` at its port. `fake_uno.py`'s `serve()` is the state machine
the firmware should match message for message.

## Using it

```cpp
const InstancePtr instance = Instance(modulePath);

const auto type = instance.getAvailableDeviceTypes().get("daqjam");
const auto config = type.createDefaultConfig();
config.setPropertyValue("BaudRate", 115200);
config.setPropertyValue("AutoReconnect", True);

const auto device = instance.addDevice("daqjam://COM6", config);
const auto values = device.getChannels()[0].getSignals()[0];  // "Values"
```

Or in Python:

```python
t = daq.IDeviceType.cast_from(instance.available_device_types["daqjam"])
cfg = t.create_default_config()
cfg.set_property_value("DumpPath", r"dumps
un1.bin")
device = instance.add_device("daqjam://COM6", cfg)
values = device.channels[0].signals[0]
```

The config **must** come from `type.createDefaultConfig()`. An arbitrary
`PropertyObject` has no declared shape to be validated against and its values
never reach the constructor.

| Property | Type | Default | Notes |
|---|---|---|---|
| `BaudRate` | Int | 115200 | ignored by the TCP transport; must match the sketch's `Serial.begin()` |
| `AutoReconnect` | Bool | true | retry on link loss, and on a failed first connect |
| `DumpPath` | String | `""` | dump file; empty auto-names a timestamped file in the working directory |
| `DumpFormat` | Selection | `Raw wire bytes` | `Raw wire bytes`, `CSV samples` or `Annotated packets` |
| `DumpActive` | Bool | false | **start/stop** — set true to begin recording, false to stop |
| `StartDump` / `StopDump` | Procedure | — | render as push **buttons** in openDAQ GUIs |
| `DumpFilePath` | String | read-only | the resolved path actually being written |
| `DumpBytesWritten` | Int | read-only | updated about twice a second while recording |
| `DumpRecordsWritten` | Int | read-only | frames for raw, samples for CSV |

`BaudRate` and `AutoReconnect` can be changed on a live device; the worker
thread rebuilds the link on its own thread rather than having a port torn out
from under it. `Transport`, `FirmwareVersion` and `FirmwareModel` are read-only.

### Connection string forms

| Form | Accepted | Notes |
|---|---|---|
| `daqjam://COM6` | yes | the normal form |
| `daqjam://COM12` | yes | `\\.\` is prepended internally, so ports above COM9 need nothing special |
| `daqjam:///dev/ttyACM0` | yes | POSIX |
| `daqjam://tcp:127.0.0.1:9001` | yes | the `fake_uno.py` test seam. A single colon, not `tcp://`, so the whole string stays a valid URI |
| `COM6`, `tcp://...` | no | missing the `daqjam://` prefix; rejected with a message naming the accepted forms |

## The Uno resets when you open the port

Worth knowing before first bring-up, because it looks like a protocol bug.

Opening a COM port asserts DTR, which on an Uno pulls RESET through a
capacitor. The bootloader then runs for one to two seconds before the sketch
starts, and **everything the host sends in that window is lost**. A host that
issues one `INIT_REQUEST` immediately after opening the port will have it
discarded and then wait forever.

So the module re-sends `INIT_REQUEST` every 500 ms until the device answers with
its `DAQJAM_SIGNAL_CONFIG`. The firmware needs no special handling; it just has
to answer `INIT_REQUEST` whenever one arrives, which is what `fake_uno.py` does.

This is covered by a test:

```bash
# simulator discards input for 2s after connect, as a real Uno effectively does
python opendaq_module/tests/run_integration_test.py --boot-delay 2.0
```

## Layout

```
include/daqjam_usb_module/
  usb_wire.h        COBS, CRC-16, framing, config and data parsing.
                    Depends on nothing but the standard library, so the same
                    code can be compiled for a device or a bare test harness.
  byte_link.h       Byte transport interface (Windows serial, POSIX serial, TCP)
  serial_enumerator.h    USB serial port discovery (VID/PID allowlist)
  daqjam_usb_device_impl.h   The device: link, worker thread, dump, DeviceInfo
  daqjam_usb_channel_impl.h  The channel: the value and domain signals
src/
  usb_wire.cpp, byte_link.cpp, serial_enumerator.cpp,
  daqjam_usb_device_impl.cpp, daqjam_usb_channel_impl.cpp,
  daqjam_usb_module_impl.cpp, module_dll.cpp
tests/
  test_usb_wire.cpp            dependency-free unit tests
  generate_golden_vectors.py   emits golden_vectors.inc from usb_framing.py
  module_host.cpp              integration host
  run_integration_test.py      drives simulator + host
```

## Why a Device rather than a function block

A function block that produces signals from external hardware is unusual --
openDAQ function blocks are normally transforms, taking input ports and
producing derived signals. This code began that way because it was the smallest
thing that could work, and it was deliberately layered so the link, decode,
descriptor and dump code sat outside the function block class.

That layering is what made the conversion cheap: the device reuses all of it,
and only the openDAQ-facing shell changed.

## Dumping the raw stream

The device can record what arrives from the wire to a file, alongside normal
openDAQ streaming — the two are independent, so dumping never disturbs readers
already attached to the signal.

### Three formats, because they answer different questions

| `DumpFormat` | File | What it holds |
|---|---|---|
| `Raw wire bytes` | `.bin` | the exact device-to-host byte stream, captured **before** decoding |
| `CSV samples` | `.csv` | decoded `tick,value` rows with a metadata header |
| `Annotated packets` | `.txt` | one record per message, transport header decoded and payload broken into named fields |

The raw format is the one nothing else can give you: genuine wire traffic, so it
is replayable and it is the only thing that can diagnose a framing or CRC fault
after the fact. Read it back with [`../dump_inspect.py`](../dump_inspect.py).

The annotated format is for the question *what is actually in these packets*:

```
[#5 +1.101s] DAQJAM_DEVICE_INFO (type 13, 20 B payload)
    protocolVersion  = 2
    firmwareVersion  = 1.0.0
    model            = "Arduino Uno R3" (14 B)
    serial           = "" (0 B)  <- none reported; host uses the USB descriptor

[#7 +1.151s] DAQJAM_DATA (type 14, 42 B payload)
    signalId         = 1
    packetId         = 1
    sampleCount      = 16
    sampleBytes      = 32
    samples          = 298 299 300 300 300 301 293 282
                       270 262 256 253 255 262 270 283
```

Frames rejected by CRC or COBS appear as `BAD FRAME` lines, so damage shows up
in the trace rather than as a silent gap. A data packet in a capture that never
carried a `DAQJAM_SIGNAL_CONFIG` is reported as undecodable rather than guessed
at, since the sample type is genuinely unknown.

The CSV format is ordinary sample data, but its ticks are the same domain ticks
the signal was published with, so a CSV dump and an openDAQ reader agree sample
for sample.

### Where the dump file goes

`DumpPath` accepts whichever shape is convenient, and `DumpFilePath` always
reports the **absolute** path actually opened — a relative one is ambiguous once
the host process's working directory is not the one you had in mind (a GUI is
rarely launched from your project folder).

| `DumpPath` | Result |
|---|---|
| `C:\Projects\DAQ Jam\dumps` | a directory: a timestamped file is created **inside** it |
| `C:\Projects\DAQ Jam\dumps\` | same, trailing separator |
| `C:\Projects\DAQ Jam\dumps\run1.bin` | that exact file |
| `C:\...\dumps\nested\run1.bin` | missing parent directories are created |
| `C:/Projects/DAQ Jam/dumps/run1.bin` | forward slashes are fine |
| `run1.bin` | relative to the host process's working directory |
| *(empty)* | timestamped name in the working directory |

If the location cannot be written, `DumpActive` goes back to false, the reported
path and counters are cleared, and the component status says why — for example
`cannot create directory 'C:\Windows\System32\nope': Access is denied.` It never
throws, and it never claims to be recording when it is not.

The file is flushed about twice a second while recording, so you can watch it
grow or tail it rather than seeing zero bytes until the dump is stopped.

### Starting and stopping

Three equivalent handles.

**At creation**, so a run records from its first sample:

```python
cfg = t.create_default_config()
cfg.set_property_value("DumpPath", r"dumps\run1.bin")
cfg.set_property_value("DumpFormat", 0)      # 0 raw, 1 CSV, 2 annotated
cfg.set_property_value("DumpOnStart", True)
device = instance.add_device("daqjam://COM6", cfg)
```

`DumpOnStart` exists **only** in the creation config: "begin recording
immediately" is a decision made once, at creation.

**In a GUI**, `StartDump` and `StopDump` are Procedure properties, which openDAQ
GUIs render as real push buttons. `DumpActive` also appears as a checkbox, and
the two stay in agreement.

**From a script**, set the bool or call the same procedures the buttons call:

```python
device.set_property_value("DumpActive", True)
...
device.set_property_value("DumpActive", False)
print(device.get_property_value("DumpFilePath"),
      device.get_property_value("DumpRecordsWritten"))
```

Starting again re-opens the file and truncates it, so change `DumpPath` between
runs you want to keep. If opening the file fails, `DumpActive` is forced back to
false and the reason appears in the component status — the device never claims
to be recording when it is not.

### Reading a raw dump back

```bash
python dump_inspect.py dumps/run1.bin                    # summary
python dump_inspect.py dumps/run1.bin --messages         # per-message trace
python dump_inspect.py dumps/run1.bin --annotate -       # annotated trace
python dump_inspect.py dumps/run1.bin --csv out.csv      # decode to samples
```

Bad frames are reported in two groups, and only the second is a fault:

- **Before the handshake** — expected. Attaching to a live port normally costs a
  few frames: a previous session may still be transmitting (the device stays
  subscribed, and on a serial link it cannot tell the host went away), and the
  DTR reset truncates whatever was mid-transmission.
- **During streaming** — real link corruption. Only this sets a non-zero exit
  status, so the tool is usable in a script.

Exit status: `0` clean, `1` corruption during streaming, `2` file not found.

### Caveats

- Only the **device-to-host** direction is captured. Host-to-device traffic is a
  handful of tiny control frames, and leaving them out keeps a raw dump a clean
  replayable stream.
- A dump started mid-stream will not contain `DAQJAM_SIGNAL_CONFIG`, so
  `dump_inspect.py` cannot know the sample type and will not decode samples from
  it. Use `DumpOnStart` if you want a self-describing capture.
- Writing happens on the link worker thread. At the rates this transport
  supports (~3600 S/s ceiling) that is fine, but a slow or full disk shows up as
  dropped packets rather than as backpressure on the device.

## Troubleshooting

### Adding the device fails with "Invalid parameter"

The module and the openDAQ runtime loading it are **different SDK versions**.
This is by far the most likely cause, and the connection string has nothing to
do with it — the failure happens even with no config at all.

Look for this line in the log when the instance starts:

```
[ModuleManager] [warning] Module "...daqjam_usb_module.module.dll"
                          does not provide SDK core version metadata
```

A newer runtime loads the module anyway (only a warning), so the device type
*appears* in the GUI and looks perfectly healthy. Creation is where it breaks,
and it breaks whether or not you pass a config — the rejection happens when the
runtime instantiates the component, upstream of anything config-related.

A useful control when diagnosing: add a runtime-native component in the same
instance, such as a `daqref://` reference device. If that succeeds and only
yours fails, the runtime and the GUI are fine and the module is the outlier.

Two ways out:

1. **Use a matching runtime.** If the SDK you built against has its Python
   bindings enabled, the matching `.pyd` and `gui_demo` are in
   `<opendaq-build>/bin/Release`.
2. **Rebuild the module against the runtime you want**, then re-run this
   module's CMake with the new `OPENDAQ_SDK_ROOT`.

Either way, delete any stale copy of the module from the other runtime's
`modules` directory, or the broken type keeps appearing in that GUI.

### Removing a device must free the port

Removal releases the serial port immediately — the device overrides
`removedNoLock()` rather than relying on its destructor.

That distinction matters: openDAQ does not guarantee the destructor runs when a
device is removed. Anything still holding a reference — a GUI's tree selection,
an open reader, a bound script variable — keeps the instance alive, and with it
an open **exclusive** serial port. Re-adding then failed with
`cannot open \.\COM6: Access is denied. (5)`, and it worked or failed
depending on whether every reference happened to have been dropped first.

The teardown runs in `removedNoLock` rather than `removed` because `removed()`
is called under the component lock, and the worker thread being joined calls
back into the component to report status and publish packets — joining it under
that lock invites a deadlock. The destructor still calls the same idempotent
teardown as a backstop, for a device destroyed without being removed.

Covered by the integration test, which removes the device and re-adds it while
the original pointer is deliberately still in scope.

### The device appears but never streams

Check the component status message. The usual causes:

- **Port already in use.** Serial ports are exclusive: `Access is denied (5)`
  means another process has it open — another openDAQ instance with the device
  added, or a serial monitor. The error message names the usual holders. Note
  that **discovery lists a port whether or not it is free**, because it
  identifies ports by USB id and cannot test availability without opening them,
  which would reset the board — so the Add Device entry appears even while the
  port is busy. `USB_sniffer/usb_sniffer.py` is the exception: it holds the port
  deliberately, but announces a session that the module reads, so the discovered
  entry is transparently redirected through the sniffer's proxy endpoint and
  connects normally. See [`../USB_sniffer`](../USB_sniffer).
- **Firmware not running.** The device retries `INIT_REQUEST` every 500 ms; if
  nothing answers, the status stays at "requesting device info". Check the
  sketch is uploaded and `SERIAL_BAUD` matches `BaudRate`.
- **Transport revision mismatch.** `unsupported transport revision N` means the
  firmware and host disagree; reflash from [`../arduino`](../arduino).

### Passing a config from Python

`create_default_config()` lives on `IDeviceType`, and the dictionary of
available types hands back a base-typed object, so it needs a cast first:

```python
raw = instance.available_device_types["daqjam"]
t = daq.IDeviceType.cast_from(raw)
cfg = t.create_default_config()
```

Without the `cast_from`, `create_default_config` raises `AttributeError`.

## Known limitations

- One channel, one signal. The protocol can carry several (the config message
  is per-signal), but the device publishes a single channel with one
  value/domain pair.
- Windows and POSIX serial are implemented; only the Windows path has been
  exercised here.
- No device-to-host flow control. At high sample rates the device must drop
  packets rather than block; the `packetId` gap detection is what makes that
  visible to the host instead of silently corrupting the time base.
