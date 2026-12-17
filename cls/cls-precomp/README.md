# cls-precomp

Native FreeArc CLS v0.10 plugin (`cls.precomp.10`, version `1.0.0`) that runs
[precomp-cpp](https://github.com/schnaader/precomp-cpp) inside the process.
Input, output, and every temporary Precomp opens are `MemFile` buffers.
The plugin does not spawn `precomp` and does not create files in the working
directory or in `/tmp`.

`cls-reflate` is the streaming DEFLATE/zlib/gzip/zip/PNG codec. `cls-precomp`
covers that family through preflate and also JPEG (Brunsli, with PackJPG as
fallback), MP3 (PackMP3), GIF (giflib), and bzip2. Precomp always runs in
`-cn` mode (no on-the-fly LZMA2 or bzip2 recompression). Pair it with a later
FreeArc codec (`srep+lzma`, `zstd`, and so on) to compress the expanded bytes.

## Build

From workspace root (`make -C cls all-platforms`), outputs are:

| Target | File | Bytes |
| --- | --- | --- |
| Linux x86_64 | `cls/build/linux/cls-precomp.so` | 1893896 |
| Windows x64 | `cls/build/win64/cls-precomp.dll` | 2874368 |
| Linux ARM64 | `cls/build/linux-arm64/cls-precomp.so` | 1762528 |

The wrapper (`cls-precomp.cpp`) and VFS (`mem_file.cpp`) compile with `-O3 -Wall -Wextra -Wno-unused-parameter`. Upstream C and C++ compile with `-w` and `-fsigned-char` (required on ARM64, where `char` is unsigned).

The Win64 DLL imports `KERNEL32.dll` and `msvcrt.dll` only. It does not need `libgcc_s_*.dll`, `libstdc++-6.dll`, or `libwinpthread-1.dll`. The MinGW toolchain uses the win32 thread model, so the plugin uses a `CRITICAL_SECTION` on Windows and `pthread_mutex_t` on POSIX. `CLS_THREAD_SAFE` is `0`: FreeArc may call the plugin from several threads, and the plugin runs those calls one at a time. `precomp_reset_state()` runs around every chunk so globals, the recursion stack, and the virtual files do not leak into the next chunk.

Brotli links the shared `cls/third_party/brotli` build objects. zlib uses the precomp-bundled snapshot under `third_party/precomp/contrib/zlib`.

## Framing

`PCPC` version 1. A 16-byte header stores the chunk size (`b=`, default 16 MiB,
range 1 MiB .. 256 MiB). Each record is 16 bytes plus a payload. Bit 0 of the
flags byte is `STORED` when Precomp found nothing to expand. A precompressed
payload is often larger than the raw chunk; that is expected. The CRC-32 is
the IEEE CRC of the restored raw bytes. A 16-byte zero record ends the stream,
and any byte after it is rejected.

## Options

Separate options with `:` or `,`. Unknown options, duplicates, a trailing
separator, and out-of-range values return `CLS_ERROR_INVALID_COMPRESSOR`.

| Option | Meaning |
| --- | --- |
| `b=<size>` | Chunk size. Suffixes `k`, `m`, `g`. Default `16m`. |
| `fast` / `nofast` | Fast scan. Cannot be combined with `intense` or `brute`. |
| `intense` / `nointense` | Intense deflate search. |
| `brute` / `nobrute` / `nobrutemode` | Brute deflate search. Intense and brute may both be on. |
| `d=<0..10>` or `depth=` | Recursion depth. Default `10`. `0` disables recursion. |
| `min=<bytes>` | Minimum identical run. Default `4`. |
| `pdf` `zip` `gzip` `png` `gif` `jpg` `mp3` `swf` `bzip2` `base64` | Enable a scanner. `no...` disables it. Base64 defaults to on, matching the CLI. |
| `brunsli` / `nobrunsli` | Brunsli for JPEG. Default on. |
| `brotli` / `nobrotli` | Brotli for JPEG metadata when Brunsli is used. Default off. |
| `packjpg` / `nopackjpg` | PackJPG, including the fallback when Brunsli fails. Default on. |
| `mjpeg` / `nomjpeg` | Motion-JPEG Huffman table injection. Default on. |
| `bmp` / `nobmp` | PDF BMP wrapper. Default off. |
| `progonly` / `alljpg` | Progressive JPEG only, or every JPEG. Default `alljpg`. |

`arc.ini` in this directory adds `precomp_fast`, `precomp_intense`,
`precomp_media`, `precomp_lzma`, and `precomp_zstd`.

## Examples

```bash
arc a -mprecomp archive.arc file.gz
arc a -mprecomp:b=1m:d=3 archive.arc file.png
arc a -mprecomp:nobrunsli archive.arc photo.jpg
arc a -mprecomp+srep+lzma archive.arc file.gz
arc a -mprecomp+zstd archive.arc file.gz
unarc x archive.arc
```

Copy `cls-precomp.so` or `cls-precomp.dll` next to `arc`, `unarc`, `arc.sfx`,
and `unarc.dll`.

## Codecs

- preflate 0.3.5: PDF, ZIP, gzip, PNG (single and multi-IDAT), zlib, SWF
- Brunsli + brotli metadata, PackJPG 2.5k fallback, MJPEG Huffman injection
- PackMP3 1.0g (MPEG-1 Layer III)
- giflib
- bzip2 stream expansion
- configurable Base64

PackJPG and PackMP3 are called through `pjglib_init_streams` /
`pjglib_convert_stream2mem` and `pmplib_init_streams` /
`pmplib_convert_stream2mem` (`in_type = 1`). Those libraries allocate the
output with `malloc`; the port releases it with `free`.
