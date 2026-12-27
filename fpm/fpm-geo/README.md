# `fpm-geo` — TIFF / BigTIFF / GeoTIFF IFD & GeoKeys Cataloger

Internal **FPM** plugin (`FPM_CAP_HOOK | FPM_CAP_PRE_ADD`) with **zero external dependencies** (no `libtiff`, no `libgeotiff`, no `GDAL`).

Reads only TIFF/BigTIFF IFD tables and metadata tag payloads via 64-bit `fseeko`/`_fseeki64` — **never loads pixel strips or tiles**. Plain TIFFs without GeoKeys are still cataloged with dimensions, bands, bit depths, sample format, tiling, and compression. `cls-raw16` remains the compression codec for eligible classic TIFF rasters.

## Supported Formats & Extensions

- Classic **TIFF v42** (`II` little-endian and `MM` big-endian)
- **BigTIFF v43** (`II`/`MM`, `offsetsize=8`, 64-bit entry counts and offsets)
- Extensions: `.tif`, `.tiff`, `.geotiff`, `.gtiff`, `.btf`, `.ovr` (deliberately excludes TIFF-derived camera RAW formats such as `.dng`, `.cr2`, `.nef`, `.arw`)

## Extracted Fields (per IFD)

- Geometry & layout: `index`, `overview` (`NewSubfileType & 1`), `width`, `height`, `bands` (`SamplesPerPixel`), `bits[]` (`BitsPerSample`), `sample_format[]` (`339`), `compression` + `compression_name` (`259`), `photometric` (`262`), `planar_config` (`284`), `tiled`, `tile_width`/`tile_height` (`322`/`323`), `rows_per_strip` (`278`), `strip_count` (`StripOffsets` count).
- Georeferencing:
  - `geokeys` (`34735` + `34736` + `34737`): `count`, `model_type` (`1024`), `raster_type` (`1025`), `geog_epsg` (`2048`), `proj_epsg` (`3072`), `vert_epsg` (`4096`), `gt_citation` (`1026`), `geog_citation` (`2049`), `pcs_citation` (`3073`), `double_param_count`, and `double_keys` (map of numeric GeoKey IDs referencing `GeoDoubleParamsTag 34736`).
  - `bbox` (`[min_x, min_y, max_x, max_y]`) + `bbox_source`: `"tiepoint+scale"` (`33922` + `33550`, honoring `PixelIsArea` vs `PixelIsPoint` and positive north-up `Sy`), `"transform"` (`34264`, 4x4 affine matrix), `"multi_tiepoint"`, or `"none"`.
  - `nodata` (`GDAL_NODATA`, tag `42113`).
- `hint_cls`: aligned with `cls-raw16` scope — recommends `raw16 (cls-raw16)` only for uncompressed, single-strip, chunky, 8/16-bit integer 1/3-band classic TIFF; points compressed TIFFs to `already compressed (<codec>)`, float rasters to `bitshuffle / pco`, and BigTIFF or tiled/multi-strip TIFFs to `bitshuffle / zstd`.

## Hardening

- Visited IFD offset set prevents cyclic IFD loops.
- Bounded reads: `max_ifds` (default `64`, max `4096`), `4096` entries per IFD, `1 MiB` max tag payload, strict `file_size` bounds checks.
- Heap-allocated per-instance state (zero `__cxa_atexit` global destructors).

## Options

| Option | Default | Description |
|---|---|---|
| `out=<path>\|none\|-` | `<archive>.geocat.jsonl` | JSONL output path (honors `--checksum-stem`); `none`/`-` logs summary only |
| `max_ifds=<N>` | `64` | Maximum IFDs walked per file (`1..4096`) |
| `dry_run=0\|1` | `0` | Analyze before archiving and stop cleanly (`rc=0`) |

## Usage

```bash
arc a --fpm=geo:dry_run=1 scenes.arc ./rasters
arc a --fpm=geo:out=catalog.geocat.jsonl scenes.arc ./rasters
arc l --fpm=geo scenes.arc   # LIST mode: extension + size only (ifds=[], bigtiff/geotiff/endian=null)
```
