# USB sniffer

Captures and decodes the traffic between the Arduino and the openDAQ host, both
directions, timestamped — the serial-link equivalent of watching a Wireshark
trace.

```
USB_sniffer/
  usb_sniffer.py     the tool
  captures/          output (created on first run)
```

Standard library only. Protocol decoding is imported from
[`../usb_framing.py`](../usb_framing.py) rather than reimplemented, so the
sniffer can never disagree with the host and the firmware about what a frame
means.

## Read this first: what it is and is not

**It is not a USB bus sniffer.** Capturing SETUP/IN/OUT tokens, descriptors and
endpoint traffic requires a kernel driver — that is what USBPcap provides for
Wireshark — and no pure-Python program can tap the USB bus. If you need bus-level
capture, install Wireshark with USBPcap; nothing here substitutes for it.

**It captures the entire USB payload.** On this link the CDC serial stream
carries nothing but the DAQ Jam protocol, so every application-level byte the
Arduino and the host exchange appears here, decoded into named fields. The only
thing missing is USB's own framing, which tells you nothing about this project
that the device manager cannot.

For debugging DAQ Jam — a malformed frame, a CRC error, a handshake that never
completes, a packet-id gap, a device that keeps transmitting after the host went
away — this sees all of it.

## Why a proxy, and not a passive tap

A serial port is **exclusive**: exactly one process may hold COM6. So a sniffer
cannot quietly watch a port the host has already opened. Instead the sniffer
holds the real port and offers the host a different endpoint:

```
   Arduino ── COM6 ──▶ sniffer ──▶ tcp://127.0.0.1:9001 ──▶ openDAQ host
                          │
                          └──▶ captures/  (decoded trace + raw bytes)
```

## Usage

Start the sniffer **first**, then add the device in the GUI as usual.

### Proxy mode (default — no drivers, works today)

```bash
python USB_sniffer/usb_sniffer.py --device COM6
```

While it runs, the discovered device is redirected through it automatically, so
there is nothing to type. To connect explicitly instead:

```
daqjam://tcp:127.0.0.1:9001
```

This works because the module's transport already accepts a `tcp:` form — the
same seam `fake_uno.py` uses for hardware-free testing.

**The capture ends with the session.** When the host closes the connection —
you remove the device in the GUI, or the GUI exits — the sniffer stops, prints
its summary, releases the port and removes its session file. So the port is
immediately free to connect to directly, and there is nothing to remember to
shut down. There is also nothing left to observe: the traffic it was watching
has stopped.

Pass `--stay` to keep it up across several sessions instead, capturing them all
into one file. That is useful for watching a reconnect, or a remove-and-re-add,
as a single trace.

### Pair mode (a genuine COMn on the host side)

If you want the host to see a real serial port rather than TCP, install a
virtual COM pair (com0com or similar), then:

```bash
python USB_sniffer/usb_sniffer.py --device COM6 --pair COM20
# GUI connects to the OTHER end of the pair, e.g.  daqjam://COM21
```

### Passive mode

```bash
python USB_sniffer/usb_sniffer.py --device COM6 --passive
```

Listens without ever writing. The device only answers an `INIT_REQUEST`, so
expect traffic only from a device left streaming by an earlier session — which
is exactly what this mode is good for: seeing what a board is still emitting
after its host went away.

### Options

| Option | Default | Notes |
|---|---|---|
| `--device` | *required* | the port the Arduino is on, e.g. `COM6` |
| `--baud` | 115200 | must match the sketch and the module |
| `--listen` | `127.0.0.1:9001` | proxy endpoint |
| `--pair` | — | pair mode instead of proxy |
| `--passive` | — | listen only, never write |
| `--out` | `USB_sniffer/captures` | capture directory |
| `--name` | a timestamp | capture file stem |
| `--quiet` | off | write the capture without echoing to the console |
| `--stay` | off | keep running after the host disconnects (proxy mode) |

The sniffer stops when the host closes the connection, or on Ctrl+C. Either
way a summary is printed and the files are closed.

## Adding the device while the sniffer runs

Just add the discovered device the way you always do. While the sniffer holds
the port it announces a session, and the module redirects the discovered entry
through the proxy, so the Add Device dialog shows:

```
Arduino Uno (COM6) [via USB sniffer]     daqjam://tcp:127.0.0.1:9001
```

Adding that streams normally, with every byte captured on the way past.
Typing `daqjam://COM6` by hand works too -- it is redirected the same way.

### How the redirect works

The sniffer writes a small session file while it runs:

```
%LOCALAPPDATA%\DAQJam\sniffer\COM6.session
    port=COM6
    endpoint=tcp://127.0.0.1:9001
    pid=25000
    started=2026-09-02T10:59:59Z
```

The module reads it during discovery and when creating a device, and **probes
the endpoint before trusting it**. A session file left behind by a sniffer that
was killed is therefore ignored rather than sending the device to an address
nobody is listening on: if the endpoint does not answer, discovery advertises
the real port as usual. On this machine a refused loopback connect takes about
two seconds, which is the upper bound on how long a stale file can slow
discovery down.

