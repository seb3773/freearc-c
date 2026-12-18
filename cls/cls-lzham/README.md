# cls-lzham

Native 64-bit CLS v0.10 streaming **LZHAM** (`richgel999/lzham_codec_devel` v1.1,
Public Domain / MIT) plugin for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`,
`libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

> [!NOTE]
> **Historical parity vs modern alternatives:** `cls-lzham` is provided primarily
> for historical parity with legacy `cls-lzham` workflows and fast LZMA-class
> binary decompression (`~110 MiB/s` vs `~46-60 MiB/s` for LZMA/LZMA2 on
> binaries). For new archives, **`cls-zstd`** (usually `2-3x` faster
> decompression and smaller/faster on source/text) and **`cls-lzma2`** (higher
> compression ratio and faster parallel encoding) are generally stronger modern
> choices (see benchmarks below).

## Features

- Self-contained C++03 source (`cls/third_party/lzham/`), zero external DLLs
- Full 64-bit support (`x86_64`, `ARM64`, `Win64`), dictionary up to `d=29` (512 MiB)
- Thread-safe (`CLS_THREAD_SAFE = 1`): compatible with `4x4:lzham`
- Self-describing `LZH1` 12-byte stream header (stores `dict_log2`,
  `table_update_rate`, and Adler-32 check flags so decompression needs no extra
  parameters)
- Strict malformed-stream checks (rejects truncated inputs, Adler-32 bit flips,
  out-of-range headers, and trailing bytes after end-of-stream)

## Measured Comparison

Measured on Linux x86_64 (`code12m.bin` = 4.90 MiB C/C++ sources, `bin10m.bin`
= 10.00 MiB compiled ELF/shared binaries):

| Method | `code12m.bin` size | Encode | Decode | `bin10m.bin` size | Encode | Decode |
|---|---:|---:|---:|---:|---:|---:|
| `cls-lzma2:l=9` | 315,884 B | 5.9 MiB/s | 228.6 MiB/s | 3,381,257 B | 4.8 MiB/s | 46.3 MiB/s |
| `arc -mlzma` (normal:16m) | 329,265 B | 7.1 MiB/s | 216.2 MiB/s | 3,425,398 B | 3.8 MiB/s | 58.9 MiB/s |
| `lzham -m4 -x -d24` | 329,223 B | 0.8 MiB/s | 217.6 MiB/s | 3,496,773 B | 0.9 MiB/s | 107.2 MiB/s |
| `lzham -m4 -d24` | 327,529 B | 2.4 MiB/s | 256.6 MiB/s | 3,548,876 B | 2.1 MiB/s | 113.4 MiB/s |
| `cls-zstd:l=22` | 322,281 B | 4.4 MiB/s | 732.9 MiB/s | 3,633,602 B | 1.6 MiB/s | 268.9 MiB/s |

## Parameters

Parameters use `:` / `,` separators (case-insensitive, optional leading `-`):

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` / `l` | `0`..`4` or `fastest`..`uber` | `4` (`uber`) | Compression level (`0` fastest .. `4` uber; bare `0..4` also accepted) |
| `d=` / `d` | `15`..`29` or `32k`..`512m` | `24` (16 MiB) | Dictionary log2 bits (`d24` = 16 MiB, `d26` = 64 MiB, `d29` = 512 MiB) or byte size rounded up to power of 2 |
| `u=` / `u` | `0`..`20` | `0` (8) | Huffman/table update rate (`2` highest ratio/slower decode, `8` default, `20` fastest decode) |
| `t=` / `t` | `0`..`64` or `auto` / `-1` | `0` | Extra helper threads per stream (`0` recommended under `4x4:lzham`) |
| `x` / `x=<N>` | flag or `2`..`8` | off | Extreme parsing (slightly better ratio, much slower encode; optional max arrivals `2..8`) |
| `fb=` / `fb` | `8`..`258` | `0` (auto) | Match finder fast-bytes limit |
| `det` | flag | off | Deterministic multi-threaded output |
| `tradeoff` | flag | off | Allow slower decompression for higher ratio |
| `lowmem` | flag | off | Low-memory match finder |
| `nocheck` / `c` | flag | off | Skip Adler-32 verification (both at compress flag write or decompress override) |

## Usage

Copy `cls-lzham.so` (Linux) or `cls-lzham.dll` (Win64) beside `arc` / `unarc` /
`unarc.dll`. No `arc.ini` is required:

```bash
arc a -cfg- -mlzham archive.arc data/
arc a -cfg- -mlzham:d26:l4:u8:t4 archive.arc game_files/
arc a -cfg- -msrep+lzham:d24:l3 archive.arc pack_data/
unarc x -cfg- -dpout/ archive.arc
```

Optional presets are provided in [`arc.ini`](arc.ini) (`lzhamfast`, `lzham`,
`lzham64m`, `lzhammax`, `srep_lzham`).

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-lzham.so`
- `cls/build/win64/cls-lzham.dll`
- `cls/build/linux-arm64/cls-lzham.so`

