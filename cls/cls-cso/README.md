# `cls-cso` — Native 64-Bit Lossless CSO v1/v2 & ZSO Precompressor

Native 64-bit CLS v0.10 precompressor for **PSP / PS2 compressed ISO images** (**CSO v1** raw Deflate, **CSO v2** mixed Deflate/LZ4, and **ZSO v1** LZ4).

Unfolds all independent compressed sectors into one contiguous uncompressed ISO stream plus compact reconstruction metadata so downstream compressors (`srep+lzma`, `zstd`, `zpaq`) can exploit global and cross-ISO redundancy. Reuses the already-vendored `preflate` (`cls/third_party/xtool/preflate`) and `lz4` (`cls/third_party/lz4`) sources directly — zero `libuv` / `zopfli` bloat.

## Options

Pass colon-separated options after `-mcso:`:

| Option | Default | Description |
| :--- | :--- | :--- |
| `b=<size>` | `128m` | Streaming chunk size (`64k`..`512m`) |
| `cso=0\|1` | `1` | Enable CSO v1 / v2 (`CISO`) detection |
| `zso=0\|1` | `1` | Enable ZSO v1 (`ZISO`) detection |
| `lz4=0\|1` | `1` | Unfold LZ4 blocks matching `LZ4_compress_default` / `LZ4_HC` (otherwise kept raw) |
| `verify=0\|1` | `1` | Verify exact round-trip per container during compression |

## Usage

```bash
arc a -cfg- -mcso+srep+lzma:max psp_games.arc isos/
unarc x -cfg- -y -dpout/ psp_games.arc
```

## Notes

- **Container**: `CSO1` v1 framed stream with dual IEEE CRC-32 (`pay_crc` verified *before* decoding, `raw_crc` after).
- **100 % bit-exact**: Preserves the original 24-byte header, index table, alignment padding (`index_shift`), and exact Deflate/LZ4 block bytes (falling back to verbatim raw slot on any non-reproducible block).
- **Thread safety**: Fully stateless → `CLS_THREAD_SAFE = 1`.

