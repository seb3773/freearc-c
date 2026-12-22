# `cls-glza` — Native 64-Bit GLZA Grammar Compressor

Native 64-bit CLS v0.10 plugin wrapping Kennon Conrad's **GLZA** grammar compressor (`Copyright 2014–2026`, Apache-2.0) from [`kidq330/GLZA`](https://github.com/kidq330/GLZA).

GLZA excels on text, source code, JSON/XML, and structured records where it achieves strong ratio with **fast decompression and low decode RAM** (compression is slower than LZ codecs).

## Options

Pass colon-separated options after `-mglza:`:

| Option | Default | Description |
| :--- | :--- | :--- |
| `b=<size>` | `4m` | Block size (`4k`..`256m`) |
| `r=<mb>` | `0` (auto) | Compression RAM budget in MB (`0` = upstream `40 MB + 250×size`, capped at `2 GiB + 6×size`, ~`1.09 GiB` at default `b=4m`; explicit minimum ≈ `4.1×size`). Decoding uses ~`3×b + 16 MiB`. |
| `x` / `x=0\|1` | `0` | Extreme compression mode (`fast_mode = 0`) |
| `d=0\|1` | `1` | Delta transformation for strided binary data |
| `l=0\|1` | `1` | Capital letter lock transform for text |
| `c=0\|1\|2` | `0` | Capital encoding (`0` = auto, `1` = force, `2` = disable) |
| `m=0\|1\|2` | `2` | Selective MTF dictionary coding (`0` = off, `1` = on, `2` = auto) |
| `w=0\|1` | `1` | First-cycle word-only grammar search |
| `p=<float>` | auto | Profit ratio weighting power (`0.0`..`10.0`) |
| `o=<float>` | `0.0` | Order model blend (`0.0`..`1.0`) |

## Usage

```bash
arc a -cfg- -mglza archive.arc docs/
arc a -cfg- -mglza:x:b=8m archive_x.arc src/
unarc x -cfg- -y -dpout/ archive.arc
```

## Notes

- **Container**: `GLZ1` v1 framed stream with **dual IEEE CRC-32** verification — payload CRC-32 is verified *before* calling `GLZAdecode`, and raw CRC-32 is verified on output. Incompressible chunks fall back to raw literal records automatically.
- **Thread safety**: Reports `CLS_THREAD_SAFE = 0` (GLZA uses global mutable state); decoding always runs single-threaded (`two_threads = 0`).
- **License**: Apache-2.0 (`cls/third_party/glza/LICENSE`).

