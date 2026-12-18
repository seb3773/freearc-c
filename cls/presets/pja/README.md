# PJA Preset (`arc.ini` External Compressor)

[**PJA**](https://github.com/YadeWira/PJA) is an MIT-licensed lossless recompressor for **JPEG** (baseline, progressive, arithmetic-coded, 12-bit, lossless JPEG, MPO stereo pairs, abbreviated JPEGs), **JPEG-LS**, and **JPEG 2000** (`jp2` / `j2k` / `jpx` / `mj2` / `htj2k`).

For ordinary baseline/progressive `$jpg` collections where encoding/decoding speed and portable 3-platform in-process streaming matter most, prefer the bundled native plugin [`cls-brunsli`](../../cls-brunsli/) (or [`cls-precomp`](../../cls-precomp/)). Use this `[External compressor:pja]` preset when you specifically need:
- Slightly higher JPEG compression ratio (or **12-bit / arithmetic / lossless JPEG** support that Brunsli/PackJPG reject), or
- **JPEG-LS** / **JPEG 2000** handling via the standalone `pja` / `pja.exe` CLI binary.

## Configuration Details

Look at [arc.ini](arc.ini):
- `solid = 0`: Forces one file per block because the `pja` CLI processes individual image files (not concatenated solid streams).
- `packedfile = $$arcpackedfile$$.pja`: Necessary because `pja x` refuses any input file that does not carry a `.pja` extension.
- **Default `header = 1`** (no `header = 0`): When an archive mixes images and other files, `pja a` exits `1` on non-image inputs; `header = 1` tells FreeArc-c to store those blocks raw automatically instead of aborting.
- **`{options}` only on `packcmd`**: `pja x` rejects pack-only flags such as `--no-verify`.

## Usage Examples

Place `pja` (or `pja.exe` on Windows) beside `arc` / `unarc` / `unarc.dll` (or in `PATH`) and include the `[External compressor:pja]` section in your `arc.ini`:

```bash
# Compress a folder of JPEGs / JPEG-LS / JPEG 2000 (non-images fall back cleanly to raw)
arc a -mpja photos.arc photos/

# Forward PJA CLI flags (FreeArc prepends '-' to each colon-separated option):
# e.g. `-no-verify` -> `--no-verify`, `-threads=4` -> `--threads=4`, `-cpu=avx2` -> `--cpu=avx2`
arc a -mpja:-threads=4:-no-verify photos.arc photos/

# Extract (requires arc.ini + pja / pja.exe beside unarc / unarc.dll or in PATH)
unarc x photos.arc -dpout/
```

