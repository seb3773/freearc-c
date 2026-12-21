# cls-minecraftw — FreeArc-c CLS v0.11 Minecraft World Region Precompressor

Native 64-bit C++17 CLS v0.11 plugin (`ClsMain` export only) that unfolds
Minecraft Java Edition Anvil / McRegion files (`.mca`, `.mcr`) into one
**Hilbert-curve-ordered** contiguous uncompressed NBT stream plus compact
reconstruction metadata — inspired by
[`ChaoticTrials/sbk`](https://github.com/ChaoticTrials/sbk) (MIT), but **100%
bit-exact lossless**.

Reuses already-vendored `preflate` (`Apache-2.0`) and `lz4` (`BSD-2-Clause`)
from `cls/third_party/` — zero new third-party dependencies.

## Features

- **100% bit-exact** round-trip: preserves the 8 KiB location + timestamp header,
  chunk compression headers/trailers (gzip, zlib, raw, Java `LZ4BlockOutputStream`
  type 4 from MC 24w04a+), sector padding, unreferenced gaps, and trailing bytes.
- **2D Hilbert curve reordering (`hilbert=1`)**: orders present chunks along the
  32×32 Hilbert curve (`xy_to_hilbert`) so adjacent terrain chunks sit next to
  each other in the solid stream for downstream `lzma` / `srep+lzma` / `zstd`.
- **Stream separation**: contiguous `data_stream` (uncompressed NBT) followed by
  `meta_stream` (chunk wrappers, `preflate` diffs, padding & gap metadata).
- **Hardened `MCW1` v1 framing**: dual CRC-32 verified *before* decoding,
  `256 KiB` bounded reads, per-chunk raw fallback, exact `-9` propagation,
  `CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 11`, and `CLS_PROBE`.

## Options

| Option | Default | Description |
|---|---|---|
| `b=` | `64m` | Chunk size (`64k..512m`) |
| `maxout=` | `256m` | Maximum decoded chunk size (`1m..512m`) |
| `hilbert=` | `1` | Reorder 32×32 chunks by Hilbert curve (`0\|1`) |
| `deflate=` | `1` | Unfold gzip (type 1) & zlib (type 2) chunks via `preflate` (`0\|1`) |
| `lz4=` | `1` | Unfold Java `LZ4BlockOutputStream` (type 4) chunks (`0\|1`) |
| `verify=` | `1` | Verify round-trip at encode and `raw_crc32` at decode (`0\|1`) |

## Usage

```bash
# Built as part of standard C/C++ plugins: make cls (or make -C cls all-platforms)
arc a -mminecraftw+lzma world.arc world/region/*.mca
arc a -mminecraftw+srep+lzma world_max.arc world/
```

