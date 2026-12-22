# cls-decalpha

Minimal pure-C **DEC Alpha** (`BR` / `BSR`, opcodes `0x30` / `0x34`) branch-displacement filter for **FreeArc-c** (CLS v0.11).

Clean-room bijective transform: converts 21-bit signed PC-relative word displacements to absolute word targets relative to the stream offset so downstream LZ/entropy compressors (`lzma`, `zstd`, `srep`) compress Alpha ELF/COFF binaries better. Exact inverse restores every byte verbatim on any input.

## Options

`-mdecalpha[:b=16m]+lzma`

| Option | Default | Description |
| :--- | :--- | :--- |
| `b` | `16m` | Streaming block size (`64k`..`256m`) |

## Notes

- Container `ALP1` v1, dual CRC-32, `CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 13` (`STREAMING | BLOCK_SAFE | DETERMINISTIC`), `CLS_PROBE = -2`.
- Pure C99, zero external dependencies.

