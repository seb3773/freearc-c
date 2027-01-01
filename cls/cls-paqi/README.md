# cls-paqi

FreeArc-c 64-bit CLS v0.11 plugin wrapping a pinned, stripped core of
[`baiango/paqi`](https://github.com/baiango/paqi) (`MIT-0`, commit
`cc92e36216d67e7f84a2c48d8c4965aff37002a6`).

## Strictly Bit-Exact Scope

`cls-paqi` **only** compresses image formats that can be restored **100%
byte-for-byte identical** to the original input file:

- **Baseline JPEG** (`.jpg`): 8-bit, 1 or 3 components (4:2:0 / 4:2:2 / 4:4:4)
  via DCT-coefficient transcoding (`paqi::jpeg::transcode` / `restore`).
  Scan re-encoding and round-trip equality are verified before emitting `REC_JPEG`.
- **Uncompressed BMP** (`.bmp`): 24-bit BGR and 32-bit BGRA (`BI_RGB`,
  top-down or bottom-up, exact header/gap/trailer preserved, row stride padding
  must be `0x00`).
- **Binary Netpbm PPM** (`.ppm`): `P6`, `maxval = 255`, exact ASCII header preserved.
- **Uncompressed TGA** (`.tga`): 24-bit BGR and 32-bit BGRA (exact-size EOF match,
  optional v2 `TRUEVISION-XFILE.\0` footer preserved).

**Intentionally NOT re-encoded (stored verbatim as `REC_RAW`):**
- **PNG, TIFF, WebP, GIF, AVIF, JXL** — `paqi` operates on decoded pixels and
  does not preserve original compressed container bytes.
- **Progressive / CMYK / arithmetic-coded / multi-scan / >8-bit JPEG**.
- **RLE / indexed / bitfields BMP**, BMPs with non-zero row padding bytes,
  16-bit images, grayscale/1-channel pixel images, `width < 2` or `height < 2`,
  and images exceeding 64 Mpx.
- Any input where the encoded record (including framing) is not strictly smaller
  than `REC_RAW`, or where `verify=1` detects any byte mismatch.

## Options

```text
-mpaqi[:mode=auto|jpeg|pix][:verify=0|1][:max=1m..256m]
```

| Option | Default | Description |
|---|---|---|
| `mode` | `auto` | `auto` (JPEG + BMP/PPM/TGA), `jpeg` (baseline JPEG only), or `pix` (BMP/PPM/TGA only). |
| `verify` | `1` | Re-decode and verify exact byte-for-byte equality on encode for pixel formats (JPEG always verifies). |
| `max` | `64m` | Maximum single-record input buffer size (`1m`..`256m`). |

## Properties & Limits

- **Stream format**: `PAQI` v1 framing with dual CRC-32 (raw + compressed),
  bounded lengths, `REC_END` sentinel, and trailing-garbage rejection.
- **Solid blocks**: Supported. Scans between recognized JPEG/BMP/PPM headers and
  flushes non-matching spans verbatim as `REC_RAW` chunks (up to 1 MiB each).
  TGA is only matched on an exact-size EOF boundary to avoid false positives.
- **Thread safety**: `CLS_THREAD_SAFE = 1` (pure Rust, zero global mutable state).
- **Zero `image` crate dependency**: Vendored core only depends on `libm` + `crc32fast`.
- **Upstream note**: Upstream `paqi` evolves its internal `.paq` bitstream across
  rounds; `cls-paqi` pins commit `cc92e36216d67e7f84a2c48d8c4965aff37002a6` inside
  `cls/third_party/paqi/`.
- **Performance trade-off**: Typically ~3–6 MB/s single-threaded on modern CPUs,
  achieving strong lossless ratios on synthetic/UI/screenshot raw pixels
  (BMP/PPM/TGA) and baseline JPEGs.

