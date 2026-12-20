# `cls-packpnm` — Native 64-Bit Lossless BMP / PNM Filter

Native 64-bit CLS v0.10 plugin wrapping [`packjpg/packPNM`](https://github.com/packjpg/packPNM) (LGPL-3.0) for lossless compression of uncompressed **BMP** (`BI_RGB` / `BI_BITFIELDS`), **PPM (`P6`)**, **PGM (`P5`)**, and **PBM (`P4`)** images.

> **Note:** Radiance HDR support is intentionally disabled because upstream notes RLE HDR reconstruction is not guaranteed bit-exact.

## Options

Pass colon-separated options after `-mpackpnm:`:

| Option | Default | Description |
| :--- | :--- | :--- |
| `b=<size>` | `16m` | Streaming chunk size (`64k`..`256m`) |
| `min=<size>` | `256` | Minimum image size to attempt packPNM (`64`..`16m`) |
| `bmp=0\|1` | `1` | Enable BMP detection and compression |
| `pnm=0\|1` | `1` | Enable binary PNM (`P4`/`P5`/`P6`) detection and compression |
| `verify=0\|1` | `1` | Verify bit-exact round-trip during compression (falls back to raw otherwise) |

Any image that fails verification or does not shrink (for example, highly structured 1-bit PBM) automatically falls back to a raw literal record.

## Usage

```bash
arc a -cfg- -mpackpnm+lzma:max images.arc photos_bmp/
arc a -cfg- -mpackpnm:bmp=1:pnm=0+zstd:19 bmps.arc assets/
unarc x -cfg- -y -dpout/ images.arc
```

## Notes

- **Container**: `PPN1` v1 framed stream with per-record and full-stream IEEE CRC-32 validation.
- **Thread safety**: Reports `CLS_THREAD_SAFE = 0` because upstream `packPNM` uses global mutable state; FreeArc-c serializes calls safely.
- **License**: LGPL-3.0 (`cls/third_party/packpnm/LICENSE`).

