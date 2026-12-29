# cls-misa77 (64-bit CLS v0.11 — Windows x64 & Linux)

Native in-process **"write-once, read-many"** LZ77 / LZ+Entropy compressor for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

Wraps vendored **[welcome-to-the-sunny-side/misa77](https://github.com/welcome-to-the-sunny-side/misa77)** v0.9.1 (commit `5769bd9b08d8c76e9ce9dfc1b4c2b111d9d81ef6`, MIT License), targeting extreme single-threaded decompression throughput (~2–3× faster than `zstd` at comparable ratios, ~2× faster than `lz4` at pure LZ levels) with constant compression memory and bounds-checked safe decoding.

- **Pre-1.0 format note**: upstream `misa77` marks its bitstream unstable prior to 1.0; this plugin pins commit `5769bd9b` inside a hardened, versioned **`M771` v1** container (12 B header CRC-32, 20 B record headers with dual IEEE CRC-32, incremental 256 KiB reader, `REC_RAW` fallback, trailing-data rejection).
- **Zero core impact**: compiled independently in `cls/Makefile` with runtime SSE2/AVX2 dispatch on x86-64 (SSE2 object strictly linked before AVX2 without LTO to prevent `SIGILL` on older CPUs), NEON on ARM64, and hand-written `.S` decode kernels on Linux x86-64 and ARM64 ELF targets (safe C++ decode paths on Win64 MinGW PE/COFF).
- **Thread-safe**: `CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 13` (streaming, block-safe, deterministic), `CLS_PROBE = -2`, zero mutable globals, single exported symbol `ClsMain`.

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-misa77.so`
- `cls/build/win64/cls-misa77.dll`
- `cls/build/linux-arm64/cls-misa77.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` | `1`–`6`, `11`–`13` *(or first-token shortcut `1`..`13` / `l1`..`l13`)* | `3` | `1`–`6`: pure LZ (fastest decode, `6` = heavy format); `11`–`13`: LZ + Entropy (`zstd`-class ratio, ~2–3× faster decode) |
| `b=` | `64k`–`64m` *(exact bytes or `k`/`m` suffix)* | `4m` | Streaming record size |

## Usage Examples

```bash
# Default fast pure-LZ mode (l=3, b=4m)
arc a -cfg- -mmisa77 assets.arc ./data

# Zstd-class ratio with ultra-fast decode (LZ + Entropy)
arc a -cfg- -mmisa77:l=11:b=8m assets.arc ./data
arc a -cfg- -mmisa77:13 assets.arc ./data

# Multi-threaded via 4x4
arc a -cfg- -mt4 -m4x4:b4m:misa77:l=11 assets.arc ./data

# Extract cleanly (cls-misa77 beside unarc / unarc.dll / arc.sfx)
unarc x -cfg- assets.arc -dp./out
```

See [arc.ini](arc.ini) for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS documentation.

