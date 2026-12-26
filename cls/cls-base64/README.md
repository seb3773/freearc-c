# cls-base64 (64-bit CLS v0.10 — Windows x64 & Linux)

Lightweight native streaming **structural Base64 lossless pre-decoder** (`B64P`) for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), accelerated by [`aklomp/base64`](https://github.com/aklomp/base64) (`BSD-2-Clause`: AVX2 / SSSE3 / SSE4.1 / AVX / AVX512 runtime dispatch on x86_64 and NEON64 on ARM64, plus portable 32/64-bit fallback).

Scans incoming text or mixed asset streams (`XML`, `JSON`, `HTML`, `SVG`, `TMX`, `PEM`, game saves) for embedded Base64 blocks, decodes them to raw binary before downstream compression, and records compact formatting metadata (`wrap` width, `LF`/`CRLF`, constant line indentation, URL-safe `-_`, `=` padding, JSON `\/` escaping, and non-canonical trailing pad bits) plus a strict re-encoding self-check so extraction is **100% bit-for-bit identical**.

- **Windows x64**: `cls-base64.dll` (self-contained, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-base64.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:base64`)
- **Integrity boundary**: `B64P` v1 checks magic, version, record lengths, EOF, and trailing bytes (with compress-time re-encode self-verification), but stores no decoded-payload checksum — rely on the FreeArc archive-level file CRC-32.

---

## When `cls-base64` Helps (and When It Does Not)

Base64 encodes 3 raw bytes into 4 ASCII characters (expanding size by +33.3%, so decoding shrinks raw input by **-25%**). However, understanding **what lies inside** the Base64 determines the real final compression gain:

| Payload inside Base64 | Typical real gain | Why |
|---|---|---|
| **ZLIB / GZIP / PNG** (`data:image/png;base64,`, Tiled `.tmx`, saved states) paired with **`cls-reflate`** | **-20% to -96%** | [`cls-reflate`](../cls-reflate/) cannot see DEFLATE streams while ASCII-armored in Base64. `base64+reflate+srep+lzma` decodes the Base64 first, inflates the DEFLATE streams, and deduplicates/compresses globally. |
| **Compressible binary structs / meshes / floats / repeated chunks**, especially **76-char line-wrapped XML/PEM** or shifted `mod 3` offsets | **-65% to -92%** | Byte-level fields (`int32`, `float32`, tile tables) and shifted copies (`0/+1/+2` offset `mod 3`) are scrambled across 6-bit Base64 character boundaries and chopped by `\r\n` + indentation. Decoding restores exact byte alignment for `lzma` and `srep`. |
| **Already-compressed or random/encrypted blobs** (hashes, keys, WebP/Zstd/JPEG blobs, raw TLS certs) | **0.1% – 3%** final size *(2×–22× faster encoding/decoding)* | Good entropy coders (`lzma`, `zstd`, `ppmd`) already pack 64 equiprobable Base64 characters close to 6 bits/char (~75% of text size). Decoding cuts downstream CPU work by 25%+ (and prevents PPMd from modeling binary as text), though final compressed size drops little unless `srep`/`reflate` can match the underlying bytes. |

> **Recommended usage:** Always target structured/text/web/save files via `arc.groups` or explicit `-m` chains (`base64+reflate+srep+lzma` or `base64+srep+lzma`) rather than running blindly on already-compressed media or raw binary streams. Note also the pipeline order: put `base64` **first**, before `reflate`, `srep`, and `lzma`/`zstd`/`ppmd`.

---

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-base64.so`
- `cls/build/win64/cls-base64.dll`
- `cls/build/linux-arm64/cls-base64.so`

---

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=` | `256k`–`64m` (or `1`–`64` MiB) | `8m` | Streaming scan buffer window |
| `min=` / `m=` | `32`–`65536` | `128` | Minimum clean Base64 run length (chars) before decoding |
| `url` / `nourl` | flag | `url` | Enable/disable RFC 4648 URL-safe (`-_`) Base64 detection |
| `wrap` / `nowrap` | flag | `wrap` | Enable/disable multi-line (`\n` / `\r\n` + constant indent) detection |
| `strict` / `relaxed` | flag | `strict` | `strict` requires multi-class `[A-Z][a-z][0-9]` entropy & higher distinct-char diversity (prevents false positives on smooth pixel gradients / URLs / hex); `relaxed` lowers diversity threshold for sparse all-zero binary buffers inside pure XML/JSON |

---

## Usage Examples

```bash
# 1. XML / HTML / TMX / SVG / savegames with embedded zlib or PNG assets (recommended combo)
arc a -mbase64+reflate+srep+lzma saves.arc game_saves/

# 2. Structured binary JSON/XML assets with Zstd or LZMA
arc a -mbase64+srep+lzma assets.arc gltf_and_xml/
arc a -mbase64:min=64+zstd:l=15 web_bundle.arc public_html/

# 3. Parallel multi-thread chunk processing
arc a -mt4 -m4x4:b8m:base64+reflate+zstd:l=9 bundle.arc saves/

# 4. Route only XML/JSON/HTML/SVG files to base64+reflate while keeping -nobitexact for everything else
# custom.groups:
#   $web_b64 *.xml *.json *.html *.svg *.tmx *.resx
#   $default *
arc a -nobitexact --groups=custom.groups \
    -m '$web_b64=base64+reflate+srep+lzma/lzma' \
    project.arc project_dir/

# 5. Extract & verify (cls-base64 reconstructs exact byte-for-byte original formatting)
unarc t saves.arc
unarc x saves.arc -dpout/
```

See [arc.ini](arc.ini) for `[Compression methods]` aliases and [../../CLS_64BITS.md](../../CLS_64BITS.md) for deployment details.

