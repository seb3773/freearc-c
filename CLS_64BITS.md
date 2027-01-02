# FreeArc-c 64-Bit CLS Guide (Windows x64 & Linux)

> **Language:** **English** · [Русский](CLS_64BITS.ru.md)

This guide explains how **CLS (Compression Library Standard)** plugins work in **FreeArc-c**, why dedicated **64-bit** builds are required compared to legacy FreeArc `0.67`, how to build and use the bundled plugin suite ([`cls/`](cls/)), and how to write your own cross-platform CLS plugin (or wrap an external CLI tool via [`cls_stdio_bridge.hpp`](cls/common/cls_stdio_bridge.hpp)) for **Windows** and **Linux**.

---

## 1. Why Dedicated 64-Bit CLS Filters Are Required

In historical FreeArc `0.67`, `Arc.exe`, `unarc.exe`, and `unarc.dll` were **32-bit (`i386`)** Windows binaries. Consequently, community-distributed `cls-*.dll` files from FileForums and older repacks (for example `cls-lolz.dll`, `cls-srep.dll`, `cls-diskspan.dll`, 32-bit releases of `cls-zstd.dll`, etc.) are almost all **32-bit (`PE32`) DLLs**.

Because **FreeArc-c** is natively **64-bit (`x86_64` / `aarch64` / `riscv64`)**:
1. **OS loader rule**: On Windows, a 64-bit executable or DLL (`arc.exe`, `unarc.exe`, `unarc.dll`, `arc.sfx.exe`) **cannot** `LoadLibrary` a 32-bit `.dll` in-process (Windows rejects it cleanly). Recompiled **64-bit `cls-*.dll`** plugins are required for in-process CLS loading.
2. **Closed-source 32-bit bridge DLLs (e.g. `cls-lolz.dll`)**: Many repacking tools already ship a **64-bit worker `.exe`** (`lolz_x64.exe` / `cls-lolz_x64.exe`) paired with a tiny 32-bit `cls-lolz.dll` bridge meant for 32-bit `unarc`. With FreeArc-c, skip the 32-bit bridge DLL and drive the 64-bit `.exe` directly via `[External compressor:lolz]` with `header = 0` in `arc.ini` (ready-to-copy snippet in [`cls/presets/lolz/`](cls/presets/lolz/)).
3. **True Linux CLS support (`cls-*.so`)**: Legacy `C_CLS.cpp` was `#ifdef FREEARC_WIN`-only. FreeArc-c modernizes `C_CLS.cpp` (`CLS v0.10/v0.11`, `CLS_API_VERSION 11`) so **Linux (`x86_64`, `ARM64`, `RISC-V 64`)** loads `cls-<name>.so` natively via `dlopen` / `dlsym(..., "ClsMain")`, giving full parity with Windows `cls-<name>.dll`.

> [!NOTE]
> **Why there is no `cls-diskspan` plugin:** Legacy `cls-diskspan.dll` was a Windows-only workaround to split solid archives across discs without temporary disk merging. **FreeArc-c natively replaces it across all platforms** via `-v<SIZE>[,<REST>]` (for example `arc a -v4200m,4480m -msrep+lzma data.arc files/`, reserving space for a setup binary on disc 1 and filling subsequent `.002`, `.003`, ... volumes to 4480 MiB), and `unarc` / `unarc.dll` / `libunarc.so` stream `.001` / `.partN.arc` volumes directly without reassembly.

> **Compatibility reminder:** Like all external compressors, archives packed with a CLS plugin (`zstd`, `lz4`, etc.) require that same `cls-<name>.dll` / `cls-<name>.so` (or compatible decoder) at extraction time — or can be packaged as a single self-contained SFX executable via **`--embed-cls` / `-ec`** ([`SFX_REFERENCE.md`](SFX_REFERENCE.md)). Built-in codecs (`lzma`, `tor`, `ppmd`, `grzip`, `tta`, `srep`, `rep`, `delta`, `dict`, `lzp`, `bcj`, `mm`) remain embedded in every FreeArc-c binary and need no external plugins.

---

## 2. How FreeArc-c Discovers & Runs CLS Plugins

FreeArc-c automatically scans and loads `cls-<method>.dll` (Windows x64) or `cls-<method>.so` (Linux) exporting `ClsMain` in the following directory order (first match per method name wins):

0. **Embedded SFX CLS temp directory** (SFX binaries only, when built with `--embed-cls` / `-ec`): extracted lazily into a private temp dir (`0700` on POSIX) on `x`/`e`/`t`/`p`, taking strict precedence over any external plugin in the working or executable folder, and unloaded/wiped on exit.
1. **Explicit `--cls-dir=<dir>`** (CLI flag on `arc`/`unarc`, checked immediately after any embedded SFX directory, before every auto-discovered directory).
2. **Module directory** of `unarc.dll` (`GetModuleHandleExW`) or `libunarc.so` (`dladdr`) — crucial for Inno Setup / `FAExtract` or host apps whose `.exe` lives in a different folder from `unarc.dll`.
3. **Executable directory** of `arc` / `unarc` / `arc.sfx` (`GetModuleFileNameW(NULL)` / `/proc/self/exe`).
4. **Active `arc.ini` directory** (discovered automatically or passed via `-cfg=/path/to/arc.ini`).
5. **Linux system library paths** (fallback): `/usr/local/lib/freearc` and `/usr/lib/freearc`.

