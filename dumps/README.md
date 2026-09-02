# Dumps

Default landing place for stream dumps written by the `daqjam` device
(`daqjam://COM6`). Point its `DumpPath` property here, e.g. `dumps\run1.bin`.

Three formats, chosen with `DumpFormat`:

- **Raw wire bytes** (`.bin`) — the exact device-to-host byte stream, captured
  before decoding. Replayable and the only thing that can diagnose a framing or
  CRC fault. Read it back with `python dump_inspect.py dumps/run1.bin`.
- **CSV samples** (`.csv`) — decoded `tick,value` rows with a metadata header.
  The ticks are the same domain ticks the signal was published with, so a CSV
  dump and an openDAQ reader agree sample for sample.
- **Annotated packets** (`.txt`) — one record per message with the transport
  header decoded and the payload broken into named fields, so packet structure
  and metadata are visible on opening the file. Render the same view from an
  existing `.bin` with `python dump_inspect.py dumps/run1.bin --annotate -`.

`DumpPath` accepts a **directory** (a timestamped file is created inside it), a
file path, or nothing at all (a timestamped file in the host process's working
directory). Missing parent directories are created, and forward slashes work.
The absolute path actually opened is always reported in the read-only
`DumpFilePath` property.
