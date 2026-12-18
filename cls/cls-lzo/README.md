# cls-lzo (64-bit CLS v0.10 — Windows x64, Linux x86_64 & ARM64)

Native 64-bit **LZO 2.10** (`lzo1`, `lzo1a`, `lzo1b`, `lzo1c`, `lzo1f`, `lzo1x`, `lzo1y`, `lzo1z`, `lzo2a`) CLS v0.10 plugin for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), built directly on Markus Oberhumer's official [LZO 2.10](http://www.oberhumer.com/opensource/lzo/) C source (GPL-2.0-or-later).

- **All 9 LZO algorithm families & levels** matching legacy `cls-lzo` parameters (`b=`, `a=`, `l=`).
- **Hardened streaming container (`LZOC` v1)**: self-describing per-block algorithm ID (no compression options needed at extraction time), `RAW` incompressible block fallback, IEEE CRC-32 checks on both compressed and uncompressed block payloads, full-stream total-bytes + CRC-32 verification at EOS, and trailing-byte rejection.
- **Bounds-checked decoding everywhere**: uses upstream `*_decompress_safe` for `lzo1b`–`lzo2a`, plus dedicated overrun/lookbehind-checked `cls_lzo1_decompress_safe` and `cls_lzo1a_decompress_safe` for `lzo1` and `lzo1a`.
- **Thread-safe (`CLS_THREAD_SAFE = 1`)**: zero mutable globals, heap-allocated per-stream work memory, compatible with `-m4x4:lzo` and multi-block parallel extraction.
- **Cross-platform**: Linux `x86_64`, Windows `x64`, and Linux `ARM64` (`make -C cls all-platforms`).

> [!NOTE]
> `cls-lzo` recreates the historical `cls-lzo` compressor family for legacy compatibility and ultra-fast decompression speed. On general archives where maximum compression ratio or balanced modern speed matters more, built-in `lzma` / `tor` or [`cls-lz4`](../cls-lz4/) / [`cls-zstd`](../cls-zstd/) typically outperform LZO.
> Also note that `cls-lzo` uses its own hardened `LZOC` framing (`CLS` v0.10 streaming), not raw legacy Windows `cls-lzo.dll` blocks.

---

## Parameters

`arc a -mlzo[:options] archive.arc files...`

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=<size>` / `block=<size>` / `b<size>` | `4k`..`256m` (`k`/`kb`/`m`/`mb`/`g`/`gb`) | `32mb` | Maximum input block size per compressed LZO chunk |
| `a=<algorithm>` / `<algorithm>` | `lzo1`, `lzo1a`, `lzo1b`, `lzo1c`, `lzo1f`, `lzo1x`, `lzo1y`, `lzo1z`, `lzo2a` | `lzo1x` | LZO algorithm variant |
| `l=<level>` / `l<level>` | Algorithm-dependent (see table below) | `1` (`999` for `lzo1z` / `lzo2a`) | Compression level |

### Supported Algorithms & Levels

| Algorithm (`a=`) | Valid Levels (`l=`) | Default when `l=` omitted |
|---|---|---|
| `lzo1` | `1`, `99` | `1` |
| `lzo1a` | `1`, `99` | `1` |
| `lzo1b` | `1`, `2`, `3`, `4`, `5`, `6`, `7`, `8`, `9`, `99`, `999` | `1` |
| `lzo1c` | `1`, `2`, `3`, `4`, `5`, `6`, `7`, `8`, `9`, `99`, `999` | `1` |
| `lzo1f` | `1`, `999` | `1` |
| `lzo1x` *(default)* | `1`, `11`, `12`, `15`, `999` | `1` |
| `lzo1y` | `1`, `999` | `1` |
| `lzo1z` | `999` | `999` |
| `lzo2a` | `999` | `999` |

---

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-lzo.so`
- `cls/build/win64/cls-lzo.dll`
- `cls/build/linux-arm64/cls-lzo.so`

---

## Usage Examples

Place `cls-lzo.so` (Linux) or `cls-lzo.dll` (Windows x64) beside `arc` / `unarc` / `unarc.dll` (no `arc.ini` required):

```bash
# 1. Default LZO1X-1 with 32 MiB blocks
arc a -mlzo archive.arc files/

# 2. Legacy example syntax: 16 MiB blocks, LZO1C level 9
arc a -mlzo:b16mb:a=lzo1c:l=9 archive.arc files/

# 3. High-compression LZO1X-999 or LZO2A-999 (l=999 auto-selected for lzo1z/lzo2a)
arc a -mlzo:a=lzo1x:l=999 archive_1x999.arc files/
arc a -mlzo:a=lzo2a archive_2a.arc files/

# 4. Multi-core 4x4 processing
arc a -mt4 -m4x4:b4m:lzo:a=lzo1x:l=15 archive_mt.arc files/

# 5. Extract & verify (no options needed)
unarc t archive.arc
unarc x archive.arc -dpout/
```

