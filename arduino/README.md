# DAQ Jam Arduino firmware

openDAQ Native Streaming server for the Arduino Uno R3. Streams the on-board
ADC over USB serial to a host running the DAQ Jam openDAQ module
([`../opendaq_module`](../opendaq_module)).

```
arduino/daqjam_uno/
  daqjam_uno.ino     sample clock, ADC, protocol state machine
  daqjam_wire.h      COBS, CRC-16, framing, little-endian writers
  daqjam_wire.cpp
```

The sketch folder name has to match the `.ino` name — that is an Arduino
requirement, not a choice.

## Footprint

Measured, not estimated:

```
Sketch uses 3164 bytes (9%) of program storage space.  Maximum is 32256 bytes.
Global variables use 662 bytes (32%) of dynamic memory. Maximum is 2048 bytes.
```

This is the payoff from dropping the WebSocket path: HTTP + SHA-1 + Base64 would
have added roughly 1.5 kB of flash and ~300 B of SRAM for a handshake that means
nothing on a point-to-point USB link, and the captured-JSON descriptors would
have added another 1–3 kB of flash.

## Wiring

Analog input on **A0**. Nothing else is needed. With A0 floating you will still
see plausible drifting noise (a few hundred counts), which is enough to prove
the link end to end.

## Building and uploading

The **VS Arduino** extension (`HiTECH-Corporation.vs-arduino`) is configured in
[`../.vscode/settings.json`](../.vscode/settings.json) — board `arduino:avr:uno`,
port `COM6`, and the path to the `arduino-cli` bundled inside Arduino IDE 2.x
(the extension drives arduino-cli but does not ship it). Open the sketch and use
*VS Arduino: Compile/Verify* and *VS Arduino: Upload*.

From the command line:

```bat
set CLI="C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
%CLI% compile --fqbn arduino:avr:uno arduino\daqjam_uno
%CLI% upload -p COM6 --fqbn arduino:avr:uno arduino\daqjam_uno
```

> The extension's **serial monitor will show gibberish**. The link is binary
> COBS-framed data, not text. That is expected. Read the stream through the
> openDAQ module instead.

## Configuration

All at the top of `daqjam_uno.ino`:

| Constant | Default | Notes |
|---|---|---|
| `SERIAL_BAUD` | 115200 | must match the module's `BaudRate` property |
| `ADC_CHANNEL` | 0 | A0 |
| `SAMPLES_PER_PACKET` | 16 | larger amortises the ~16-byte frame overhead |
| `SAMPLE_RATE_HZ` | 1000 | see below |

### The sample rate is exact, not rounded

Timer1 runs in CTC mode with prescaler 8, so

```
rate = F_CPU / (8 * (OCR1A + 1))
```

and the firmware reports that to the host as the **exact rational**
`RATE_NUM / RATE_DEN` = `F_CPU/8` over `OCR1A+1` — at the default, 2000000/2000.
The module maps it straight onto an openDAQ `Ratio` tick resolution, so one
domain tick is exactly one sample period. Verified on hardware: the host reports
`tick resolution: 2000/2000000 s -> 1000.000 S/s`.

This matters because a rounded rate accumulates timestamp error without bound
over a long acquisition. It is also why an odd rate like a free-running ADC's
125000/13 Hz costs nothing to represent.

### Practical ceiling

USB serial is the bottleneck, not the ADC. At 115200 baud you have ~11.5 kB/s,
and 16 UInt16 samples cost about 51 framed bytes, so roughly 3.2 bytes/sample →
**~3600 S/s**. The ADC at a /128 prescaler converts in ~104 µs (~9.6 kS/s), so
it is not the limit. Raise `SAMPLES_PER_PACKET` before raising the baud rate:
it reduces per-sample overhead without touching timing.

## How it works

### Protocol

Identical to [`../usb_framing.py`](../usb_framing.py), which is the source of
truth for the wire format, and to `fake_uno.py`'s `serve()`, which is the
executable specification of this state machine:

```
wait for INIT_REQUEST
  -> send DAQJAM_DEVICE_INFO     (identity + firmware version)
  -> send DAQJAM_SIGNAL_CONFIG   (device describes itself in 24+ bytes)
  -> send INIT_DONE
wait for SUBSCRIBE_COMMAND
  -> send SUBSCRIBE_ACK
  -> stream DAQJAM_DATA
on UNSUBSCRIBE_COMMAND
  -> send UNSUBSCRIBE_ACK, stop
```

There is no handshake and nothing is negotiated.

### Sampling

Timer1 compare ISR starts one ADC conversion; the ADC-complete ISR pushes the
10-bit result into a 128-sample ring buffer; `loop()` drains whole packets out
of it. Keeping the timer ISR to a single register write means it cannot perturb
the timing of the next sample.

When the ring overflows, the **newest** sample is dropped rather than the tail
being corrupted. The host then sees a `packetId` gap and advances its domain by
the samples it believes were lost, so the time base stays honest instead of
silently compressing.

### INIT_REQUEST is answered every time, not once

Opening the port asserts DTR, which pulls RESET on an Uno, and the bootloader
then runs for one to two seconds. The host's first `INIT_REQUEST` is normally
eaten in that window, so the module re-sends every 500 ms and this firmware
answers whichever one arrives.

## Verified on hardware

Uploaded to a real Uno on COM6 and read through the openDAQ module in the pip
`opendaq` 3.40.0 runtime:

```
name           : AI0
sample type    : SampleType.UInt16
value range    : 0 .. 1023
unit           : counts
tick resolution: 2000/2000000 s -> 1000.000 S/s
domain rule    : DataRuleType.Linear

5000 samples read, status Ok "subscribed, streaming", no dropped packets
floating A0: min=85 max=298 mean=149.2
```

### One bug worth remembering

The first hardware run returned a constant 1023 on every sample. `ADMUX` was
left with `REFS1:0 = 00`, which selects the **AREF pin** as the voltage
reference — and on an Uno AREF is not connected to anything, so the reference
was undefined and every conversion railed to full scale. AVcc requires
`REFS1:0 = 01`, i.e. `_BV(REFS0)`.

The simulator could never have caught this: it is only visible with a real ADC.
