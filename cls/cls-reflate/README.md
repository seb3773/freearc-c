# cls-reflate (64-bit CLS v0.10 — Windows x64 & Linux)

Lightweight native streaming **DEFLATE / ZLIB / GZIP / ZIP / PNG IDAT** lossless pre-expander ("reflate") for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), built on **zlib-turbo v1.2.3** (based on **zlib v1.4**, zlib License, compiled with `-DNO_TURBO_OPT`) + **libdeflate v1.24** (MIT License).

Scans incoming asset streams for uncompressed containers holding embedded DEFLATE streams (`.png` multi-`IDAT` images, `.zip` / `.apk` / `.docx` / `.jar` DEFLATE entries, `.gz` files, and `zlib` streams), inflates them on the fly so `srep` + `lzma` / `zstd` / `zpaq` can deduplicate and compress them globally, and encodes minimal recompression metadata + sparse RLE-XOR patch (0 bytes on exact matches) for **100% bit-exact** original container reconstruction.

- **Windows x64**: `cls-reflate.dll` (self-contained, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-reflate.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:reflate`)
- **Integrity boundary**: `REC_LITERAL` and `REC_DEFLATE` records carry no outer plugin CRC-32 (gzip/zlib/PNG CRC/Adler checks run at compress time only; decode relies on structural validation and the FreeArc archive-level file CRC-32). Discard partial output on negative return.

For full in-process `precomp` workflows (JPEG `Brunsli`/`PackJPG`, MP3 `PackMP3`, GIF, bzip2, PDF/zlib, etc.), see [`cls-precomp`](../cls-precomp/).

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-reflate.so`
- `cls/build/win64/cls-reflate.dll`
- `cls/build/linux-arm64/cls-reflate.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=` | `256k`–`64m` (or `1`–`64` MiB) | `8m` | Streaming scan buffer window |
| `png` / `nopng` | flag | `png` | Enable/disable PNG `IDAT` stream expansion |
| `zip` / `nozip` | flag | `zip` | Enable/disable ZIP local-header Method-8 expansion |
| `gzip` / `nogzip` | flag | `gzip` | Enable/disable GZIP member expansion |
| `zlib` / `nozlib` | flag | `zlib` | Enable/disable ZLIB stream scanning |
| `fast` / `default` / `max` | preset | `default` | Number of zlib/libdeflate presets probed for 0-byte match |

## Usage Examples

```bash
# Expand embedded ZIP/PNG/GZIP/ZLIB then deduplicate + LZMA
arc a -mreflate+srep+lzma assets.arc game_assets/

# Pair reflate with Zstd or ZPAQ
arc a -mreflate+zstd:l=15 docs_and_pngs.arc folder/
arc a -mreflate+srep+zpaq:4 archive.arc folder/

# Extract (cls-reflate reconstructs exact bit-for-bit original ZIP/PNG/GZIP)
unarc x assets.arc -dpout/
```

See [arc.ini](arc.ini) for `[Compression methods]` aliases and [../../CLS_64BITS.md](../../CLS_64BITS.md) for deployment details.

