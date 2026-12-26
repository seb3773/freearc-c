# cls-bitshuffle (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **Bitshuffle** (**kiyo-masui/bitshuffle**, MIT License) lossless bit/byte-plane transposition filter for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

Designed as a preprocessor before `zstd`, `lzma`, `lzav`, or `zpaq` on typed numeric arrays (float32/float64 tensors, scientific telemetry, sensor/PCM streams), turning slowly varying exponents/MSBs into long zero/constant runs with ~0.0004% framing overhead and byte-exact reversibility on arbitrary sizes.

- **Windows x64 / Linux x86_64**: SSE2 accelerated (`cls-bitshuffle.dll` / `.so`)
- **Linux ARM64**: NEON accelerated (`cls-bitshuffle.so`)
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (supports `4x4:bitshuffle`)
- **Integrity boundary**: `BSHF` v1 validates the header magic/version/range (`b=` `64k`–`16m`, default memory `3`/`3` MiB) but carries no payload checksum — rely on the FreeArc archive-level file CRC-32.

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-bitshuffle.so`
- `cls/build/win64/cls-bitshuffle.dll`
- `cls/build/linux-arm64/cls-bitshuffle.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `e=` / `elem=` / `<n>` | `1`–`64` | `4` | Element width in bytes (`2`=int16, `4`=float32/int32, `8`=float64/int64) |
| `b=` | `64k`–`16m` | `1m` | Streaming chunk size |

## Usage Examples

```bash
# Float32 / Int32 arrays followed by Zstd
arc a -mbitshuffle:e=4+zstd:l=9 dataset.arc floats.bin

# Float64 / Int64 telemetry followed by LZMA or LZ4
arc a -mbitshuffle:e=8+lzma:64m telemetry.arc samples.bin

# Parallel 4x4 pipeline
arc a -mt4 -m4x4:b1m:bitshuffle:e=4+zstd:6 archive.arc folder/

# Extract (cls-bitshuffle + downstream codec beside unarc / unarc.dll)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

