# cls-webp (64-bit CLS v0.10 — Windows x64 & Linux)

Native streaming **lossless image container & VP8L compressor** (`WBPL`) for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), powered by [**`webmproject/libwebp`**](https://github.com/webmproject/libwebp) (`v1.6.0`, BSD-3-Clause, compiled strictly lossless-only without lossy VP8/YUV code, with runtime SSE2/SSE4.1/AVX2 on x86_64 and NEON on ARM64).

Scans solid streams for uncompressed **24/32-bit BMP** and **24/32-bit TGA** images (or processes headerless raw textures via `raw=<w>x<h>,<fmt>`), preserves every BMP/TGA header, bitfield mask, ICC/gap/footer metadata, and non-image byte verbatim (`100% bit-exact`, `exact=1` including RGB bytes under zero-alpha pixels), and automatically falls back to literal passthrough on incompressible textures.

- **Windows x64**: `cls-webp.dll` (pure C, zero external runtime DLLs beyond OS `KERNEL32`/`msvcrt`)
- **Linux x86_64 / ARM64**: `cls-webp.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (`WEBP_USE_THREAD` mutex/SRWLOCK guards, safe with `4x4:webp`)

---

## When to Use `cls-webp` vs Built-in `arc -m9`

`cls-webp` is a specialist lossless compressor aimed at **complex natural / photo-like textures and raw 24/32-bit images** (BMP, uncompressed TGA, raw RGBA/BGRA buffers), rather than an all-purpose replacement for `arc -m9`:

- **Complex textures & photo-like 24/32-bit images (BMP / TGA / RGBA)**:
  - VP8L spatial predictors, cross-color transform, subtract-green, color cache, and multi-group Huffman coding consistently outperform general-purpose `mm+grzip/lzma` (`-m9`).
  - Reference BMP 24-bit measurements against `arc -m9` / `nbx`:
    - `plasma.bmp` (`3.15 MiB`): `arc -m9` = `1,877,816 B` -> WebP-LL = `1,703,212 B` (**-9.3%**)
    - `wizard.bmp` (`925 KiB`): `arc -m9` = `75,176 B` -> WebP-LL = `66,008 B` (**-12.2%**)
- **Important limitation (flat graphics & synthetic gradients)**:
  - On flat vector-style graphics, low-color UI art, or clean synthetic gradients (`logo.bmp`, `swirl.bmp`), built-in `arc -m9` (`mm+grzip/lzma`) remains smaller (`21,882 B` vs `23,112 B` on `logo.bmp`; `50,804 B` vs `68,694 B` on `swirl.bmp`).
  - Pair `cls-webp` with custom `--groups` routing under `-nobitexact` to target photo/texture directories or raw image assets selectively, while keeping all headers and trailing metadata **100% bit-exact** (just as `cls-wavpack` does for WAV/AIFF).

---

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-webp.so`
- `cls/build/win64/cls-webp.dll`
- `cls/build/linux-arm64/cls-webp.so`

---

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` / `z=` | `0`–`9` *(or bare `0`–`9`)* | `6` | `WebPConfigLosslessPreset` effort (`0` fastest .. `9` best / `m=6, q=100`) |
| `fast` / `default` / `high` / `max` | flag | `default` (`6`) | Preset shorthands (`fast`=`2`, `default`=`6`, `high`=`8`, `max`/`best`=`9`) |
| `q=` | `0`–`100` | preset (`75`) | Fine-tune VP8L lossless effort (`quality`) |
| `m=` | `0`–`6` | preset (`4`) | Fine-tune compression method trade-off |
| `hint=` | `default`, `photo`, `picture`, `graph` | `default` | Image characteristic hint passed to `VP8LEncodeImage` |
| `b=` | `256k`–`128m` *(or `1`–`128` MiB)* | `16m` | Solid container scan window buffer |
| `min=` | `64`–`1m` bytes | `1024` | Minimum image pixel payload before invoking VP8L |
| `bmp` / `nobmp` | flag | `bmp` | Enable/disable 24/32-bit BMP (`BM`) container detection |
| `tga` / `notga` | flag | `tga` | Enable/disable 24/32-bit uncompressed TGA container detection |
| `raw=` | `<w>x<h>,<bgr\|bgra\|rgb\|rgba>` | off | Treat entire stream as headerless raw image frames |

> **Bit-exactness & integrity notes:** `exact = 1` is always enforced so RGB bytes under zero-alpha pixels remain unmodified. 24-bit BMP scanlines with non-zero alignment pad bytes, compressed BMPs (`BI_RLE8`/`BI_RLE4`), non-standard `BI_BITFIELDS` masks, and right-to-left TGA files are passed through verbatim via literal records. Transformed `REC_IMAGE` records carry a CRC-32; literal header/non-image spans are not checksummed by the plugin and rely on the FreeArc archive-level file CRC-32. Aliases: `ultra` (= `max`/`best`), `pic` (= `picture`), and `bgr24`/`bgra32`/`rgb24`/`rgba32` in `raw=`.

---

## Usage Examples

```bash
# 1. Compress texture/BMP/TGA folder bit-exactly with default WebP-LL (no arc.ini needed)
arc a -mwebp textures.arc textures/

# 2. Maximum VP8L effort (preset 9, photo hint)
arc a -mwebp:max:hint=photo photos.arc photos_bmp/

# 3. Parallel 4x4 processing across textures
arc a -mt4 -m4x4:b16m:webp:high pack.arc game_textures/

# 4. Headerless 1024x1024 RGBA raw texture frames
arc a -mwebp:raw=1024x1024,rgba:max raw_tex.arc atlas.rgba

# 5. Extract & verify (100% bit-exact BMP/TGA headers & metadata)
unarc t textures.arc
unarc x textures.arc -dpout/
```

See [arc.ini](arc.ini) for `[Compression methods]` aliases and [../../CLS_64BITS.md](../../CLS_64BITS.md) for deployment details.
