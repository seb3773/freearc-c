# cls-brunsli — Native 64-bit Lossless JPEG Filter for FreeArc-c (CLS v0.10)

Native, thread-safe (`CLS_THREAD_SAFE = 1`) **FreeArc CLS v0.10** plugin built directly on **Google Brunsli** (with **Brotli** metadata compression already vendored in `cls/third_party/`). Designed as a dedicated, lightweight, bit-exact **`$jpg` compressor/recompressor** — roughly **2×–3× faster** than PackJPG/Lepton while avoiding the larger footprint (~1.67 MB Win64) and unrelated codecs of `cls-precomp`.

---

## Key Features

- **Bit-exact JPEG recovery** (~20–22% lossless reduction on standard baseline & progressive JPEGs).
- **Streaming JPEG container scanner (`BRN1`)**:
  - Works seamlessly on single `.jpg` files, solid concatenated `$jpg` blocks (`-s`), or mixed files containing non-JPEG bytes, trailers, or EXIF/ICC metadata with embedded thumbnails (marker-length parser skips `APPn` segments cleanly).
  - Cross-chunk JPEG reassembly (`scan_jpeg_bounds`) handles JPEGs spanning read boundaries up to `128 MiB`.
  - Automatic `RAW` fallback when a JPEG is malformed, unsupported (e.g., 12-bit/arithmetic), fails encode-time verification, or does not shrink.
- **Full integrity checks**: IEEE CRC-32 per record + 64-bit raw byte count + full-stream CRC-32 in `BRN_REC_END` (`0xFF`). Rejects truncated, corrupted, or trailing-byte streams cleanly.
- **Self-describing**: `brotli=0|1` is recorded per JPEG record (`kFlagBrotli`), so extraction requires zero compression flags.
- **Fully cross-platform & thread-safe**: Linux `x86_64`, Windows `x64`, and Linux `ARM64` (`CLS_THREAD_SAFE = 1`, works under `-m4x4:brunsli`).

---

## Parameters

`arc a -mbrunsli[:options] archive.arc files...`

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=<size>` / `block=<size>` | `64k`..`256m` (`k`/`m`/`g`) | `16m` | Sliding scan window size in bytes |
| `min=<size>` | `64`..`16m` | `256` | Minimum JPEG byte size before attempting Brunsli recompression |
| `brotli=0\|1` / `brotli` / `nobrotli` | `0`, `1` | `1` | Compress JPEG APP/EXIF/COM metadata inside Brunsli (`0`/`nobrotli` keeps metadata raw for an outer `+lzma`/`+zstd` compressor) |
| `verify=0\|1` / `verify` / `noverify` | `0`, `1` | `1` | Encode-time roundtrip check (`BrunsliDecodeJpeg` + `WriteJpeg` + `memcmp`); falls back to `RAW` if not byte-identical |

---

## Usage Examples

```bash
# Standalone lossless JPEG compression (ideal for $jpg = brunsli)
arc a -mbrunsli photos.arc photos/

# Solid block with external metadata compression across many JPEGs
arc a -s -mbrunsli:nobrotli+lzma photos.arc photos/

# Multi-threaded 4x4 processing across large batches
arc a -mt4 -m4x4:b4m:brunsli photos.arc photos/

# Standard extraction (no compression options needed)
unarc x -y -dpout/ photos.arc
```

---

## When to Choose `cls-brunsli` vs `cls-precomp` vs Built-in `arc`

- **Use `cls-brunsli`** when you want a dedicated, fast, thread-safe (`4x4`-capable) `$jpg` filter with a much smaller binary footprint than `cls-precomp` (no `PackMP3`, `PackJPG`, `preflate`, `giflib`, or `bzip2`).
- **Use `cls-precomp`** if you want `packJPG` fallback on uncommon JPEGs (e.g. MJPG frames without DHT or tiny edge cases where `packJPG` gains ~1% more than Brunsli) or need multi-format precompression (ZIP/PNG/PDF/MP3/GIF/bz2).
- **Standalone vs `+lzma`**: with default `brotli=1`, a Brunsli stream is already entropy-coded (ANS + arithmetic/Brotli), so chaining `+lzma` after `-mbrunsli` adds virtually no extra gain unless JPEGs share large uncompressed metadata (`-mbrunsli:nobrotli+lzma`) or are mixed with non-JPEG data.

---

## License

- CLS wrapper (`cls-brunsli.cpp`): follows the FreeArc-c CLS wrapper license.
- Underlying codecs (`brunsli` and `brotli` in `cls/third_party/`): **MIT License** (`Google LLC`).

