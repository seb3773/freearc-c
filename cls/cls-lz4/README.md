# cls-lz4 (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **LZ4** (`lz4frame` streaming, **LZ4 v1.11.1**, BSD-2-Clause License) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-lz4.dll` (zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-lz4.so` (zero external `.so` dependencies)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-lz4.so`
- `cls/build/win64/cls-lz4.dll`
- `cls/build/linux-arm64/cls-lz4.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `m=` | `default`, `hc` *(or bare `fast`/`default`/`hc`, `mdefault`/`mhc`)* | `default` | Compression mode (fast LZ4 vs LZ4-HC) |
| `l=` | `1`–`12` | `0` (fast); `9` when `hc` is used without `l=` | Compression level (`>=2` automatically enables HC) |
| `b=` | `64k`, `256k`, `1m`, `4m` | `4m` (`2m` est. mem) | LZ4 frame max block size (exact values only; others rejected with `-7`) |

*(The `=` sign is optional: `hc`, `mhc`, `mdefault`, `l9`, `b4m` work identically. `CLS_THREAD_SAFE = 1`; legacy v0.10, `CLS_PROBE = -2`.)*

## Usage Examples

Place `cls-lz4.so` (Linux) or `cls-lz4.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Direct fast LZ4 (no arc.ini needed)
arc a -mlz4 archive.arc folder/

# LZ4 High-Compression level 9 with 4 MiB blocks
arc a -mlz4:m=hc:l=9:b=4m archive.arc folder/

# Multi-threaded 4x4 + LZ4-HC or long-range REP + LZ4
arc a -m4x4:lz4:hc:l=9 archive.arc folder/
arc a -mrep:512m+lz4:hc:l=12 archive.arc folder/

# Extract (cls-lz4 beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

