# cls-bcm (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **BCM** (BWT + Context Mixing by Ilya Muravyov, Apache-2.0, with `libsais` by Ilya Grebnov) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-bcm.dll` (self-contained, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-bcm.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (zero global state; supports `4x4:bcm`)
- **Format compatible** with standard `.bcm` streams (`BCM!` magic + per-stream CRC-32)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-bcm.so`
- `cls/build/win64/cls-bcm.dll`
- `cls/build/linux-arm64/cls-bcm.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=` / `<n>` | `64k`–`64m` (or `1`–`64` MiB) | `16m` | BWT block size (`b=16m`, `b=64k`, or bare `32` for 32 MiB; capped at `64m` to bound decompression memory to `321 MiB`) |

## Usage Examples

```bash
# Default 16 MiB BWT + CM (no arc.ini needed)
arc a -mbcm archive.arc folder/

# 32 MiB block size for large text/logs/XML
arc a -mbcm:b=32m archive.arc folder/

# Multi-threaded 4x4 + BCM
arc a -mt4 -m4x4:b4m:bcm:b=4m archive.arc folder/

# Extract (cls-bcm beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

