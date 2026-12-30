# cls-wlz4

Ultra-lightweight **FreeArc-c CLS v0.11** plugin wrapping **WLZ4** (multi-window, byte-aligned LZ4-class codec) from **[icodywu/WZIP](https://github.com/icodywu/WZIP)** v1.3.0 (commit `51865d5`, BSD-2-Clause License, Yingquan (Cody) Wu).

Vendored sources live in [`cls/third_party/wlz4/`](../third_party/wlz4/) (`WLZ4.c`, `WLZ4.h`, `Memry.h`, `LICENSE`, `NOTICE`) — pure C, zero external dependencies.

## Why `cls-wlz4`

- **Match-length-dependent sliding windows**: 256 B (length 3), 128 B / 32 KiB (lengths 4–5), 32 KiB / 8 MiB (length 6+) — reaching near-`zstd:9` compression ratios while decoding near LZ4 speeds (~1.5–2.7 GB/s checked on x86-64).
- **Safe bounds-checked decoding**: uses `WLZ_Decompress()` only (never `WLZ_Decompress_Trusted()`), wrapped inside a hardened `WLZ1` v1 container with dual IEEE 802.3 CRC-32 per record (single raw CRC pass via `cls_crc32_combine`), incremental 256 KiB payload reads, `REC_RAW` fallback when incompressible, and strict trailing-data rejection after `REC_END`.
- **Tiny self-contained binary**: single C file + `WLZ4.c` (`CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 13`, `CLS_PROBE = -2`).

## Options

| Option | Values | Default | Description |
|---|---|---|---|
| `l=` | `-2`..`12`, `fast`, `lazy` *(or first-token shortcut `fast`, `lazy`, `-2`..`-1`, `0`..`12`, `l0`..`l12`)* | `6` | `-2`: fast (`WLZ_Compress_Fast`), `-1`: lazy (`WLZ_Compress`), `0`..`7`: hash chains + far 8 MiB window, `8`..`12`: optimal parsing |
| `b=` | `64k`..`64m` | `8m` | Streaming block size (8 MiB matches WLZ4's maximum far window) |

## Examples

```sh
# Default balanced mode (level 6, 8 MiB blocks)
arc a -cfg- -mwlz4 archive.arc data/

# Optimal parsing for write-once read-many archives (~2.7 GB/s decode on code)
arc a -cfg- -mwlz4:l=12:b=8m archive.arc data/

# Fast mode or parallel 4x4 framing
arc a -cfg- -mwlz4:fast archive.arc data/
arc a -cfg- -m4x4:b4m:t4:wlz4:l=6 archive.arc data/
```

## Build

```sh
make -C cls linux   # cls/build/linux/cls-wlz4.so
make -C cls win64   # cls/build/win64/cls-wlz4.dll
make -C cls arm64   # cls/build/linux-arm64/cls-wlz4.so
```

## Credits

- **WLZ4**: Yingquan (Cody) Wu, [icodywu/WZIP](https://github.com/icodywu/WZIP) v1.3.0 (`BSD-2-Clause`, see [`cls/third_party/wlz4/LICENSE`](../third_party/wlz4/LICENSE) and [`NOTICE`](../third_party/wlz4/NOTICE); portions derived from LZ4 by Yann Collet, `BSD-2-Clause`).

