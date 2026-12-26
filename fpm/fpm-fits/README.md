# `fpm-fits` — FITS / FITS.GZ Astronomy Header & HDU Cataloger

Internal **FPM** plugin (`FPM_CAP_HOOK | FPM_CAP_PRE_ADD`) with **zero CFITSIO dependency** and zero runtime `-lz` dependency (uses the shared [`fpm/common/gzip_stream.h`](../common/gzip_stream.h) helper backed by vendored `cls/third_party/zlib` inflate).

Reads 80-character FITS cards in 2880-byte blocks HDU by HDU without loading pixel arrays (`fseeko` on plain files).

## Extracted Fields (per HDU)

- `index`, `xtension` (`PRIMARY`, `IMAGE`, `BINTABLE`, `TABLE`, ...), `bitpix`, `naxis`, `dims[]`, `data_bytes` (`NAXIS=0` cleanly yields `0`).
- `object`, `date_obs`, `instrume`, `telescop`, `exptime`, `filter`, `extname` (proper handling of single-quoted `'...'` strings with `''` escapes and `/` inline comments).
- `hint_cls`: recommends `raw16 (cls-raw16)` for 2D `BITPIX=8/16` images, `bitshuffle / pco` for floating-point rasters (`-32/-64`), and `lzma / zstd` for tables.

## `.fits.gz` Behavior

- Default (`gz_all=0`): inflates only the primary header (HDU 0) and stops immediately without decompressing pixels (`gz_header_only: true`).
- `gz_all=1`: streams through subsequent HDUs up to `max_gz_mb` (default `256` MiB).

## Options

| Option | Default | Description |
|---|---|---|
| `out=<path>\|none\|-` | `<archive>.fitscat.jsonl` | JSONL output path (honors `--checksum-stem`); `none`/`-` logs summary only |
| `gz_all=0\|1` | `0` | On `.fits.gz`, `0` reads HDU 0 only; `1` streams all HDUs up to `max_gz_mb` |
| `max_gz_mb=<N>` | `256` | Decompression cap per `.fits.gz` when `gz_all=1` |
| `dry_run=0\|1` | `0` | Analyze before archiving and stop cleanly (`rc=0`) |

## Usage

```bash
arc a --fpm=fits:dry_run=1 obs.arc ./fits_data
arc a --fpm=fits:gz_all=1,out=catalog.fitscat.jsonl obs.arc ./fits_data
arc l --fpm=fits obs.arc   # LIST mode: extension + size only (hdus=[], gzip=null)
```

