# cls-lzav (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **LZAV** (**avaneev/lzav v7.0**, MIT License) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), featuring chunked streaming with raw fallback on incompressible blocks.

- **Windows x64**: `cls-lzav.dll` (self-contained, pure C, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-lzav.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:lzav`)
- **Integrity**: Container format **v2** (`LZAV\x02`) embeds per-block IEEE CRC-32 (`raw_crc32` + `comp_crc32` for compressed blocks, `raw_crc32` for stored blocks), verified before decompression and output; legacy **v1** (`LZAV\x01`) streams remain supported on decompression.

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-lzav.so`
- `cls/build/win64/cls-lzav.dll`
- `cls/build/linux-arm64/cls-lzav.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `m=` / `l=` | `m=default`, `m=hi` *(or bare `fast`/`default`/`hi`/`max`, `l=1`/`l=2`)* | `default` | Fast `lzav_compress_default` vs higher-ratio `lzav_compress_hi` |
| `b=` | `64k`–`64m` (or `1`–`64` MiB) | `4m` | Streaming chunk size |

## Usage Examples

```bash
# Default ultra-fast LZAV (no arc.ini needed)
arc a -mlzav archive.arc folder/

# Higher ratio LZAV with 8 MiB chunks
arc a -mlzav:hi:b=8m archive.arc folder/

# Multi-threaded 4x4 + LZAV
arc a -mt4 -m4x4:b4m:lzav:hi archive.arc folder/

# Extract (cls-lzav beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

