# 64-Bit CLS Plugins (`cls/`) — Windows x64 & Linux

Native **Compression Library Standard (CLS v0.10)** source plugins and external compressor presets designed for **FreeArc-c** (`arc`, `unarc`, `arc.sfx`, `libunarc.so`, `unarc.dll`, `arc.exe`, `unarc.exe`, `arc.sfx.exe`).

See [**`CLS_64BITS.md`**](../CLS_64BITS.md) for the full 64-bit CLS architecture explanation, Linux/Windows compilation guide, and custom plugin tutorial.

## Layout

| Folder | Kind | Targets | Description |
|---|---|---|---|
| [`common/`](common/) | Header-only C++11 | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | `cls_stdio_bridge.hpp` — 2-thread anti-deadlock `stdin`/`stdout` CLI-to-CLS wrapper |
| [`cls-zstd/`](cls-zstd/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming Zstandard v1.5.7 (`l=`, `ws=`, `hs=`, `cs=`, `strategy=`, `ldm`, `t=`) + `arc.ini` aliases |
| [`cls-lz4/`](cls-lz4/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming LZ4 v1.11.1 (`lz4frame`, `m=default\|hc`, `l=`, `b=`) + `arc.ini` aliases |
| [`cls-zpaq/`](cls-zpaq/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming ZPAQ (`libzpaq` v7.12, `0..5`, `b=`, `sha1`/`nosha1`, `x=`) + `arc.ini` aliases |
| [`cls-brotli/`](cls-brotli/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming Brotli v1.2.1 (`q=`, `w=`, `t`/`text`/`font`) + `arc.ini` aliases |
| [`cls-bzip3/`](cls-bzip3/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming BZip3 v1.5.5 (`BZ3v1`, `b=`, `l=`, `LGPL-3.0-or-later`) + `arc.ini` aliases |
| [`cls-lizard/`](cls-lizard/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming Lizard v1.0 (`LizardF`, `l=10..49`, `b=`, `indep`, `BSD-2-Clause`) + `arc.ini` aliases |
| [`cls-lzav/`](cls-lzav/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming LZAV v7.0 (`default`/`hi`, `b=`, raw fallback, `MIT`) + `arc.ini` aliases |
| [`cls-bcm/`](cls-bcm/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming BCM (`libsais` BWT + CM, `b=`, zero globals, `Apache-2.0`) + `arc.ini` aliases |
| [`cls-bitshuffle/`](cls-bitshuffle/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming Bitshuffle SSE2/NEON float/tensor preprocessor (`e=`, `b=`, `MIT`) + `arc.ini` |
| [`cls-reflate/`](cls-reflate/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming DEFLATE/ZLIB/GZIP/ZIP/PNG pre-expander (`zlib` + `libdeflate`, lossless) + `arc.ini` |
| [`cls-base64/`](cls-base64/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming structural Base64 pre-decoder (`aklomp/base64`, `b=`, `min=`, `url`/`wrap`/`relaxed`, lossless) + `arc.ini` |
| [`cls-uharc/`](cls-uharc/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Chunked UHARC 0.6b (`ALZ` `m1`–`m3`, `PPM-II` `mx`, `LZP` `mz`, `b=`, `md=`, `exe+`/`mm+`) + `arc.ini` |
| [`cls-wavpack/`](cls-wavpack/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming lossless audio via `libwavpack` (RIFF/RF64/BW64 WAV incl. IEEE float32, AIFF/AIFF-C, `raw=`, `f`/`d`/`h`/`hh`, `x=0..6`, `b=`) + `arc.ini` |
| [`cls-kanzi/`](cls-kanzi/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming `kanzi-cpp` v2.6.0 (`l=0..9`, `b=`, `t=`, `e=`, `check=0/32/64`, `skip`) + `arc.ini` |
| [`cls-nanozip/`](cls-nanozip/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | In-process NanoZip (`f`/`F`/`d`/`D`/`o`/`O`/`c`: `lzpf`, `lzhd`, `optimum1/2`, `CM`; `mem=`, `b=`, `NZPK` v1, OS mutex, MIT) + `arc.ini` |
| [`cls-precomp/`](cls-precomp/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | In-memory VFS `precomp-cpp` (`preflate`, `Brunsli`/`PackJPG`, `PackMP3`, `giflib`, `bzip2`; `PCPC` v1, OS mutex, Apache-2.0) + `arc.ini` |
| [`cls-xtool/`](cls-xtool/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Thread-safe C++17 `xtool` + `xtool-plugins` (`preflate`, `LZ4`/`LZ4F`, `Zstd`, `LZO1x`, `GDeflate`, `CRILAYLA`, `LZ4Dunia`, crypto, C++ parsers, `.ini` + `PrecompEXE` CLI, Oodle loader, `_PrecompFuncs` ABI; `XTPK` v1) + `arc.ini` |
| [`cls-zlib/`](cls-zlib/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming **zlib v1.4** (`l=0..9`, `m=1..9`, `w=8..15`, `s=`, zlib License) + `arc.ini` |
| [`cls-bsc/`](cls-bsc/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Block-sorting **libbsc v3.3.12** (`BWT` / `ST3`–`ST8`, `LZP`, `QLFC` `e=0..2`, `b=64k..128m`, `CLS_THREAD_SAFE = 1`, Apache-2.0) + `arc.ini` |
| [`cls-lzma2/`](cls-lzma2/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Parallel radix LZMA2 via **fast-lzma2 v1.0.1** (`l=1..10`, `high`, `ultra`, `d=`, `t=`, `ov=`, `strategy=`, `XXH32`, `CLS_THREAD_SAFE = 1`, BSD-3-Clause) + `arc.ini` |
| [`cls-webp/`](cls-webp/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming lossless image container & VP8L compressor via **libwebp v1.6.0** (`BMP`/`TGA`/`raw=`, `l=0..9`, `q=`, `m=`, `hint=`, `exact=1`, `CLS_THREAD_SAFE = 1`, BSD-3-Clause) + `arc.ini` |
| [`cls-unpackmp2/`](cls-unpackmp2/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming MP2 Layer II precompressor via C99 **unpackmp2** port by [`seb3773`](https://github.com/seb3773) (reconstructed from [`Shegorat/cls-unpackmp2`](https://github.com/Shegorat/cls-unpackmp2), `.um2` compatible, `fpb=1..65535`, `CLS_THREAD_SAFE = 1`, BSD-3-Clause) + `arc.ini` |
| [`cls-dds/`](cls-dds/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming DDS BC1–BC5 endpoint-delta & plane precompressor (`delta` default / `nodelta` / `bytesplit`, `b=`, `min=`, `bc1`–`bc5`, `raw=`, `DDSP` v1 CRC-32, `CLS_THREAD_SAFE = 1`, GPL-2.0) + `arc.ini` |
| [`cls-pcap/`](cls-pcap/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming Classic PCAP & PCAPNG precompressor (64-bit DoD timestamps, header/payload split, length grouping, adaptive transpose, `PCPP` v1 CRC-32, `CLS_THREAD_SAFE = 1`, GPL-2.0) + `arc.ini` |
| [`cls-lzham/`](cls-lzham/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming **LZHAM** (`lzham_codec_devel` v1.1, `l=0..4`, `d=15..29`, `u=0..20`, `t=`, `x`, `LZH1` self-describing header, `CLS_THREAD_SAFE = 1`, Public Domain / MIT) + `arc.ini` |
| [`cls-ecm/`](cls-ecm/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming **ECM** (Error Code Modeler by Neill Corlett; strips CD-ROM Mode 1 / Mode 2 Form 1 & 2 sync/EDC/ECC in O(1) memory with full-stream EDC verification, `CLS_THREAD_SAFE = 1`, GPL-3.0-or-later) + `arc.ini` |
| [`cls-brunsli/`](cls-brunsli/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Dedicated lossless **`$jpg` filter** via Google **Brunsli** (`brotli=0\|1`, `verify=0\|1`, `min=`, `b=`, streaming `BRN1` CRC-32 container, `CLS_THREAD_SAFE = 1`, MIT) + `arc.ini` |
| [`cls-balrogg/`](cls-balrogg/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | In-process lossless **`Ogg Vorbis` / `Opus` / `MP3` / `MOD` / `IT` / `S3M` / `XM`** recompressor via [`iczelia/balrogg`](https://github.com/iczelia/balrogg) (`l=1..20`, `b=`, `vorbis`/`opus`/`ogg`/`mp3`/`mod`/`it`, `BLG1` CRC-32 container, OS mutex, `GPL-3.0`) + `arc.ini` |
| [`cls-packpnm/`](cls-packpnm/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Lossless uncompressed **BMP / PPM (`P6`) / PGM (`P5`) / PBM (`P4`)** recompressor via [`packjpg/packPNM`](https://github.com/packjpg/packPNM) (HDR disabled; `b=`, `min=`, `bmp=`, `pnm=`, `verify=0\|1` raw fallback, `PPN1` v1 dual CRC-32, `CLS_THREAD_SAFE = 0`, `LGPL-3.0`) + `arc.ini` |
| [`cls-glza/`](cls-glza/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Pure-C **GLZA** grammar compressor (`Copyright 2014–2026` Kennon Conrad; `b=`, `r=`, `x`, `d=`, `l=`, `c=`, `m=`, `w=`, `p=`, `o=`, `GLZ1` v1 dual CRC-32, `CLS_THREAD_SAFE = 0`, `Apache-2.0`) + `arc.ini` |
| [`cls-raw16/`](cls-raw16/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Stateless lossless **JPEG-LS** (`team-charls/charls`, `NEAR=0`) for **8/16-bit TIFF, FITS, PGM/PPM-16 & raw heightmaps/DEMs** (`raw=WxH:bpp=16:be=1:signed=1`, `verify=0\|1`, `R161` v1 dual CRC-32, `CLS_THREAD_SAFE = 1`, `BSD-3-Clause`) + `arc.ini` |
| [`cls-cso/`](cls-cso/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Stateless lossless **CSO v1/v2 & ZSO v1** precompressor (reuses vendored `preflate` + `lz4`; unfolds sectors into one contiguous ISO stream for `srep+lzma`, preserves headers/index/`index_shift` padding bit-exact, `CSO1` v1 dual CRC-32, `CLS_THREAD_SAFE = 1`) + `arc.ini` |
| [`cls-nest/`](cls-nest/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Recursive bit-exact precompressor for **nested containers** (ZIP/DOCX/APK/EPUB, GZIP, TAR, PNG `IDAT`, exact Zstd frames, JPEG→Brunsli; no WOFF) with **`data`/`meta`/`coded` 3-stream separation** (reuses vendored `preflate`, `brunsli`, `brotli`, `zstd`; `NST1` v1 dual CRC-32, `CLS_THREAD_SAFE = 1`) + `arc.ini` |
| [`cls-precomp2/`](cls-precomp2/) *(optional)* | Native Rust CLS v0.11 (`freearc_cls.rs`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Wraps pinned **`darkskygit/precomp2`** v0.3.4 (`ba299bc`, Apache-2.0) — PNG RGBA (`alpha==0`→WebP lossless), PDF streams, JPEG/Lepton, Deflate/Gzip/Zip/SWF, Base64, bzip2, UnityFS (`PC21` v1 dual CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE`, `CLS_THREAD_SAFE = 1`; build via `make -C cls precomp2`) + `arc.ini` |
| [`cls-paia/`](cls-paia/) *(optional)* | Native Free Pascal CLS v0.11 (`cls.pas`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Wraps vendored **`YadeWira/PAIA`** (`151dc87`, MIT) — **GIF, WebP (`VP8L`/`VP8`), FLI/FLC, ANI, IFF ANIM, FLIF** (`PAI1` v1 dual CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE`, `CLS_THREAD_SAFE = 1`, `paiaheap` Win64 fix; build via `make -C cls paia`) + `arc.ini` |
| [`presets/lolz/`](presets/lolz/) | `arc.ini` preset (`header = 0`) | Win64 CLI (+ future Linux CLI) | Drop-in `[External compressor:lolz]` config for `lolz_x64.exe` / `cls-lolz_x64.exe` |
| [`third_party/`](third_party/) | Vendored upstream codec sources | — | Self-contained sources for bundled plugins (`lz4` BSD-2-Clause, `zstd` BSD-3-Clause, `zpaq` Public Domain, `brotli` MIT, `bzip3` LGPL-3.0-or-later, `lizard` BSD-2-Clause, `lzav` MIT, `bcm`/`libsais` Apache-2.0, `bitshuffle` MIT, `zlib` v1.4 zlib License, `libdeflate` MIT, `base64` BSD-2-Clause, `uharc` MIT, `wavpack` BSD-3-Clause, `kanzi` Apache-2.0, `nanozip` MIT, `precomp` Apache-2.0 + codecs, `xtool` Apache-2.0/MIT + `lzo` GPL-2.0 + `gdeflate` Apache-2.0, `libbsc` Apache-2.0, `fast-lzma2` BSD-3-Clause, `libwebp` BSD-3-Clause, `unpackmp2` BSD-3-Clause, `lzham` Public Domain / MIT, `brunsli` MIT, `balrogg` GPL-3.0 + `libopus` parser BSD-3-Clause, `packpnm` LGPL-3.0; `glza` Apache-2.0, `charls` BSD-3-Clause; `cls-dds`, `cls-pcap`, and `cls-ecm` are self-contained) |

## Quick Build

```bash
# Build native .so (Linux x86_64), .dll (Win64), and .so (Linux ARM64 if cross-compiler present)
make -C cls all-platforms
```

Outputs are written to `cls/build/linux/`, `cls/build/win64/`, and `cls/build/linux-arm64/`. Copy the desired `cls-*.so` or `cls-*.dll` beside `arc` / `unarc` / `unarc.dll` (or into your `arc.ini` directory) and use e.g. `arc a -mzstd:l=15 archive.arc folder/`.

## Licensing Note

The core FreeArc-c binaries and libraries (`arc`, `unarc`, `arc.sfx`, `libunarc`) are licensed under **GPL-2.0**. Bundled `cls-*.so` / `cls-*.dll` plugins are optional, independently compiled dynamic libraries loaded at runtime over the CLS v0.10 ABI (`ClsMain`), each carrying the license of its respective upstream codec (see [`third_party/`](third_party/) and individual plugin READMEs).

