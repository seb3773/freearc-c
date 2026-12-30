# fpm-exif

Zero-dependency FreeArc Plugin Module (FPM) that catalogs and audits photo metadata (**JPEG**, **PNG**, **TIFF**, **WebP**, **GIF**) into a sidecar JSONL or CSV file without decoding pixels, modifying source files, or requiring `libexif`.

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_PRE_ADD`
- **Stages**: `PRE_ADD` (supports `dry_run=1` before writing an archive), `ADD` (deduped after `PRE_ADD`; on `m`/`M`, host emits FPM before `unlink`), and `LIST` (emits `path`, `size`, `status="no_source"` when `disk_path` is empty).
- **Bounded 64-bit seeking**: never loads full image files into RAM.
  - **JPEG**: parses `SOF0`/`SOF1`/`SOF2` dimensions, the first `APP1` `"Exif\0\0"` TIFF block (`<= 65,533 B`), `APP1` XMP (`http://ns.adobe.com/xap/1.0/` / `xmp/extension/`), `APP2` `ICC_PROFILE`, `COM` comments, and removable `APP1..APP13`/`APP15` byte totals (leaving `APP0` JFIF and `APP14` Adobe CMYK color transform uncounted), stopping at `SOS`/`EOI`.
  - **PNG**: reads `IHDR` dimensions and `eXIf`, `iCCP`, `tEXt`, `zTXt`, `iTXt` (distinguishing `XML:com.adobe.xmp`), and `tIME`, skipping `IDAT` and unknown chunks via seek so metadata placed **after `IDAT`** is still found.
  - **TIFF**: reads classic TIFF v42 (`II` LE / `MM` BE) via bounded positional seeks, supporting `IFD0` located at the end of large files.
  - **WebP**: parses `RIFF`/`WEBP` `VP8X`/`VP8 `/`VP8L` dimensions, `EXIF` (with or without optional `"Exif\0\0"` prefix), `XMP `, `ICCP`, and animation (`VP8X`/`ANIM`) flags via 64-bit even-padded chunk seeks.
  - **GIF**: reads `GIF87a`/`GIF89a` dimensions, `0x21 0xFE` Comment Extensions, `NETSCAPE2.0`/`ANIMEXTS1.0` animation loop flags (`has_anim=true`, excluded from `metadata_bytes`), and non-loop Application Extensions, skipping image LZW sub-blocks via seek.
- **Privacy by default**:
  - `gps=0` (default) records `gps_present=true` when a `GPSInfoIFDPointer` is present, **without** writing coordinates. Pass `gps=1` explicitly to decode `gps_lat`, `gps_lon`, `gps_alt`, `gps_date`, `gps_time`.
  - `IFD1` thumbnails are only flagged via the 4-byte `next_ifd` pointer (`has_thumb=true`) and are never read or exported. Camera serial numbers, owner names, and `MakerNote` are never read or exported.
  - **Read-only audit**: never strips or alters source images in place. Use `list=<path>` to export `@listfile`-ready paths for external tools (`exiftool`, `mat2`, `jpegtran`, `oxipng`), or `fail=gps|meta` to abort `PRE_ADD` before writing an archive.
- **Hardening**: visited-IFD cycle detection, max `256` entries per IFD, max depth `4`, max `65,536` GIF blocks/sub-blocks, ASCII strings truncated to `128` chars, `den == 0` / `NaN` / range checks for GPS, sentinel date filtering (`0000:00:00 00:00:00`), skips directories and symlinks, atomic temp+`fsync`/`_commit`+rename writes, heap-allocated per-instance state (zero `__cxa_atexit` global destructors).
- **Scope**: HEIC/HEIF/AVIF (ISO-BMFF `iinf`/`iloc`), exposure/ISO/focal/lens tags, thumbnail extraction, and destructive metadata stripping are intentionally outside scope.

## Usage

```bash
# Default JSONL catalog next to the archive (gps=0)
arc a --fpm=exif photos.arc ./Photos

# Dry-run catalog without creating any archive (with GPS coordinates)
arc a --fpm=exif:dry_run=1,gps=1,out=catalog.exif.jsonl photos.arc ./Photos

# Privacy audit: abort before archiving if any GPS tag is found, export images with metadata
arc a --fpm=exif:fail=gps,list=to_clean.lst photos.arc ./Photos

# CSV output honoring --checksum-stem
arc a --checksum-stem --fpm=exif:fmt=csv photos.arc ./Photos

# LIST mode (no source disk required -> status="no_source")
arc l --fpm=exif photos.arc
```

## Extracted Tags (v1)

- `Make` (`0x010F`), `Model` (`0x0110`), `Orientation` (`0x0112`, `1..8`)
- `DateTimeOriginal` (`0x9003`), `DateTimeDigitized` (`0x9004`), `DateTime` (`0x0132`)
- `ExifIFDPointer` (`0x8769`), `GPSInfoIFDPointer` (`0x8825`, coordinates only when `gps=1`)
- Dimensions: `SOF`/`IHDR` preferred when present, `PixelX/YDimension` (`0xA002`/`0xA003`) or `ImageWidth`/`ImageLength` (`0x0100`/`0x0101`) fallback; when both exist and differ, `exif_width`/`exif_height` are emitted alongside `width`/`height`. Raw dimensions are kept separate from `Orientation`.

## Options

| Option | Default | Description |
|---|---|---|
| `gps=0\|1` | `0` | Decode and write GPS coordinates/altitude/date/time when present. |
| `out=<path>\|none\|-` | `<archive>.exif.jsonl` (or `.csv`) | Explicit output path, or `none`/`-` for log summary only. |
| `list=<path>` | *(none)* | Write newline-separated relative paths of images containing removable metadata (EXIF/XMP/ICC/comment/thumb/GPS). |
| `fail=off\|gps\|meta` | `off` | Abort `PRE_ADD` (`FPM_ACTION_ABORT`) before writing an archive if GPS or any removable metadata is detected. |
| `stem=1\|0` | *(`--checksum-stem`)* | Strip `.arc`/`.sfx`/`.run`/`.exe`/`.bin` from default output basename. |
| `maxread=<size>` | `256k` | Maximum metadata bytes read per file (`1k..16m`). |
| `fmt=jsonl\|csv` | `jsonl` | Output format (`jsonl` includes a trailing `summary` line). |
| `thumb=0` | `0` | Documentary option; thumbnails are excluded in v1 (`thumb=1` rejected). |
| `dry_run=0\|1` | `0` | Stop cleanly (`rc=0`) in `PRE_ADD` without writing any archive. |
| `soft=1\|0` | `1` | Warn instead of failing on sidecar I/O errors; corrupt images always record `status="error"`. |

## Build

```bash
make -C fpm exif win64
```

Outputs: `fpm/build/linux/fpm-exif.so` and `fpm/build/win64/fpm-exif.dll`.

