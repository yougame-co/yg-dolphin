# The match record, `.omr` (v0)

One match: what it was set up with, every input, and what the game's state hashed to along the way.
Any conformant build of the same profile can run it again and compare.

All integers are big-endian. Frame numbers are the game's own (`brawl-pplus@0` starts at 120).

```
"OMR0"
then chunks: tag (4 ASCII) | length (u32) | payload
```

Readers skip tags they don't know. `ENDS` is always last.

| Tag    | Payload |
| ------ | ------- |
| `HEAD` | UTF-8 lines `key=value\n`, each key once: `contract` (`omc-0`), `profile`, `mode`, `fingerprint` (hex), `build`, and anything else a build wants to note |
| `SETP` | the profile's setup record, byte for byte |
| `STRT` | u64: L1 of the state before the first frame |
| `INPT` | first_frame u32, frames u32, bytes_per_port u16, n_ports u8, the port numbers (u8 each, ascending); then for each port: length u32, packed rows (one per frame) |
| `HASH` | u32 frame, u64 L1, repeated, ascending |
| `PROF` | optional, every frame: first_frame u32, frames u32, n_columns u16; per column: bytes u16, name length u8, name; then length u32, packed rows |
| `RSLT` | final_frame u32, final L1 u64, input hash u64, n_ports u8; per port: port u8, placement u8, stocks u8, damage u32 (raw float bits) |
| `ENDS` | u64: XXH3-64 of every byte before this chunk's tag |

**Input hash:** XXH3-64 over the unpacked inputs from the first frame to the final one, frame by
frame, ports ascending within a frame.

**Engine release:** Live sessions with a known release include `engine_release` in
`HEAD`. Older files without this key have an unknown release. Watch compares it
separately from the gameplay fingerprint and display build name. The conformance
harness can still compare recordings across builds.

**Pause rule:** `no_pause` in `HEAD` says which rule a `brawl-pplus@0` match really used, written once
at its start: `1` when pausing was off ([the shared-queue rule](INTEGRATE.md#brawl-p-cross-play-pause-rule)),
`0` for the normal pause. A player applies `1` only to a two-player `omc-0` recording of mode `1v1`. A
missing key or any other value plays with the normal pause. The inputs keep Start either way. The key is
local: receipts don't cover it, and the [shared copy](ARCHIVE.md) must not carry it.

## Packed rows

Rows are all the same width. XOR each row with the one before it (the first with zeros), join them,
then write tokens:

- `0x80 + n - 1`: n zero bytes, 1 to 128;
- `n - 1` (under 0x80): n literal bytes follow, 1 to 128.

Writers use a zero run wherever two or more zeros follow each other, always as long as possible; a
lone zero is a literal. So one input always packs to the same bytes.

For peer-signed publication see [the staging archive](ARCHIVE.md).