If announcing fails -- no writable `%LOCALAPPDATA%`, for instance -- the sniffer
says so in its banner, and then adding `daqjam://COM6` really does fail with
`cannot open \\.\COM6: Access is denied. (5)`. That is the sniffer holding the
port, working as designed; connect to the endpoint in the banner instead. The
module's error message names the sniffer as a likely holder rather than just
reporting "Access is denied".

## A BAD FRAME before the GUI starts is normal

```
[    0.005 <<] BAD FRAME: truncated COBS group
```

Expected, not a fault. The Arduino stays *subscribed* after a host disconnects --
a serial link gives it no way to notice the host went away -- so it keeps
transmitting. When the sniffer opens the port it lands mid-frame, and that
partial frame fails its CRC. The next delimiter resynchronises, which is exactly
what COBS framing is for.

You will typically see one or two of these, plus a `DAQJAM_DATA` reported as
`<no signal config seen yet: samples not decoded>` -- leftovers from the previous
session, before the new handshake establishes what the samples mean.

## What you get

Three files per capture:

| File | Contents |
|---|---|
| `<name>.txt` | the decoded, timestamped, directional trace |
| `<name>_device_to_host.bin` | byte-exact device→host stream |
| `<name>_host_to_device.bin` | byte-exact host→device stream |

The raw files matter more than they sound. A decoded trace is a *view*; if the
decoder is what you are debugging, you need the original bytes. The
device→host capture is byte-identical to what the module's own "Raw wire bytes"
dump produces, so it replays through the existing tool:

```bash
python dump_inspect.py USB_sniffer/captures/demo_device_to_host.bin
python dump_inspect.py USB_sniffer/captures/demo_device_to_host.bin --annotate -
```

### Sample trace

```
# DAQ Jam USB sniffer capture
# device    : COM6 @ 115200 baud
# mode      : proxy on tcp://127.0.0.1:9001
#
# ">>" host -> device      "<<" device -> host
#
[    0.005 <<] BAD FRAME: CRC mismatch: frame=0x1582 computed=0x9464
[    0.005 <<] DAQJAM_DATA
      <no signal config seen yet: samples not decoded>
[    4.026    ] host connected from 127.0.0.1:53090
[    4.042 >>] INIT_REQUEST
      (no payload)
[    4.058 <<] DAQJAM_DEVICE_INFO
      protocolVersion  = 2
      firmwareVersion  = 1.0.0
      model            = "Arduino Uno R3"
      serial           = (none reported; host uses the USB descriptor)
[    4.058 <<] DAQJAM_SIGNAL_CONFIG
      numericId        = 1
      name             = "AI0"
      sampleType       = 5 (UInt16)
      unit             = counts  (raw ADC counts)
      sampleRate       = 2000000/2000 Hz  (1000 S/s exact)
      range            = 0 .. 1023
      samplesPerPacket = 16
[    4.058 <<] INIT_DONE
[    4.058 >>] SUBSCRIBE_COMMAND
      signalId         = 1
[    4.073 <<] SUBSCRIBE_ACK
      signalId         = 1
[    4.089 <<] DAQJAM_DATA
      signalId=1 packetId=1 sampleCount=16
      samples          = 149 149 149 149 144 131 122 113 ...
```

Note the first two lines, captured **before the host even connected**: a bad
frame and an undecodable data packet. That is the Arduino still streaming from a
previous session, cut mid-frame — a real behaviour of this link, and the kind of
thing that is invisible without a sniffer. It is also why data packets seen
before a `DAQJAM_SIGNAL_CONFIG` are reported as undecodable rather than guessed
at: without the config the sample width is genuinely unknown.

The console echo shows every message except that it prints only every 50th data
packet, so the interesting messages are not buried. The file always has all of
them.

## Notes

- **Latency.** The proxy adds a relay hop. At this link's rates (~11.5 kB/s) that
  is not measurable in the data, but it is not zero — the sniffer is a debugging
  tool, not something to leave in a measurement path.
- **The Arduino is not reset** while the sniffer holds the port, because the
  sniffer opens it once and keeps it. So the DTR auto-reset happens when the
  *sniffer* starts, not when the host connects. That is usually what you want:
  the host's handshake is captured against an already-running sketch.
- **Only one host at a time**, and the sniffer returns to waiting when the host
  disconnects, so an add/remove/re-add cycle is captured in one file.

## Verified

Captured a live session between a real Arduino Uno on COM6 and the openDAQ
integration host, which passed every check while running through the proxy:

```
sniffer:  COM6 -> tcp://127.0.0.1:9001
host:     daqjam://tcp:127.0.0.1:9001   -> all integration checks passed
captured: demo.txt 10499 B, device_to_host 3436 B, host_to_device 44 B
```

The asymmetry is the protocol working as designed: the host sends only a handful
of tiny control frames (44 bytes total — two `INIT_REQUEST`s and two
`SUBSCRIBE_COMMAND`s) while the device streams continuously.

`test_sniffer_redirect.py` keeps this verified against a real board:

```
python USB_sniffer/test_sniffer_redirect.py     # skips if no board is present
```

It checks that a stale session file is ignored, that discovery advertises and
labels the proxy, that both the discovered entry and a hand-typed `daqjam://COM6`
stream through it, that the sniffer outlives a host that aborts its connection,
and that discovery returns to the real port once the sniffer stops. Each of
those checks corresponds to something that was once broken; the comments in the
file say which.