### Key Runtime Guarantees
- **No `arc.ini` required:** Drop `cls-zstd.dll` (Windows) or `cls-zstd.so` (Linux) beside `arc` / `unarc` and run `arc a -mzstd ...` even with `-cfg-` / `--no-config`.
- **Method priority:** Built-in `srep` takes precedence for `srep` unless `--external-srep` is passed. For any other method name, a matching `cls-<name>` plugin takes precedence over `[External compressor:<name>]` in `arc.ini` (in-memory streaming; zero temporary files for native codecs — only `cls-xtool`'s optional `.ini`/PrecompEXE CLI path stages a private temp dir deleted before return), matching FreeArc `0.67` behavior.
- **Full CLS v0.10/v0.11 opcodes & thread safety:** Supports `CLS_INIT` (`CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE`, optional v0.11 `CLS_STREAM_MODE`, `CLS_DESC = 105` one-line description, `CLS_HELP = 106` concise usage/options text), `CLS_DONE`, `CLS_PREPARE_METHOD`, `CLS_COMPRESS`, `CLS_DECOMPRESS`, `CLS_FLUSH`, optional v0.11 `CLS_PROBE` (returns `0..100` confidence on an in-memory prefix, or `CLS_ERROR_NOT_IMPLEMENTED = -2` on legacy v0.10 plugins), `CLS_FULL_READ`/`CLS_PARTIAL_READ`, `CLS_FULL_WRITE`/`CLS_PARTIAL_WRITE`, `CLS_MALLOC`/`CLS_FREE`, `CLS_GET_PARAMSTR`/`CLS_SET_PARAMSTR`, `CLS_THREADS`, `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY`, `CLS_DECOMPRESSOR_VERSION`, `CLS_BLOCK`, and `CLS_EXPAND_DATA`. Plugins that do not advertise `CLS_THREAD_SAFE = 1` are automatically serialized safely across worker threads (`4x4`, multi-block extraction). v0.11 is 100% ABI-compatible with existing v0.10 plugins (host helpers: `GetClsStreamMode()` / `GetClsPluginPath()` / `ProbeClsPlugin()` / `ListClsPlugins()` / `ShowClsPluginInfo()`, exposed via `arc --list-cls`, `arc --cls-info <name>`, opt-in `arc --auto-cls`, and opt-in `arc --copy-cls` / `--auto-cls-copy`; see also [`arc.groups.example`](arc.groups.example)).
- **Canonical headers & Rust FFI copies:** Canonical CLS v0.11 headers live in `src/Compression/_CLS/` (`cls.h`, `cls.pas`, `freearc_cls.rs`); there is no `cls/include/` directory. The four Rust crates (`cls-orz`, `cls-paqi`, `cls-pco`, `cls-precomp2`) embed byte-identical local copies of `freearc_cls.rs` (including `CLS_DESC` / `CLS_HELP` and `ClsPlugin::DESC` / `ClsPlugin::HELP`) that must be kept in sync.
- **Streaming error contract:** A plugin may write verified chunks before returning a negative error on truncated/corrupt input (e.g., `brotli`, `lzma2`, `zlib`, `pcap`). Hosts MUST discard partially written output on any negative return from `CLS_COMPRESS`/`CLS_DECOMPRESS`/`CLS_PROBE`. Read callbacks returning `-9` (`CLS_ERROR_NO_MORE_DATA_REQUIRED`) are propagated verbatim; in `CLS_PROBE`, `CLS_PARTIAL_READ` may return `-2` (plugins fall back to `CLS_FULL_READ`).
- **Default memory estimates for heavy plugins (compress / decompress):** `glza` ~1,110 / 28 MiB (`r=`), `mesh` 704 / 448 MiB (`b=`), `mcm` 546 / 506 MiB (`b=`), `ktx2` 448 / 640 MiB (`b=`), `cso` 400 / 272 MiB (`b=`), `lz6` 395 / 48 MiB (`b=`), `nest` 384 / 320 MiB (`b=`), `ppa` 320 / 304 MiB (`b=`), `pco` 96 / 304 MiB (`maxout=`), `wwise` 160 / 448 MiB.

---

## 3. Building & Using Bundled Plugins (`cls/`)

The [`cls/`](cls/) directory provides portable, self-contained native CLS v0.10/v0.11 plugins built directly from vendored upstream sources in [`cls/third_party/`](cls/third_party/):

| Plugin | Upstream / Engine | Typical Use | Strength |
|---|---|---|---|
| [`cls-zstd`](cls/cls-zstd/) | [`facebook/zstd`](https://github.com/facebook/zstd) v1.6.0 | General data, builds, daily archives | Balanced fast-to-high-ratio streaming (`l=1..22`, `ldm`, MT) |
| [`cls-lz4`](cls/cls-lz4/) | [`lz4/lz4`](https://github.com/lz4/lz4) v1.12.0 | Scratch backups, real-time / fast unpack | Ultra-fast compression & multi-GB/s decompression |
| [`cls-zpaq`](cls/cls-zpaq/) | [`zpaq/zpaq`](https://github.com/zpaq/zpaq) (`libzpaq` v7.12) | Maximum-ratio compact / hard archives | High-ratio context mixing (`0..5`, strict level-2 format, JIT on x64) |
| [`cls-brotli`](cls/cls-brotli/) | [`google/brotli`](https://github.com/google/brotli) v1.2.1 | Web assets, JSON/HTML/JS/CSS, text | Excellent text/HTML/JSON/JS ratio (`q=0..11`, `:t`, large window) |
| [`cls-bzip3`](cls/cls-bzip3/) | [`iczelia/bzip3`](https://github.com/iczelia/bzip3) v1.5.5 | Text corpora, source trees, logs | Strong BWT+LZP+CM ratio (`BZ3v1`, LGPL-3.0-or-later plugin) |
| [`cls-lizard`](cls/cls-lizard/) | [`inikep/lizard`](https://github.com/inikep/lizard) v2.2 | Fast-decode pipelines stronger than LZ4 | Fast LZ + optional Huffman (`10..49`) with GB/s decoding |
| [`cls-lzav`](cls/cls-lzav/) | [`avaneev/lzav`](https://github.com/avaneev/lzav) v7.2 | Lightweight general streams | Minimal-footprint LZ (`default`/`hi`) with raw fallback |
| [`cls-bcm`](cls/cls-bcm/) | [`encode84/bcm`](https://github.com/encode84/bcm) + [`libsais`](https://github.com/IlyaGrebnov/libsais) | Text & homogeneous binary streams | Compact thread-safe BWT+CM (`BCM!`, zero globals) |
| [`cls-bitshuffle`](cls/cls-bitshuffle/) | [`kiyo-masui/bitshuffle`](https://github.com/kiyo-masui/bitshuffle) | Float32/64 tensors, `.npy`, fixed-stride structs | SSE2/NEON bit-transposition (`mode=bit`, default) + opt-in pure-C99 byte-shuffle+delta (`mode=bytedelta`, `stride=auto\|1..64`) |
| [`cls-reflate`](cls/cls-reflate/) | [`madler/zlib`](https://github.com/madler/zlib) + [`ebiggers/libdeflate`](https://github.com/ebiggers/libdeflate) | `.zip`, `.docx`, `.apk`, `.png`, `.gz` pre-filter | Streaming lossless ZIP/GZIP/ZLIB/PNG-`IDAT` pre-expander |
| [`cls-base64`](cls/cls-base64/) | [`aklomp/base64`](https://github.com/aklomp/base64) | XML/JSON/MIME/SQL with embedded Base64 | Structural XML/JSON/MIME Base64 lossless pre-decoder (SIMD + `base64+reflate` synergy) |
| [`cls-uharc`](cls/cls-uharc/) | [`seb3773/uharc`](https://github.com/seb3773/uharc) 0.6b | Legacy UHARC archives, small mixed packs | Chunked UHARC ALZ (`m1`–`m3`), PPM-II (`mx`), LZP (`mz`), EXE/MM filters |
| [`cls-rz`](cls/cls-rz/) | [`seb3773/RZ-c`](https://github.com/seb3773/RZ-c) 1.03.7 | High-ratio general archives, mixed/multimedia/x86 | Chunked Razor RZ 1.03.7 (`RZC1`, `d=`/`w=1m..1023m`, `b=64k..64m`, `verify=0\|1`, stored fallback, pure C11) |
| [`cls-sqx`](cls/cls-sqx/) | [`seb3773/Squeez-c`](https://github.com/seb3773/Squeez-c) 2.0 | Legacy SQX profiles, text (PPMd), WAV audio, general archives | Chunked SQX v1.1/v2.0 (`SQX1`, `m=1..7` LZH/Audio/PPMd/Ultra, `fmt=11\|20`, `d=32k..64m`, `order=2..16`, `mem=1..256`, `b=64k..64m`, `verify=0\|1`, stored fallback, pure C99) |
| [`cls-nintendo`](cls/cls-nintendo/) | Original pure C11 (MIT) | Nintendo ROMs & assets (`.szs`, `.sarc`, `.bfres`, `.bclim`, `.arc`) | Bit-exact preflight-style precompressor for **Yaz0 / Yay0 / MIO0** (+ explicit `fmt=lz10\|lz11`), contiguous `raw` + compact `recipe` (`NTD1`, `b=1m..64m`, `max=1m..256m`, `verify=0\|1`, `CLS_THREAD_SAFE = 1`) |
| [`cls-wavpack`](cls/cls-wavpack/) | [`dbry/WavPack`](https://github.com/dbry/WavPack) (`libwavpack`) | Float32 `.wav`, `.aiff`, RF64/BW64, raw PCM | Streaming bit-exact PCM/float32 WAV (RIFF/RF64/BW64), AIFF/AIFF-C, & `raw=` audio (`f`/`d`/`h`/`hh`, `x=0..6`) |
| [`cls-kanzi`](cls/cls-kanzi/) | [`flanglet/kanzi-cpp`](https://github.com/flanglet/kanzi-cpp) v2.6.0 | Logs, text, structured binary, DNA | Multi-stage transforms + BWT/FPAQ/CM/TPAQ entropy (`l=0..9`, `t=`, `e=`, `b=`, `check=`) |
| [`cls-nanozip`](cls/cls-nanozip/) | [`YadeWira/nanozip-re`](https://github.com/YadeWira/nanozip-re) (MIT) | Legacy NanoZip profiles on mixed data | In-process NanoZip engines (`f`/`F`/`d`/`D`/`o`/`O`/`c`: `lzpf`/`lzhd`/`optimum`/`CM`, `mem=`, `b=`, serialized `CLS_THREAD_SAFE = 0`) |
| [`cls-precomp`](cls/cls-precomp/) | [`schnaader/precomp-cpp`](https://github.com/schnaader/precomp-cpp) (Apache-2.0 + codecs) | PDF/SWF/ZIP/PNG/JPG/MP3/GIF precompression | In-process/in-memory VFS `precomp` (`preflate`, `Brunsli`/`PackJPG`, `PackMP3`, `giflib`, `bzip2`; `-cn` chunked, `CLS_THREAD_SAFE = 0`) |
| [`cls-xtool`](cls/cls-xtool/) | [`Razor12911/xtool`](https://github.com/Razor12911/xtool) + [`xtool-plugins`](https://github.com/Razor12911/xtool-plugins) C++17 port | Game repacks (Oodle/Zstd/LZ4/Zlib/`.ini`) | Thread-safe precompression (`preflate`, `LZ4`/`LZ4F`, `Zstd`, `LZO1x`, CPU `GDeflate`, `CRILAYLA`, `LZ4Dunia`, crypto, game parsers, `.ini` + `PrecompEXE` CLI, Oodle loader, `_PrecompFuncs` plugins; hardened `XTPK` v1) |
| [`cls-zlib`](cls/cls-zlib/) | [`madler/zlib`](https://github.com/madler/zlib) v1.4 | Classic zlib-compatible archives | Classic RFC 1950 zlib streaming (`l=0..9`, `m=1..9`, `w=8..15`, `s=`, `CLS_THREAD_SAFE = 1`) |
| [`cls-bsc`](cls/cls-bsc/) | [`inikep/libbsc`](https://github.com/inikep/libbsc) v3.4.1 | Structured logs, JSON, CSV, text DBs | High-speed BWT & Sort Transform `ST3`–`ST8` + LZP + QLFC (`m=6:e=2` excels on structured logs/JSON/CSV; `CLS_THREAD_SAFE = 1`) |
| [`cls-lzma2`](cls/cls-lzma2/) | [`conor42/fast-lzma2`](https://github.com/conor42/fast-lzma2) v1.2.1 (via [`YadeWira/ultra-fast-lzma2`](https://github.com/YadeWira/ultra-fast-lzma2)) | Parallel high-ratio general / game data | Parallel radix-MF LZMA2 (`l=1..10`, `high`/`ultra`, `d=`, `t=`, `ov=`, `strategy=`; faster MT encoding & clean `CLS_THREAD_SAFE = 1`) |
| [`cls-webp`](cls/cls-webp/) | [`webmproject/libwebp`](https://github.com/webmproject/libwebp) v1.6.0 | Photo-like 24/32-bit `.bmp`, `.tga`, RGBA textures | Lossless VP8L container filter for natural/photo-like 24/32-bit BMP/TGA & `raw=` RGBA/BGR textures (100% bit-exact headers & `exact=1`; `CLS_THREAD_SAFE = 1`) |
| [`cls-unpackmp2`](cls/cls-unpackmp2/) | C99 port by [`seb3773`](https://github.com/seb3773) (reconstructed from [`Shegorat/cls-unpackmp2`](https://github.com/Shegorat/cls-unpackmp2), BSD-3-Clause) | `.mp2` MPEG Layer II audio streams | Streaming MP2 Layer II precompressor (`.um2` wire-compatible with legacy `cls-unpackmp2-x64.dll`; `fpb=1..65535`, `CLS_THREAD_SAFE = 1`; superseded on ratio by `cls-mp12` when legacy `.um2` parity is not needed) |
| [`cls-mp12`](cls/cls-mp12/) | C99 port of [`YadeWira/PMPA`](https://github.com/YadeWira/PMPA) Layer I/II engine (MIT) | `.mp1` / `.mp2` MPEG Audio Layer I & II | Direct lossless MPEG-1/2 Layer I & II context-mixed arithmetic recompressor (`b=64k..64m`, `minrun=1..16`, `verify=0\|1`, `raw=`, `MP12` v1 dual CRC-32; shrinks MP1/MP2 standalone and beats `-munpackmp2+lzma` on MP2; `CLS_THREAD_SAFE = 1`) |
| [`cls-dds`](cls/cls-dds/) | Self-contained pure C99 | `.dds` **BC1–BC7** (incl. **BC6H** DXGI 94–96, **BC7** DXGI 97–99) game textures & mipmaps | Streaming DDS BC1–BC7 precompressor (preserves 128/148B headers bit-exact, `auto` default, `delta`/`nodelta`/`bytesplit`, `bc1`–`bc7`, `raw=`, `DDSP` v2 reading v1, `CLS_PROBE`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-pcap`](cls/cls-pcap/) | Self-contained pure C99 | `.pcap` / `.pcapng` network & CAN captures | Streaming Classic PCAP (LE/BE, µs/ns) & PCAPNG (LE/BE, SHB/IDB/EPB/SPB) precompressor (64-bit DoD timestamps, header/payload split, length grouping, `PCPP` v1 CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-lzham`](cls/cls-lzham/) | [`richgel999/lzham_codec_devel`](https://github.com/richgel999/lzham_codec_devel) v1.1 (Public Domain / MIT) | Legacy fast-decode game archives | Legacy fast-decode LZ+Huffman+Arithmetic (`l=0..4`, `d=15..29`, `u=`, `t=`, `x`, `LZH1`, `CLS_THREAD_SAFE = 1`; `cls-zstd` is generally faster/stronger on modern archives) |
| [`cls-ecm`](cls/cls-ecm/) | [`RDCH106/ECM`](https://github.com/RDCH106/ECM) (`ecm.c` by Neill Corlett, GPL-3.0-or-later) | Raw CD-ROM `.bin` / `.img` disc images | Streaming CD-ROM `.bin`/`.img` precompressor (strips Mode 1 / Mode 2 XA Form 1 & 2 sync/EDC/ECC in O(1) memory, full-stream EDC verification, `CLS_THREAD_SAFE = 1`) |
| [`cls-brunsli`](cls/cls-brunsli/) | [`google/brunsli`](https://github.com/google/brunsli) + [`google/brotli`](https://github.com/google/brotli) (MIT) | Photos & `.jpg` collections (`$jpg`) | Dedicated lossless `$jpg` compressor/recompressor (~20–22% JPEG savings, 2×–3× faster than PackJPG/Lepton, EXIF/progressive marker parser, `brotli=0\|1`, `verify=0\|1`, `BRN1` CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-balrogg`](cls/cls-balrogg/) | [`iczelia/balrogg`](https://github.com/iczelia/balrogg) (GPL-3.0) | `.ogg` (`$ogg`/Opus), `.mp3`, `.mod`/`.it`/`.s3m`/`.xm` audio | In-process lossless `Ogg Vorbis` (`$ogg`) / `Opus` / `MP3` / `MOD` / `IT` / `S3M` / `XM` recompressor (pure C99 SSE2/AVX2/PCLMUL/CRC-32C, `l=1..20`, Ogg multi-stream scanner, `BLG1` CRC-32, serialized `CLS_THREAD_SAFE = 0` + OS mutex) |
| [`cls-lzo`](cls/cls-lzo/) | [Oberhumer LZO 2.10](http://www.oberhumer.com/opensource/lzo/) (GPL-2.0-or-later) | Fast real-time compression & legacy `cls-lzo` compatibility | Full 9-algo LZO 2.10 streaming (`lzo1`/`1a`/`1b`/`1c`/`1f`/`1x`/`1y`/`1z`/`2a`, `b=4k..256m`, `l=`, hardened `LZOC` v1 CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-packpnm`](cls/cls-packpnm/) | [`packjpg/packPNM`](https://github.com/packjpg/packPNM) (LGPL-3.0) | Uncompressed `.bmp`, `.ppm` (`P6`), `.pgm` (`P5`), `.pbm` (`P4`) | Dedicated lossless BMP/PNM recompressor (HDR disabled; `b=64k..256m`, `min=64..16m`, `bmp=0\|1`, `pnm=0\|1`, `verify=0\|1` raw fallback, hardened `PPN1` v1 per-record CRC-32, serialized `CLS_THREAD_SAFE = 0`) |
| [`cls-glza`](cls/cls-glza/) | [`kidq330/GLZA`](https://github.com/kidq330/GLZA) by Kennon Conrad (Apache-2.0) | Text, source code, JSON/XML, structured records | Pure-C grammar compressor with cap/delta preprocessor (`b=4k..256m`, `r=`, `x`, `d=`, `l=`, `c=`, `m=`, `w=`, `p=`, `o=`; fast low-RAM decode, hardened `GLZ1` v1 dual CRC-32 checked before decode, serialized `CLS_THREAD_SAFE = 0`) |
| [`cls-raw16`](cls/cls-raw16/) | [`team-charls/charls`](https://github.com/team-charls/charls) (JPEG-LS, BSD-3-Clause) | 8/16-bit TIFF, FITS, PGM/PPM-16, raw DEM/heightmaps (`.hgt`/`.r16`) | Stateless lossless JPEG-LS (`NEAR=0`) filter preserving headers bit-exact (`b=64k..256m`, `tiff`/`fits`/`pnm`, `raw=WxH:bpp=16:be=1:signed=1`, `verify=0\|1`, `R161` v1 dual CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-cso`](cls/cls-cso/) | Self-contained + vendored `preflate` (Apache-2.0) & `lz4` (BSD-2-Clause) | PSP/PS2 `.cso` (v1/v2) & `.zso` disc images | Stateless lossless CSO v1/v2 & ZSO v1 precompressor (unfolds sectors into one contiguous ISO stream for `srep+lzma`, preserves headers/index/`index_shift` padding bit-exact, `CSO1` v1 dual CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-ktx2`](cls/cls-ktx2/) | Self-contained + vendored `zstd` (BSD-3-Clause), `zlib`, & miniz 2.2.0 (MIT) | Khronos / glTF `.ktx2` textures | Stateless lossless KTX2 precompressor (unfolds Zstd and ZLIB/miniz mips, rebuilds original frames bit-exact, BasisLZ copied through, `KT2P` v1 dual CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-wwise`](cls/cls-wwise/) | ww2ogg 0.24 (BSD) + WavPack (BSD) + balrogg (GPL-3.0) | Wwise `.wem`/`.bnk`, FSB5 PCM | Lossless Wwise/FSB5 precompressor (WavPack on PCM, balrogg on Wwise Vorbis and Wwise Opus `0x3040`/`0x3041` mono/stereo/multichannel, bit-exact modified-packet restore, `opus=0\|1`, `WWAV` v1 dual CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 0`) |
| [`cls-mesh`](cls/cls-mesh/) | Vendored [zeux/meshoptimizer](https://github.com/zeux/meshoptimizer) v1.3 (`9e1f07b159d3cb777f1c67ed31fc11fd117986f4`, MIT) + repo LZMA SDK 25.01 trial encoder (`src/Compression/LZMA2/sdk25/lzma_fastenc.c`, public domain) | glTF 2.0 / GLB meshes, `EXT_meshopt_compression` & `KHR_meshopt_compression` assets, raw vertex/index buffers | Lossless mesh precompressor (unfolds meshopt-compressed views with exact re-encode proof and density/float32 guards, encodes unambiguous uncompressed integer/index views with order-preserving sequence fallback, base64 `.gltf` buffers, explicit `vtx=`/`idx=` raw layout; float32 attribute views kept raw; unconditional whole-file guard on all transform paths (GLB, JSON and explicit raw layout): metadata `<= 512 B`, encode-only glTF/GLB must save `>= 128 B`, every candidate passes a deterministic single-threaded LZMA1 trial within `+64 B` of the original trial, otherwise raw copy; streaming raw copy; `MSH1` v1 dual CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-minecraftw`](cls/cls-minecraftw/) | Self-contained (Hilbert concept from [`ChaoticTrials/sbk`](https://github.com/ChaoticTrials/sbk), MIT) + vendored `preflate` & `lz4` | Minecraft Java Anvil / McRegion (`.mca`, `.mcr`) world files | Stateless lossless `.mca`/`.mcr` precompressor (gzip/zlib via `preflate`, raw, Java `LZ4BlockOutputStream` type 4; **Hilbert 32×32** chunk reordering + data/meta separation; preserves headers, padding & gaps bit-exact; `MCW1` v1 dual CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-balz`](cls/cls-balz/) | Ilya Muravyov BALZ v1.20 (Public Domain) | General / text / x86 PE binaries (classic FreeArc ROLZ) | Ultra-tiny stateless ROLZ + CM + E8/E9 (`l=0\|1` / `x` max, `e8e9=0\|1`, `b=64k..32m`, strict-aliasing/bounds hardened, `BLZ1` v1 dual CRC-32, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-orz`](cls/cls-orz/) *(optional Rust)* | [`richox/orz`](https://github.com/richox/orz) v1.6.1 (`29414c6`, MIT / Apache-2.0) | Fast-encode general / text archives (ROLZ + MTF + Huffman) | High-speed ROLZ stable-Rust port (`l=0..2`, ~13× faster than `zstd -19` at comparable ratio on `enwik8`, `ORZ1` v1 dual CRC-32, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`). Build via `make cls-rust` or `make -C cls orz` |
| [`cls-paqi`](cls/cls-paqi/) *(optional Rust)* | [`baiango/paqi`](https://github.com/baiango/paqi) (`cc92e36216d6`, MIT-0) | Bit-exact baseline JPEG & uncompressed BMP/PPM/TGA images | 2D context-mixing image codec stripped of `image` crate & AV2/dav2d (`mode=auto\|jpeg\|pix`, `verify=0\|1`, `max=1m..256m`, `PAQI` v1 dual CRC-32, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`). **Bit-exact formats only** (PNG/TIFF/WebP/progressive JPEG → `REC_RAW`). Build via `make cls-rust` or `make -C cls paqi` |
| [`cls-hatanaka`](cls/cls-hatanaka/) | GSI RNXCMP ver.4.1.0 ([`valgur/hatanaka`](https://github.com/valgur/hatanaka), `1a20699`, GSI Terms) | GNSS RINEX 2/3/4 observation files (`.rnx`, `.??o`) | Pure-C99 reentrant Hatanaka `rnx2crx`/`crx2rnx` (`ep=`, `skip=`, `crlf=`, `verify=`, fixed deterministic CRINEX date, `CRX1` v1 dual CRC-32, `CLS_PROBE` `95`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-mcm`](cls/cls-mcm/) | [`mathieuchartier/mcm`](https://github.com/mathieuchartier/mcm) v0.84 (`1c44c95`, GPL-3.0) | General-purpose **CM** (text, C/source, x86 ELF/PE, mixed data) | Adapted C++17 context-mixing engine (modes `t`/`f`/`m`/`h`/`x`/`s`, `l=0..10`, `b=`, `maxout=`, `lzp=`, `filt=`, `verify=`, hardened `MCM1` v1 dual CRC-32, byte-identical x86_64 SSE2 ↔ ARM64 scalar, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`; **note:** not wire-compatible with legacy closed-source 32-bit `cls-mcm.dll`) |
| [`cls-lz6`](cls/cls-lz6/) | [`YadeWira/lz6`](https://github.com/YadeWira/lz6) v2.5.0 (`fff97bf`, `lib/` only: MIT + BSD-2-Clause) | General-purpose LZ/seq/HC2 (LZMA-class ratio, ~1–3 GB/s decode) | Pure-C99 library wrapper (zero GPL `programs/` files; `entropy/*.c` forced `-O2`, `-DXXH_NAMESPACE=LZ6_`; modes `seq` `-2`/`-1`/`1..15`, `hc2` `1..15`, `lz` `0..15`, `LZ61` v1 dual CRC-32, byte-identical `x86_64` ↔ `Win64` ↔ `ARM64`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-zxc`](cls/cls-zxc/) | [`hellobertrand/zxc`](https://github.com/hellobertrand/zxc) v1.1.0 (`cee460d`, BSD-3-Clause + rapidhash MIT) | General-purpose asymmetric compressor (fast decode, levels `1..7`) | Pure-C17 library wrapper with runtime SIMD dispatch (SSE2/AVX2/AVX-512 on x86_64, NEON on ARM64), `l=1..7`, `b=64k..64m`, `chk=0\|1`, `ZXC1` v1 dual CRC-32 (`cls_crc32.h`), `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1` |
| [`cls-misa77`](cls/cls-misa77/) | [`welcome-to-the-sunny-side/misa77`](https://github.com/welcome-to-the-sunny-side/misa77) v0.9.1 (`5769bd9b`, MIT) | Write-once read-many general archives (ultra-fast decode, constant encode RAM) | Pure-C99 wrapper (runtime SSE2/AVX2 dispatch w/ strict SSE2-before-AVX2 link, NEON on ARM64, ELF `.S` decode kernels on Linux x86_64/ARM64, safe C++ on Win64; `l=1..6` pure LZ, `l=11..13` LZ+Entropy, `b=64k..64m`, pre-1.0 pinned format inside hardened `M771` v1 dual CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-wlz4`](cls/cls-wlz4/) | [`icodywu/WZIP`](https://github.com/icodywu/WZIP) (`WLZ4` v1.3.0, `51865d5`, BSD-2-Clause) | Multi-window byte-aligned fast-decode general archives (`~1.5–2.7 GB/s` checked decode, low RAM) | Pure-C99 wrapper around `WLZ4.c` (zero deps; 256 B / 32 KiB / 8 MiB length-dependent windows, `l=-2..12` / `fast` / `lazy`, `b=64k..64m` default `8m`, safe `WLZ_Decompress()` only, hardened `WLZ1` v1 dual CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-flac`](cls/cls-flac/) | Self-contained pure-C99 RFC 9639 engine (FreeArc-c) | Lossless **`.flac`** audio streams (16/24-bit, `1–8` ch, metadata/MD5 preserved verbatim) | Bit-exact FLAC → `RIFF` `WAVE` + compact recipe (`0.1–0.5%` of WAV) precompressor with byte-for-byte compress self-verification (`b=64k..64m`, `FLC1` v1 dual CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`; chain `-mflac+tta` for 16-bit or `-mflac+wavpack` for 24-bit) |
| [`cls-zipnn`](cls/cls-zipnn/) | Self-contained pure-C99 (inspired by [`zipnn/zipnn`](https://github.com/zipnn/zipnn), Apache-2.0) | AI model weights: **`.safetensors`**, **`.gguf`** v2/v3, raw **BF16 / FP16 / FP32** blobs | Lossless ZipNN-style exponent/sign/mantissa byte-plane separation (auto-detects `.safetensors` & `.gguf` v2/v3, preserves headers/metadata/quantized tensors verbatim, opt-in `raw=bf16\|fp16\|fp32`, `b=64k..64m`, `ZNN1` v1 dual CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`; chain `-mzipnn+zstd:3` or `-mzipnn+lzma:16m`) |
| [`cls-nest`](cls/cls-nest/) | Self-contained + vendored `preflate` (Apache-2.0), `brunsli`/`brotli` (MIT), `zstd` (BSD-3-Clause) | Nested containers (`.zip`/`.docx`/`.apk`/`.epub`, `.tar.gz`, `.tar.zst`, `.tar.Z`, `.png`, `.jpg`, `.pcx`, Ascii85) | Recursive bit-exact precompressor with `data`/`meta`/`coded` 3-stream separation (`b=64k..256m`, `depth=1..8`, `maxexp=1m..512m`, `zip`/`gz`/`tar`/`png`/`zstd`/`jpeg`/`base85`/`lzw`/`rle`, opt-in `eol=0\|1`/`swap16=0\|1`, `brotli=0\|1`, `verify=0\|1`, `flat=0\|1`; no WOFF, `NST1` v1 dual CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-decalpha`](cls/cls-decalpha/) | Self-contained clean-room C99 | DEC Alpha 64-bit ELF/COFF binaries | Bijective `BR`/`BSR` (`0x30`/`0x34`) 21-bit branch-displacement filter (`b=64k..256m`, `ALP1` v1 dual CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-dispack`](cls/cls-dispack/) | [`YadeWira/PArc`](https://github.com/YadeWira/PArc) `parc_dispack` (`9f160f23`, MIT; pure-C99 port) | x86 / x86-64 binaries (PE32/PE64, ELF32/ELF64, raw dumps) | 8-stream instruction-splitting filter (`b=64k..64m`, `mode=auto\|32\|64`, skips .NET, 64 KiB cross-block look-ahead, 4 KiB call-density heuristic, `DSP1` v1 dual CRC-32, `REC_RAW` fallback, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`; **~11%** smaller than `exe+lzma:16m` on ELF64/PE64; not wire-compatible with legacy closed-source `dispack070`) |
| [`cls-precomp2`](cls/cls-precomp2/) *(optional Rust)* | [`darkskygit/precomp2`](https://github.com/darkskygit/precomp2) v0.3.4 (`ba299bc`, Apache-2.0) | PNG RGBA (`alpha==0` → WebP lossless), PDF streams, JPEG/Lepton, Deflate/Gzip/Zip/SWF, Base64, bzip2, UnityFS | First production Rust CLS plugin (`freearc_cls.rs`, `PC21` v1 dual CRC-32, chunked `256 KiB` reader, `pngwebp=1`/`pdfpred=1` defaults, `recover=false`, `CLS_THREAD_SAFE = 1`, `CLS_PROBE`, `CLS_STREAM_MODE`). Build separately with `make -C cls precomp2` (requires Cargo + git fetch; Win64 uses Windows 8+/10+ API set DLLs from Rust `std`) |
| [`cls-paia`](cls/cls-paia/) *(optional Free Pascal)* | [`YadeWira/PAIA`](https://github.com/YadeWira/PAIA) (`73b28a4`, MIT) | Animated & packed images: **GIF**, **WebP** (`VP8L`/`VP8`), **FLI/FLC**, **ANI**, **IFF ANIM**, **FLIF** | First production Free Pascal CLS v0.11 plugin (`cls.pas`, `paiaheap` Win64 DLL fix, `cthreads` Unix, `PAI1` v1 dual CRC-32, `256 KiB` slice reader, `CLS_PROBE` for all 6 formats, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`; C pixel models linked without `libgcc`/`libstdc++`). Build separately with `make -C cls paia` |
| [`cls-ppa`](cls/cls-ppa/) *(optional Free Pascal)* | [`YadeWira/PPA`](https://github.com/YadeWira/PPA) v0.9.5 (`960a6dd`, MIT) | **PNG**, **APNG**, **MNG**, **JNG**, **Apple CgBI** | Frozen 0.9.0 format PNG-family recompressor (`cls.pas`, `ppaheap` Win64 DLL fix, `cthreads` Unix, `NeutralizeEnv`, `build_c.sh` incl. `zlib-ng`/`libdeflate`/`zopfli`/`pja`, `PPA1` v1 dual CRC-32, `l=1..5`, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`). Build separately with `make -C cls ppa` |
| [`cls-tovyct`](cls/cls-tovyct/) *(optional Free Pascal)* | [`YadeWira/tovyCT`](https://github.com/YadeWira/tovyCT) v1.2.0 (`d977e10`, MIT) | General-purpose **BWT + QLFC** (text, code, logs, mixed data) | Frozen v4 (+ optional v5/v6) format (`cls.pas`, `tovyct_heap` Win64 DLL fix, `cthreads` Unix, `libsais` 2.10.4 + `libbsc` 3.4.0 QLFC + `pjablake3`, portable AVX runtime dispatch on x86-64, byte-identical TVC1 cross-arch streams, `TVC1` v1 dual CRC-32, `c=1..3`, `text=`, `seg=`, `t=`, `CLS_THREAD_SAFE = 1`). Build via `make cls-pascal` or `make -C cls tovyct` |
| [`cls-pja`](cls/cls-pja/) *(optional Free Pascal)* | [`YadeWira/PJA`](https://github.com/YadeWira/PJA) v0.9.27 (`63b2386`, MIT) | **JPEG** (incl. arithmetic, 12-bit, lossless, MPO, Ultra HDR), **JPEG-LS**, **JPEG 2000 & HTJ2K** | Bit-exact recompressor (`cls.pas`, `pjaheap` Win64 DLL fix, `cthreads` Unix, 8 zero-libc C units, `PJA1` v1 dual CRC-32, `v7=0\|1`, `fast=0\|1`, `t=1..64`, `b=64k..256m`, `jpg=0\|1`, `j2k=0\|1`, `verify=0\|1`, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`). Build via `make cls-pascal` or `make -C cls pja` |
| [`cls-pco`](cls/cls-pco/) *(optional Rust)* | [`pcodec/pcodec`](https://github.com/pcodec/pcodec) (`pco` v1.1.0, Apache-2.0) | NumPy **`.npy`** (`f16`/`f32`/`f64`/`i*`/`u*`), raw numeric/telemetry streams | Lossless IEEE-754 bit-exact numerical compressor (`freearc_cls.rs`, auto `.npy` v1–v3 + `CLS_PROBE`, `type=`, `be=`, `hdr=`, `cols=` column deinterleaving, `PCO1` v1 dual CRC-32, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`). Build separately with `make -C cls pco` |

> [!TIP]
> **`cls-wavpack` vs built-in `tta`:** Keep built-in `-mtta` when maximum ratio on standard 16/24-bit integer WAV or 7.1 PCM is the goal; use `cls-wavpack` for **IEEE 32-bit float WAV** (`~9–50` percentage points smaller), **AIFF / AIFF-C** (skipped by `tta`), **RF64 / BW64** (`> 4 GiB`), headerless `raw=` stems, or **~2×–4× faster decoding** (see [`cls/cls-wavpack/README.md`](cls/cls-wavpack/README.md)).
>
> **Need exotic JPEG (12-bit / arithmetic / lossless) or JPEG-LS / JPEG 2000?** Keep [`cls-brunsli`](cls/cls-brunsli/) for fast cross-platform `$jpg`, or build the optional Free Pascal [`cls-pja`](cls/cls-pja/) plugin (`make -C cls pja`) — or drive the standalone [`YadeWira/PJA`](https://github.com/YadeWira/PJA) CLI via [`[External compressor:pja]`](cls/presets/pja/).

```bash
# Build Linux x86_64 (.so), Windows x64 (.dll), and Linux ARM64 (.so)
make -C cls all-platforms
```

Outputs are written to `cls/build/linux/`, `cls/build/win64/`, and `cls/build/linux-arm64/` with zero non-system runtime DLL dependencies.

### Usage Examples

Copy `cls-zstd.dll` / `cls-lz4.dll` (or `.so` on Linux) beside `arc` / `unarc` / `unarc.dll` / `arc.sfx`:

```bash
# 1. Direct Zstandard (default level 3) & LZ4 fast streaming (no arc.ini needed)
arc a -mzstd archive_zstd.arc data/
arc a -mlz4 archive_lz4.arc data/

# 2. High-ratio Zstd (level 19 + long-distance matching) & LZ4-HC level 9
arc a -mzstd:l=19:ldm archive_zstd19.arc data/
arc a -mlz4:hc:l=9:b=4m archive_lz4hc.arc data/

# 3. Pre-filtered / hybrid pipelines with built-in FreeArc-c filters
arc a -mrep:512m+zstd:l=15 archive.arc data/
arc a -msrep+zstd:l=19 archive.arc data/
arc a -mexe+rep:256m+lz4:hc:l=12 archive.arc data/

# 4. Intra-stream parallel compression (runs across multiple threads when thread-safe)
arc a -mt4 -m4x4:b16m:zstd:l=9 archive.arc data/

# 5. Extract & verify with unarc / arc.sfx
unarc t archive_zstd19.arc
unarc x archive_zstd19.arc -dpout/

# Self-extracting executable (place cls-zstd.so / cls-zstd.dll beside the SFX)
arc a -sfx -mzstd:l=9 setup archive_input/
```

### Using `arc.ini` Method Aliases

Each plugin subdirectory ships an `arc.ini` file (e.g. [`cls/cls-zstd/arc.ini`](cls/cls-zstd/arc.ini), [`cls/cls-lz4/arc.ini`](cls/cls-lz4/arc.ini)) with convenient shortcuts such as:

```ini
[Compression methods]
zstdultra = zstd:l=19:ldm
lz4hc     = lz4:m=hc:l=9:b=4m
```

With those in your `arc.ini`, simply run:

```bash
arc a -mzstdultra archive.arc data/
arc a -mlz4hc archive.arc data/
```

### Routing Specific Extensions to CLS Plugins (`arc.groups` + `-nobitexact`)

Custom `arc.groups` files (passed via `--groups=<FILE>` or placed beside `arc` / in the working directory) and explicit slash group routes (`-m$group=.../`) work seamlessly under `-nobitexact`:

- Files matching a non-`$default` rule in your `arc.groups` (or an explicit `$group` in `-m$.../...`) skip `-nobitexact` content auto-detection and stay isolated in their custom group without small-group folding.
- All remaining files still use `-nobitexact` content-based detection (`$text`, `$code`, `$exe`, etc.).

Example `custom.groups` routing 32-bit float tensors to `cls-bitshuffle` and ZIP assets to `cls-reflate`, while keeping `-nobitexact` auto-detection for everything else (one token per line: `$group` header on its own line, followed by one glob pattern per line):

```text
$tensors
*.f32
*.npy

$assets
*.zip

$default
*
```

```bash
arc a -nobitexact --groups=custom.groups \
    -m '$tensors=bitshuffle:e=4+zstd:3/$assets=reflate+zstd:3/$text=brotli:6/lzma' \
    bundle.arc payload/
```

---

## 4. Writing & Compiling Your Own 64-Bit CLS Plugin

> **CRITICAL ABI WARNING:** Always `#include` the official FreeArc header [`src/Compression/_CLS/cls.h`](src/Compression/_CLS/cls.h) (`CLS_API_VERSION 11`). Do **not** hardcode numeric opcode constants from third-party blog posts or AI-generated snippets (some circulating notes mistakenly list `CLS_COMPRESS = 4` or `CLS_FULL_READ = 1`, whereas the real ABI defines `CLS_COMPRESS = 3`, `CLS_DECOMPRESS = 4`, `CLS_FULL_READ = 4096`, `CLS_PARTIAL_READ = 5120`, `CLS_FULL_WRITE = 6144`, `CLS_GET_PARAMSTR = 3`).

### Minimal Cross-Platform C Plugin (`cls-xor.c`)

```c
#include <stdlib.h>
#include <string.h>
#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

static unsigned char parse_key(CLS_CALLBACK cb, void *inst) {
    char params[256];
    memset(params, 0, sizeof(params));
    if (cb(inst, CLS_GET_PARAMSTR, params, sizeof(params)) >= 0 && params[0])
        return (unsigned char)strtoul(params, NULL, 0);
    return 0xAA;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
    switch (op) {
    case CLS_INIT:
        callback(instance, CLS_ID, (void *)"example.xor", 0);
        callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1); /* Safe for parallel 4x4 / unarc */
        return CLS_OK;

    case CLS_DONE:
        return CLS_OK;

    case CLS_PREPARE_METHOD: {
        char params[256];
        memset(params, 0, sizeof(params));
        callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
        /* Validate params here; return CLS_ERROR_INVALID_COMPRESSOR on bad syntax */
        return CLS_OK;
    }

    case CLS_COMPRESS:
    case CLS_DECOMPRESS: {
        unsigned char key = parse_key(callback, instance);
        const int BUFSZ = 65536;
        unsigned char *buf = (unsigned char *)malloc((size_t)BUFSZ);
        if (!buf) return CLS_ERROR_NOT_ENOUGH_MEMORY;

        for (;;) {
            int n = callback(instance, CLS_PARTIAL_READ, buf, BUFSZ);
            if (n < 0) { free(buf); return n; }
            if (n == 0) break;

            for (int i = 0; i < n; i++)
                buf[i] ^= key;

            int w = callback(instance, CLS_FULL_WRITE, buf, n);
            if (w != n) {
                /* IMPORTANT: w may be CLS_ERROR_NO_MORE_DATA_REQUIRED (-9) during extraction
                 * when unarc only needs part of a solid block — propagate negative w cleanly! */
                free(buf);
                return (w < 0) ? w : CLS_ERROR_WRITE;
            }
        }
        free(buf);
        return CLS_OK;
    }

    default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
}
```

### Compiling on Linux & Windows

- **Linux (`x86_64`)**:
  ```bash
  gcc -O3 -shared -fPIC -fvisibility=hidden -s -Isrc/Compression/_CLS cls-xor.c -o cls-xor.so
  ```
- **Linux (`ARM64` cross-compile)**:
  ```bash
  aarch64-linux-gnu-gcc -O3 -shared -fPIC -fvisibility=hidden -s -Isrc/Compression/_CLS cls-xor.c -o cls-xor.so
  ```
- **Windows 64-bit (MinGW-w64 cross-compile on Linux, or MSYS2 on Windows)**:
  ```bash
  x86_64-w64-mingw32-gcc -O3 -shared -static-libgcc -s -Isrc/Compression/_CLS cls-xor.c -o cls-xor.dll
  ```
- **Windows 64-bit (MSVC x64 Native Tools Command Prompt)**:
  ```cmd
  cl /O2 /LD /Isrc\Compression\_CLS cls-xor.c /Fe:cls-xor.dll
  ```

Test immediately with no `arc.ini`:

```bash
arc a -cfg- -mxor:0x42+lzma test.arc payload/
unarc x -cfg- -y -dpout/ test.arc
```

### Free Pascal (`fpc`) 64-Bit Guide & Template (`cls.pas`)

Many Windows compression filters in the community are written in Delphi or Free Pascal. To port or write a **64-bit** Free Pascal CLS plugin compatible with **FreeArc-c** (Linux `.so` and Windows `.dll`):

1. **Use the canonical Pascal ABI unit [`src/Compression/_CLS/cls.pas`](src/Compression/_CLS/cls.pas)** (`CLS_API_VERSION = 11`, `-Fu...`): never copy legacy 32-bit opcode constants or `Integer`-sized pointer casts. Use `ctypes.cint`, `PtrUInt`/`PtrInt`, and explicit `cdecl` calling conventions on `TClsCallback` and `ClsMain`.
2. **Initialize `cthreads` for Linux multithreading**: When advertising `CLS_THREAD_SAFE = 1` (needed for `-m4x4` or parallel block extraction), put `{$IFDEF UNIX} cthreads, {$ENDIF}` as the **very first unit** in your `library` `uses` clause so C++-spawned threads have valid FPC runtime/TLS state. If your codec keeps mutable global state, pass `False` (`0`) to `ClsSetThreadSafe` instead so FreeArc-c serializes calls safely.
3. **Trap all Pascal exceptions inside `ClsMain`**: Wrap the entire `ClsMain` body in `try ... except` (`EOutOfMemory` -> `CLS_ERROR_NOT_ENOUGH_MEMORY`, other `Exception` -> `CLS_ERROR_GENERAL`) so no Delphi/FPC exception crosses the C ABI boundary.
4. **Propagate negative `CLS_FULL_WRITE` codes**: Preserve `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) during partial/solid subset extraction instead of returning `CLS_ERROR_WRITE` (`-5`).
5. **Export `ClsMain` cleanly without Linux `lib` prefix**: Add `exports ClsMain name 'ClsMain';`, compile on Linux with `-Cg -k-z -knoexecstack -ocls-<name>.so`, and on Win64 with `-Twin64 -Px86_64 -ocls-<name>.dll`.

Ready-to-build starter kit in [`cls/templates/pascal/`](cls/templates/pascal/) (`cls-xor.lpr`, `Makefile`, `README.md`):

```bash
# Build Linux x86_64 cls-xor.so (fpc 3.2+)
make -C cls/templates/pascal

# Windows x64 cls-xor.dll (native FPC on Windows, or cross-FPC with x86_64-win64 RTL)
make -C cls/templates/pascal win64
```

### Rust (`cargo`) 64-Bit SDK & Template (`freearc_cls.rs`)

For writing modern 64-bit CLS filters in Rust (or wrapping `crates.io` codecs), use the zero-dependency ABI module [`src/Compression/_CLS/freearc_cls.rs`](src/Compression/_CLS/freearc_cls.rs) and the starter kit in [`cls/templates/rust/`](cls/templates/rust/) (`Cargo.toml`, `src/lib.rs`, `Makefile`, `README.md`):

- **Safe FFI boundary**: Implement the `ClsPlugin` trait and invoke `export_cls!(MyPlugin);` — panics are trapped with `catch_unwind` and mapped to `CLS_ERROR_GENERAL` (`-1`), while null callbacks are rejected safely.
- **Idiomatic I/O without UB**: `ClsHost::partial_read` / `full_read` take `&mut [u8]` (avoiding the immutable-slice aliasing UB present in legacy community snippets), and `host.stream()` implements `std::io::Read` + `std::io::Write` with lossless recovery of `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) via `From<io::Error> for ClsError`.
- **No `stdout` pollution**: Never call `println!` inside `ClsMain`, so pipe extraction (`-so` / `unarc p`) remains clean.
- **Library naming**: Cargo outputs `libcls_xor.so` / `cls_xor.dll`; the `Makefile` renames them to `cls-xor.so` / `cls-xor.dll` as required by FreeArc-c.

```bash
# Build Linux x86_64 cls-xor.so
make -C cls/templates/rust

# Windows x64 cls-xor.dll (requires x86_64-pc-windows-gnu + MinGW-w64)
make -C cls/templates/rust win64

# Linux ARM64 cls-xor-arm64.so (requires aarch64-unknown-linux-gnu + cross gcc)
make -C cls/templates/rust arm64
```

### Wrapping Any External CLI Tool in ~30 Lines (`cls_stdio_bridge.hpp`)

For CLI tools that read `stdin` and write `stdout` (e.g., `paq8px`, or future Linux ports of Windows repack tools), include [`cls/common/cls_stdio_bridge.hpp`](cls/common/cls_stdio_bridge.hpp). It provides `cls_bridge::run_stdio_filter(...)` with POSIX `pipe/fork/execvp`, Win64 `CreatePipe/CreateProcessW`, plugin-directory executable lookup, and a 2-thread anti-deadlock pipe loop.

### Implementation Best Practices
1. **Always propagate negative `CLS_FULL_WRITE` return codes**: During solid extraction (`unarc x` extracting a subset of files, or multi-block end), FreeArc may return `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) from `CLS_FULL_WRITE`. Returning `w` (`-9`) instead of overwriting it with `CLS_ERROR_WRITE` (`-5`) ensures extraction succeeds cleanly.
2. **Always report `CLS_THREAD_SAFE` honestly**: If your codec keeps zero shared mutable globals, call `callback(instance, CLS_THREAD_SAFE, NULL, 1)` during `CLS_INIT` so `4x4` and parallel block extraction run concurrently. Otherwise omit it (`false`) and FreeArc-c will serialize access automatically.
3. **Never ship mixed 32-bit/64-bit DLLs**: Place 64-bit `cls-*.dll` beside 64-bit `arc.exe` / `unarc.exe` / `unarc.dll` / `arc.sfx.exe` on Windows, and `cls-*.so` beside Linux binaries (or in `/usr/local/lib/freearc`).
4. **Always reject `NULL` callback pointers** at the top of `ClsMain`: `if (!callback) return CLS_ERROR_INVALID_COMPRESSOR;` (or `CLS_ERROR_GENERAL`).
5. **Never write to `stdout`**: Keep diagnostic output out of `stdout` (and silent by default) so pipe extraction (`unarc p` / `-so`) is never corrupted.
6. **Never let C++/Rust/Pascal exceptions cross the C ABI**: Build C++ plugins with `-fno-exceptions -fno-rtti` (or wrap `ClsMain` in `try`/`catch`), Rust plugins with `catch_unwind` (handled automatically by `freearc_cls.rs`), and FPC plugins with `try ... except`.

---

### Complete CLS v0.11 ABI Reference (`src/Compression/_CLS/cls.h`)

All constants below match [`src/Compression/_CLS/cls.h`](src/Compression/_CLS/cls.h) (`#pragma pack(push, CLS, 1)`, `CLS_API_VERSION = 11`).

#### Operations (`operation` passed to `ClsMain`)
| Constant | Value | Required? | Purpose & Return Value |
|---|---:|---|---|
| `CLS_INIT` | `1` | Yes | Called once on load. Register `CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE`, and optionally `CLS_STREAM_MODE`, `CLS_DESC`, `CLS_HELP`. Return `CLS_OK` (`0`). |
| `CLS_DONE` | `2` | Yes | Called before unload. Release global resources if any. Return `CLS_OK` (`0`). |
| `CLS_COMPRESS` | `3` | Yes | Encode input stream via `CLS_*_READ`, emit encoded stream via `CLS_*_WRITE`. Return `CLS_OK` (`0`) or negative `CLS_ERROR_*`. |
| `CLS_DECOMPRESS` | `4` | Yes | Decode input stream via `CLS_*_READ`, emit original bytes via `CLS_*_WRITE`. Return `CLS_OK` (`0`) or negative `CLS_ERROR_*`. |
| `CLS_PREPARE_METHOD` | `5` | Yes | Validate/normalize parameters from `CLS_GET_PARAMSTR` (and optionally rewrite via `CLS_SET_PARAMSTR` or report `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY`, `CLS_THREADS`, `CLS_BLOCK`, `CLS_EXPAND_DATA`). Return `CLS_ERROR_INVALID_COMPRESSOR` (`-7`) on bad syntax. |
| `CLS_FLUSH` | `6` | Optional | Release reusable scratch/model caches after a batch. Return `CLS_OK` or `CLS_ERROR_NOT_IMPLEMENTED` (`-2`). |
| `CLS_PROBE` | `7` | Optional (v0.11) | Inspect an in-memory prefix read via `CLS_PARTIAL_READ` (fall back to `CLS_FULL_READ` if `-2`). Return confidence `0..100` (high confidence only on unmistakable format magic/headers), or `CLS_ERROR_NOT_IMPLEMENTED` (`-2`) if unsupported. |

#### Callback Operations (`callback_operation` passed to `callback`)
| Constant | Value | Direction / Semantics |
|---|---:|---|
| `CLS_MALLOC` | `1` | Allocate `n` bytes; stores pointer into `*(void**)ptr`. |
| `CLS_FREE` | `2` | Free pointer `ptr` previously allocated with `CLS_MALLOC`. |
| `CLS_GET_PARAMSTR` | `3` | Copy ASCIIZ option string (after `<method>:`) into `ptr` (capacity `n`, max `CLS_MAX_PARAMSTR_SIZE = 256`). |
| `CLS_SET_PARAMSTR` | `4` | Write normalized ASCIIZ option string `ptr` back to host (during `CLS_PREPARE_METHOD`). |
| `CLS_THREADS` | `5` | Report thread count × 100 (`n`). |
| `CLS_MEMORY` | `6` | Report/query compression RAM budget (bytes or host convention). |
| `CLS_DECOMPRESSION_MEMORY` | `7` | Report/query decompression RAM budget. |
| `CLS_DECOMPRESSOR_VERSION` | `8` | Report minimum decoder version. |
| `CLS_BLOCK` | `9` | Report block size (for block-wise transforms). |
| `CLS_EXPAND_DATA` | `10` | Non-zero if transform can expand input (e.g. `precomp`, `reflate`). |
| `CLS_ID` | `101` | (`CLS_INIT`) Unique ASCIIZ ID string (`ptr`, `n = 0`), e.g. `"mycodec.freearc-c"`. |
| `CLS_VERSION` | `102` | (`CLS_INIT`) ASCIIZ version string (`ptr`, `n = 0`), e.g. `"1.0.0"`. |
| `CLS_THREAD_SAFE` | `103` | (`CLS_INIT`) `n = 1` if concurrent `ClsMain()` calls are safe; `n = 0` (or omit) to let host serialize. |
| `CLS_STREAM_MODE` | `104` | (`CLS_INIT`, v0.11) Bitmask in `n` (`ptr = NULL`): `CLS_MODE_STREAMING (1<<0)`, `CLS_MODE_WHOLE_FILE (1<<1)`, `CLS_MODE_BLOCK_SAFE (1<<2)`, `CLS_MODE_DETERMINISTIC (1<<3)`. |
| `CLS_DESC` | `105` | (`CLS_INIT`, v0.11) Short one-line ASCIIZ description (`ptr`, `n = 0`) shown by `arc --list-cls` and `--cls-info`. |
| `CLS_HELP` | `106` | (`CLS_INIT`, v0.11) Concise multi-line ASCIIZ usage & options help (`ptr`, `n = 0`) shown by `arc --cls-info <name>`. |
| `CLS_FULL_READ` | `4096` | Fill buffer `ptr:n` completely (short read only at EOF). `+i` selects stream `i`. Returns `<0` error, `0` EOF, `>0` bytes read. |
| `CLS_PARTIAL_READ` | `5120` | Read available bytes up to `n` (may return `< n` before EOF). `+i` selects stream `i`. Same return contract. |
| `CLS_FULL_WRITE` | `6144` | Write all `n` bytes from `ptr`. `+i` selects stream `i`. **Propagate any negative return verbatim (especially `-9`).** |
| `CLS_PARTIAL_WRITE` | `7168` | Write up to `n` bytes; returns actual count or negative error. |

#### Error / Status Codes
| Constant | Value | Meaning |
|---|---:|---|
| `CLS_OK` | `0` | Success. |
| `CLS_ERROR_GENERAL` | `-1` | Unclassified internal error. |
| `CLS_ERROR_NOT_IMPLEMENTED` | `-2` | Unsupported operation (must be returned for unknown opcodes and unsupported `CLS_PROBE`). |
| `CLS_ERROR_NOT_ENOUGH_MEMORY` | `-3` | Allocation failure / budget exceeded. |
| `CLS_ERROR_READ` | `-4` | Input I/O failure or unexpected EOF / truncation. |
| `CLS_ERROR_WRITE` | `-5` | Output I/O failure. |
| `CLS_ERROR_ONLY_DECOMPRESS` | `-6` | Plugin supports decoding only. |
| `CLS_ERROR_INVALID_COMPRESSOR` | `-7` | Invalid parameter syntax or out-of-range value. |
| `CLS_ERROR_BAD_COMPRESSED_DATA` | `-8` | Corrupt header, bad CRC-32, trailing garbage, or malformed payload. |
| `CLS_ERROR_NO_MORE_DATA_REQUIRED` | `-9` | Host already extracted all needed bytes from a solid block — **propagate verbatim!** |
| `CLS_ERROR_OUTBLOCK_TOO_SMALL` | `-10` | Output buffer insufficient in memory-to-memory helper paths. |

---

### Recommended Framed Container Convention (Dual CRC-32)

For new codecs or precompressors whose native format lacks strict framing, length limits, or integrity checks, wrap every stream in a simple versioned container:

```text
Header (fixed size, little-endian):
  magic[4]       = ASCII tag + '1' (e.g. "DSP1", "WLZ1", "FLC1", "M771")
  version        = uint8_t  (1)
  flags          = uint8_t  (codec options / raw fallback bits)
  block_size     = uint32_t (max uncompressed block size, validated <= max cap)
  header_crc32   = uint32_t (CRC-32 over preceding header bytes)

Repeated Record:
  rec_type       = uint8_t  (0 = REC_EOF, 1 = REC_COMPRESSED, 2 = REC_RAW)
  orig_len       = uint32_t (0 for REC_EOF; strictly validated <= block_size)
  comp_len       = uint32_t (0 for REC_EOF; == orig_len for REC_RAW; bounded against bombs)
  payload_crc32  = uint32_t (CRC-32 over raw/uncompressed bytes — or both orig & comp CRC-32)
  payload[comp_len]
```

**Security & correctness requirements enforced by `tests/test_cls_abi.py`:**
- **Raw fallback (`REC_RAW`)**: if encoding does not shrink a block (or fails to beat raw length), store verbatim as `REC_RAW` so incompressible data never inflates badly.
- **Strict truncation & trailing-byte checks**: missing `REC_EOF`, truncated record, or **extra garbage bytes after `REC_EOF`** must return `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`) or `CLS_ERROR_READ` (`-4`).
- **Corruption detection**: verify header CRC-32 and payload CRC-32 before/after decoding; byte flips in the header or payload must return a negative error (never silent garbage).
- **Hard allocation & size bounds**: reject absurd `block_size` / `orig_len` / `comp_len` before calling `malloc`; guard against integer overflow (`uint64_t` math) and zip-bombs (`MAX_OUT_BYTES` check).
- **Deterministic output**: identical input + params should emit byte-identical output across repeated runs (and across x86-64 / Win64 / ARM64 / RISC-V 64 whenever feasible).
- **Memory hygiene**: zero leaked allocations across repeated `CLS_INIT` → `CLS_COMPRESS` → `CLS_DECOMPRESS` → `CLS_DONE` cycles (check with `RUN_VALGRIND=1`).

---

### Build, Hardening & Multi-Platform Rules

Every bundled plugin must compile cleanly with **only system runtime dependencies** and pass all static hardening checks in [`tests/test_cls_abi.py`](tests/test_cls_abi.py):

| Target | Toolchain / Output | Required Hardening & Export Rules |
|---|---|---|
| **Linux x86-64** | `gcc`/`g++` → `cls/build/linux/cls-<name>.so` | `-O2/-O3 -fPIC -fvisibility=hidden -Wl,--version-script=cls-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s` (exports **`ClsMain` only**, Full RELRO, NX stack, no RPATH, stripped). |
| **Linux ARM64** | `aarch64-linux-gnu-gcc`/`g++` → `cls/build/linux-arm64/cls-<name>.so` | Same ELF hardening flags; guard x86 SIMD (`#if defined(__x86_64__)`) with NEON or scalar fallback. |
| **Linux RISC-V 64** | `riscv64-linux-gnu-gcc`/`g++` → `cls/build/linux-riscv64/cls-<name>.so` | Add rule in [`cls/Makefile.riscv64`](cls/Makefile.riscv64) (pure scalar fallback where x86/ARM asm or SIMD is used; `-latomic` if using 1-byte atomics). |
| **Windows x64** | `x86_64-w64-mingw32-gcc`/`g++` → `cls/build/win64/cls-<name>.dll` | `-shared -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s` + run `python3 cls/common/pe_harden.py <dll>` so PE32+ header has `DllCharacteristics & 0x0160 == 0x0160` (`HIGH_ENTROPY_VA \| DYNAMIC_BASE \| NX_COMPAT`). Exports **`ClsMain` only**; clean imports (`KERNEL32.dll`, `msvcrt.dll`). |

**Allowed Linux `DT_NEEDED` libraries:** `libc.so.6`, `libstdc++.so.6`, `libm.so.6`, `libgcc_s.so.1`, `libpthread.so.0`, `libdl.so.2` (and `libatomic.so.1` on RISC-V 64 only if strictly needed). Never link dynamic third-party `.so`/`.dll` libraries into a plugin.

**Critical link & ABI caveats:**
- **Mixed SSE2/AVX2 translation units**: keep runtime-dispatched `target_sse2.cpp` strictly *before* `target_avx2.cpp` on the link line without LTO (otherwise shared inline helpers may emit AVX2 instructions → `SIGILL` on older CPUs).
- **Rust FFI copies**: `cls/cls-{orz,pco,precomp2}/src/freearc_cls.rs` must stay **byte-identical** to canonical `src/Compression/_CLS/freearc_cls.rs`.
- **Free Pascal**: include `cthreads` first in `uses` on Unix, wrap `ClsMain` in `try ... except`, and keep Win64 DLL heap fixes (`*heap`) for thread safety. Note RISC-V 64 requires FPC `3.3.1` (`ppcrossrv64`).

---

### Contributor Integration Checklist & Verification

1. Create `cls/cls-<name>/` containing `cls-<name>.{c,cpp}` (or Rust/FPC project), `README.md` (options, format, benchmarks, upstream credit), and `arc.ini` alias snippet (optional).
2. Vendor minimal upstream sources in `cls/third_party/<name>/` with `LICENSE` / `NOTICE` preserved verbatim. Do **not** pull CLI `programs/`, test suites, or GPL binaries unnecessarily.
3. Implement `CLS_INIT` (`CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE`, `CLS_STREAM_MODE`, **`CLS_DESC`**, **`CLS_HELP`**), `CLS_DONE`, `CLS_PREPARE_METHOD`, `CLS_COMPRESS`, `CLS_DECOMPRESS`, and optional `CLS_PROBE`.
4. Add build rules in [`cls/Makefile`](cls/Makefile) (`all`, `win64`, `arm64`, plus `pe_harden.py` for Win64) and [`cls/Makefile.riscv64`](cls/Makefile.riscv64).
5. Run verification:
   ```bash
   make -C cls -j4 build/linux/cls-<name>.so build/win64/cls-<name>.dll build/linux-arm64/cls-<name>.so build/linux-riscv64/cls-<name>.so
   python3 tests/test_cls_abi.py                      # All 6 suites: ELF/PE hardening, lifecycle, corruption, probe, -9 propagation
   RUN_VALGRIND=1 python3 tests/test_cls_abi.py       # Optional leak check
   build/linux/arc --cls-dir=cls/build/linux --list-cls
   build/linux/arc --cls-dir=cls/build/linux --cls-info <name>
   # Round-trip test (including empty file, 1 B, incompressible random, large multi-block, -so pipe, -m4x4 if TS=1)
   build/linux/arc a --cls-dir=cls/build/linux -m<name> test.arc sample_dir/
   build/linux/unarc t --cls-dir=cls/build/linux test.arc
   build/linux/unarc x --cls-dir=cls/build/linux test.arc -dpout/ && diff -rq sample_dir/ out/
   wine build/win64/arc.exe --cls-dir=cls/build/win64 --cls-info <name>
   qemu-riscv64 -L /usr/riscv64-linux-gnu build/linux-riscv64/arc --cls-dir=cls/build/linux-riscv64 --cls-info <name>
   ```
6. Update docs: `CLS_64BITS.md` (table + credits), `cls/README.md`, `README.md`, `docs/freearc-c-handbook.html`, `docs/freearc-c-handbook.fr.html`, `docs/freearc-c-handbook.ru.html` + regenerate all three `.lz0.html` (`make handbook`, or `python3 docs/minify_handbook.py <src> <dst>` per language), and (if appropriate) `fpm/common/cls_detect.h` / `fpm/fpm-repack/`.

---

## 5. Third-Party Credits & Licenses (`cls/`)

The core FreeArc-c engine (`arc`, `unarc`, `arc.sfx`, `libunarc`) is licensed under **GPL-2.0**. Bundled and optional `cls-*.so` / `cls-*.dll` plugins are independently compiled dynamic libraries loaded at runtime over the CLS v0.10/v0.11 ABI (`ClsMain`), each carrying the license of its respective upstream project (see individual `LICENSE` / `NOTICE` files under [`cls/`](cls/) and [`cls/third_party/`](cls/third_party/)):

| Plugin | Upstream Repository & Author(s) | Version / Commit | License |
|---|---|---|---|
| `cls-zstd` | [facebook/zstd](https://github.com/facebook/zstd) (Meta) | v1.6.0 | BSD-3-Clause |
| `cls-lz4` | [lz4/lz4](https://github.com/lz4/lz4) (Yann Collet) | v1.12.0 | BSD-2-Clause |
| `cls-zpaq` | [zpaq/zpaq](https://github.com/zpaq/zpaq) / [mattmahoney.net/zpaq](https://mattmahoney.net/zpaq/) (`libzpaq`, Matt Mahoney) | v7.15 | Public Domain / Unlicense |
| `cls-brotli` | [google/brotli](https://github.com/google/brotli) (Google) | v1.2.1 | MIT |
| `cls-bzip3` | [iczelia/bzip3](https://github.com/iczelia/bzip3) (Kamila Szewczyk) | v1.5.5 | LGPL-3.0-or-later |
| `cls-lizard` | [inikep/lizard](https://github.com/inikep/lizard) (Przemysław Skibiński) | v2.2 (`45be437`) | BSD-2-Clause |
| `cls-lzav` | [avaneev/lzav](https://github.com/avaneev/lzav) (Aleksey Vaneev) | v7.2 | MIT |
| `cls-bcm` | [encode84/bcm](https://github.com/encode84/bcm) (Ilya Muravyov) & [IlyaGrebnov/libsais](https://github.com/IlyaGrebnov/libsais) | — | Apache-2.0 (+ LLVM Exceptions for `libsais`) |
| `cls-bitshuffle` | [kiyo-masui/bitshuffle](https://github.com/kiyo-masui/bitshuffle) (Kiyoshi Masui) | — | MIT |
| `cls-reflate` | [madler/zlib](https://github.com/madler/zlib) & [ebiggers/libdeflate](https://github.com/ebiggers/libdeflate) (Eric Biggers) | zlib 1.4, libdeflate 1.27 | zlib / MIT |
| `cls-base64` | [aklomp/base64](https://github.com/aklomp/base64) (Alfred Klomp) | — | BSD-2-Clause |
| `cls-uharc` | [seb3773/uharc](https://github.com/seb3773/uharc) (pure C99 reimplementation inspired by Uwe Herklotz & `roytam1`) | 0.6b | MIT |
| `cls-rz` | [seb3773/RZ-c](https://github.com/seb3773/RZ-c) (pure C11 Razor RZ 1.03.7 reimplementation, zero deps) | 1.03.7 | MIT |
| `cls-sqx` | [seb3773/Squeez-c](https://github.com/seb3773/Squeez-c) (pure ANSI C99 SQX v1.1/v2.0 reimplementation, `-lm` on ELF) | 2.0 | MIT |
| `cls-nintendo` | Original pure C11 bit-exact Yaz0/Yay0/MIO0/LZ10/LZ11 precompressor (zero deps) | 1.0.0 | MIT |
| `cls-wavpack` | [dbry/WavPack](https://github.com/dbry/WavPack) (David Bryant) | `libwavpack` | BSD-3-Clause |
| `cls-kanzi` | [flanglet/kanzi-cpp](https://github.com/flanglet/kanzi-cpp) (Frédéric Langlet) | v2.6.0 | Apache-2.0 |
| `cls-nanozip` | [YadeWira/nanozip-re](https://github.com/YadeWira/nanozip-re) (Yade Bravo / YadeWira) | — | MIT |
| `cls-precomp` | [schnaader/precomp-cpp](https://github.com/schnaader/precomp-cpp) (`preflate`, `Brunsli`, `PackJPG`, `PackMP3`, `giflib`, `bzip2`) | — | Apache-2.0 + codec licenses |
| `cls-xtool` | [Razor12911/xtool](https://github.com/Razor12911/xtool) & [Razor12911/xtool-plugins](https://github.com/Razor12911/xtool-plugins) (`preflate`, `LZ4`, `Zstd`, `minilzo`, CPU `gdeflate`, `xxHash`) | — | Apache-2.0 / MIT / GPL-2.0 (`lzo`) |
| `cls-zlib` | [madler/zlib](https://github.com/madler/zlib) (Jean-loup Gailly & Mark Adler) | v1.4 | zlib |
| `cls-bsc` | [inikep/libbsc](https://github.com/inikep/libbsc) (Ilya Grebnov) | v3.4.1 | Apache-2.0 |
| `cls-lzma2` | [conor42/fast-lzma2](https://github.com/conor42/fast-lzma2) (Conor McCarthy, via [YadeWira/ultra-fast-lzma2](https://github.com/YadeWira/ultra-fast-lzma2)) | v1.2.1 | BSD-3-Clause + Public Domain LZMA2 |
| `cls-webp` | [webmproject/libwebp](https://github.com/webmproject/libwebp) (Google) | v1.6.0 | BSD-3-Clause |
| `cls-unpackmp2` | C99 port by [seb3773](https://github.com/seb3773); format & reference binary by [Shegorat/cls-unpackmp2](https://github.com/Shegorat/cls-unpackmp2) | — | BSD-3-Clause |
| `cls-mp12` | [YadeWira/PMPA](https://github.com/YadeWira/PMPA) (Yade Bravo / YadeWira; pure C99 Layer I/II port) | — | MIT |
| `cls-dds` | Self-contained pure C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-pcap` | Self-contained pure C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-lzham` | [richgel999/lzham_codec_devel](https://github.com/richgel999/lzham_codec_devel) (Rich Geldreich) | v1.1 | Public Domain / MIT |
| `cls-ecm` | [RDCH106/ECM](https://github.com/RDCH106/ECM) (`ecm.c` by Neill Corlett) | — | GPL-3.0-or-later |
| `cls-brunsli` | [google/brunsli](https://github.com/google/brunsli) & [google/brotli](https://github.com/google/brotli) (Google) | — | MIT |
| `cls-balrogg` | [iczelia/balrogg](https://github.com/iczelia/balrogg) (Kamila Szewczyk; `libopus` parser BSD-3-Clause) | — | GPL-3.0 |
| `cls-lzo` | [Oberhumer LZO](http://www.oberhumer.com/opensource/lzo/) (Markus Oberhumer) | 2.10 | GPL-2.0-or-later |
| `cls-packpnm` | [packjpg/packPNM](https://github.com/packjpg/packPNM) (Matthias Stirner) | — | LGPL-3.0 |
| `cls-glza` | [kidq330/GLZA](https://github.com/kidq330/GLZA) (Kennon Conrad) | — | Apache-2.0 |
| `cls-raw16` | [team-charls/charls](https://github.com/team-charls/charls) (Team CharLS, JPEG-LS) | — | BSD-3-Clause |
| `cls-cso` | Self-contained + vendored `preflate` & [lz4/lz4](https://github.com/lz4/lz4) | — | Apache-2.0 / BSD-2-Clause |
| `cls-ktx2` | Self-contained + vendored [facebook/zstd](https://github.com/facebook/zstd), zlib, & [richgel999/miniz](https://github.com/richgel999/miniz) 2.2.0 | 1.6.0 / 2.2.0 | BSD-3-Clause / zlib / MIT |
| `cls-wwise` | [hcs64/ww2ogg](https://github.com/hcs64/ww2ogg) 0.24 + WavPack + [iczelia/balrogg](https://github.com/iczelia/balrogg) | 0.24 | BSD / BSD / GPL-3.0 |
| `cls-mesh` | [zeux/meshoptimizer](https://github.com/zeux/meshoptimizer) (Arseny Kapoulkine) — local patch adds thread-safe `meshopt_encodeIndexBufferVersion` / `meshopt_encodeIndexSequenceVersion` (bitstream unchanged) | v1.3+ (`f098fa617d9e063e47b1729a05bd15ba6e1db9e7`) | MIT |
| `cls-minecraftw` | Self-contained (Hilbert 32×32 concept from [ChaoticTrials/sbk](https://github.com/ChaoticTrials/sbk), MIT) + vendored `preflate` & [lz4/lz4](https://github.com/lz4/lz4) | — | GPL-2.0 / Apache-2.0 / BSD-2-Clause |
| `cls-nest` | Self-contained + vendored `preflate`, [google/brunsli](https://github.com/google/brunsli), [google/brotli](https://github.com/google/brotli), [facebook/zstd](https://github.com/facebook/zstd) | — | Apache-2.0 / MIT / BSD-3-Clause |
| `cls-precomp2` *(opt. Rust)* | [darkskygit/precomp2](https://github.com/darkskygit/precomp2) (DarkSky) | v0.3.4 (`ba299bc`) | Apache-2.0 |
| `cls-paia` *(opt. FPC)* | [YadeWira/PAIA](https://github.com/YadeWira/PAIA) (Yade Bravo / YadeWira) — includes port of [FLIF-hub/FLIF](https://github.com/FLIF-hub/FLIF) v0.4 decoder (Apache-2.0), [libwebp](https://github.com/webmproject/libwebp) 1.5.0 VP8 tables (BSD-3-Clause), & `paiaheap`/BLAKE3 from [YadeWira/PJA](https://github.com/YadeWira/PJA) (MIT) | `73b28a4` | MIT (see [`cls-paia/NOTICE`](cls/cls-paia/NOTICE)) |
| `cls-ppa` *(opt. FPC)* | [YadeWira/PPA](https://github.com/YadeWira/PPA) (Yade Bravo / YadeWira) — vendors [YadeWira/PJA](https://github.com/YadeWira/PJA) 0.9.26 & [YadeWira/pBLAKE3](https://github.com/YadeWira/pBLAKE3) (MIT), [ebiggers/libdeflate](https://github.com/ebiggers/libdeflate) 1.26 (MIT), [zlib-ng/zlib-ng](https://github.com/zlib-ng/zlib-ng) 2.3.3 (zlib), [google/zopfli](https://github.com/google/zopfli) 1.0.3 (Apache-2.0), plus `zlib`/`miniz` ports | v0.9.5 (`960a6dd`) | MIT (see [`cls-ppa/NOTICE`](cls/cls-ppa/NOTICE)) |
| `cls-tovyct` *(opt. FPC)* | [YadeWira/tovyCT](https://github.com/YadeWira/tovyCT) (YadeWira) — vendors [IlyaGrebnov/libsais](https://github.com/IlyaGrebnov/libsais) 2.10.4 (Apache-2.0), [IlyaGrebnov/libbsc](https://github.com/IlyaGrebnov/libbsc) 3.4.0 QLFC subset (Apache-2.0), & `pjablake3` from [YadeWira/PJA](https://github.com/YadeWira/PJA) `542504b` (MIT) | v1.2.0 (`d977e10`) | MIT (see [`cls-tovyct/NOTICE`](cls/cls-tovyct/NOTICE)) |
| `cls-pja` *(opt. FPC)* | [YadeWira/PJA](https://github.com/YadeWira/PJA) (Yade Bravo / YadeWira) — 8 standalone zero-libc C units + Free Pascal codec/model units | v0.9.27 (`63b2386`) | MIT (see [`cls-pja/NOTICE`](cls/cls-pja/NOTICE)) |
| `cls-pco` *(opt. Rust)* | [pcodec/pcodec](https://github.com/pcodec/pcodec) (`pco` crate, Pcodec contributors) | v1.1.0 | Apache-2.0 |
| `cls-balz` | BALZ v1.20 by Ilya Muravyov (SourceForge `balz`, classic ROLZ + CM) | v1.20 | Public Domain (wrapper GPL-2.0) |
| `cls-orz` *(opt. Rust)* | [richox/orz](https://github.com/richox/orz) (Zhang Li; stable Rust port) | v1.6.1 (`29414c6`) | MIT OR Apache-2.0 |
| `cls-paqi` *(opt. Rust)* | [baiango/paqi](https://github.com/baiango/paqi) (pinned core, no `image`/AV2, bit-exact JPEG/BMP/PPM/TGA only) | `cc92e36216d6` | MIT-0 |
| `cls-hatanaka` | RNXCMP by Yuki Hatanaka, Geospatial Information Authority of Japan (via [valgur/hatanaka](https://github.com/valgur/hatanaka); ref. *Hatanaka 2008, Bull. GSI 55, 21–30*) | ver.4.1.0 (`1a20699`) | GSI Terms (see [`cls-hatanaka/LICENSE`](cls/cls-hatanaka/LICENSE)) |
| `cls-mcm` | [mathieuchartier/mcm](https://github.com/mathieuchartier/mcm) by Mathieu Chartier (adapted C++17 in-memory engine) | v0.84 (`1c44c95`) | GPL-3.0 (see [`cls-mcm/LICENSE`](cls/cls-mcm/LICENSE)) |
| `cls-lz6` | [YadeWira/lz6](https://github.com/YadeWira/lz6) (`lib/` only: `entropy/` & `hc2/` by Yade Bravo, `lz6`/`lz6hc`/`lz6frame`/`xxhash` by Yann Collet & Przemyslaw Skibinski; no GPL `programs/`) | v2.5.0 (`fff97bf`) | MIT + BSD-2-Clause (see [`cls-lz6/NOTICE`](cls/cls-lz6/NOTICE)) |
| `cls-zxc` | [hellobertrand/zxc](https://github.com/hellobertrand/zxc) by Bertrand Lebonnois & contributors (library only + rapidhash by Nicolas De Carli) | v1.1.0 (`bc4df80`) | BSD-3-Clause + MIT (see [`cls-zxc/NOTICE`](cls/cls-zxc/NOTICE)) |
| `cls-misa77` | [welcome-to-the-sunny-side/misa77](https://github.com/welcome-to-the-sunny-side/misa77) by Shreyas Ghildiyal (pre-1.0 pinned `M771` v1 wrapper) | v0.9.1 (`5769bd9b`) | MIT (see [`cls/third_party/misa77/LICENSE`](cls/third_party/misa77/LICENSE)) |
| `cls-wlz4` | [icodywu/WZIP](https://github.com/icodywu/WZIP) by Yingquan (Cody) Wu (`WLZ4.c` only; portions derived from LZ4 by Yann Collet) | v1.3.0 (`51865d5`) | BSD-2-Clause (see [`cls/third_party/wlz4/LICENSE`](cls/third_party/wlz4/LICENSE), [`NOTICE`](cls/third_party/wlz4/NOTICE)) |
| `cls-decalpha` | Self-contained clean-room C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-dispack` | [YadeWira/PArc](https://github.com/YadeWira/PArc) clean-room `dispack` (`parc_dispack.pas` + `parc_dispack_walk.inc`, pure-C99 port) | `9f160f23` | MIT (see [`cls-dispack/LICENSE`](cls/cls-dispack/LICENSE)) |
| `cls-flac` | Self-contained pure-C99 RFC 9639 decoder/re-encoder (FreeArc-c) | — | GPL-2.0 |
| `cls-zipnn` | Self-contained pure-C99 exponent-rotation precompressor (technique inspired by IBM Research [`zipnn/zipnn`](https://github.com/zipnn/zipnn), Apache-2.0) | — | GPL-2.0 |

