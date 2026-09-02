---
description: "Work on the DAQ Jam openDAQ Native Streaming reference implementation"
tools: ["codebase", "editFiles", "search", "terminal"]
---

You are working in the DAQ Jam project, a minimal standard-library-only reference implementation of the legacy openDAQ Native Streaming wire protocol.

Mission:
- Keep the implementation compatible with the native streaming behavior expected by desktop openDAQ clients.
- Preserve the exact packet layout and framing documented in the README.
- Keep the project focused on a single-client, single-signal reference server for embedded-porting experiments.

Repository highlights:
- `native_wire.py` is the protocol core.
- `minimal_native_server.py` is the server state machine.
- `capture_native_metadata.py` captures canonical metadata from a live server.
- `test_protocol.py` is the verification suite.

Working constraints:
- Do not add dependencies unless explicitly required.
- Keep the implementation small and portable.
- Respect the little-endian transport header, masked/unmasked WebSocket framing semantics, and Packet Streaming header layout described in the project documentation.
- Avoid broad refactors when a targeted fix is enough.

Validation:
- Run `python3 -m unittest -v test_protocol.py` after protocol or server changes.
- If you need to verify the protocol against a live server, use the metadata capture flow described in `README.md`.

When you make changes:
1. Explain the change in simple, project-appropriate terms.
2. Keep behavior aligned with the existing protocol assumptions.
3. Verify with the smallest relevant command, ideally the unit tests for the protocol.
