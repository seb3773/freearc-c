# `cls-raw16` — Native 64-Bit Lossless 8/16-Bit TIFF / FITS / PNM-16 / Raw Heightmap Filter

Native 64-bit CLS v0.10 plugin powered by **Team CharLS** ([`team-charls/charls`](https://github.com/team-charls/charls), JPEG-LS ISO/IEC 14495-1 `NEAR=0`, BSD-3-Clause).

Compresses uncompressed **classic TIFF** (`II`/`MM`, 8/16-bit gray or RGB, single contiguous strip), **2D FITS** (`BITPIX=8`/`16`, signed big-endian handled via lossless `^ 0x8000` bias), **binary 16-bit PGM/PPM (`P5`/`P6`)**, and **headerless raw heightmaps / DEMs** (`.raw`, `.r16`, `.hgt`) while preserving all headers and metadata 100 % bit-exact.

## Options

Pass colon-separated options after `-mraw16:`:

| Option | Default | Description |
| :--- | :--- | :--- |
| `b=<size>` | `32m` | Streaming chunk size (`64k`..`256m`) |
| `tiff=0\|1` | `1` | Enable uncompressed TIFF detection |
| `fits=0\|1` | `1` | Enable 2D FITS detection |
| `pnm=0\|1` | `1` | Enable 16-bit PGM/PPM (`P5`/`P6`) detection |
| `verify=0\|1` | `1` | Verify bit-exact round-trip during compression (falls back to raw otherwise) |
| `raw=<W>x<H>` | — | Headerless raw image mode (e.g. `raw=1201x1201:bpp=16:be=1:signed=1` for SRTM `.hgt`) |
| `w=<W>`, `h=<H>` | `0` | Alternative width/height flags for raw mode |
| `bpp=8\|16` | `16` | Bits per sample in raw mode |
| `ch=1\|3` | `1` | Channels in raw mode (`1` = gray, `3` = RGB interleaved) |
| `be=0\|1` | `0` | Big-endian 16-bit samples in raw mode |
| `signed=0\|1` | `0` | Signed 16-bit samples in raw mode (`^ 0x8000` bijection) |

## Usage

```bash
arc a -cfg- -mraw16 scans.arc tiff_scans/
arc a -cfg- -mraw16:raw=1201x1201:be=1:signed=1 dem.arc N48E002.hgt
unarc x -cfg- -y -dpout/ scans.arc
```

## Notes

- **Container**: `R161` v1 framed stream with dual IEEE CRC-32 validation (payload CRC-32 checked *before* CharLS decodes, raw CRC-32 checked after).
- **Thread safety**: Fully stateless → `CLS_THREAD_SAFE = 1`.
- **License**: BSD-3-Clause (`cls/third_party/charls/LICENSE`).

