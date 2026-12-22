# cls-nanozip (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **NanoZip** ([`YadeWira/nanozip-re`](https://github.com/YadeWira/nanozip-re), MIT License) CLS plugin exposing the **`lzpf`**, **`lzhd`**, **`lzhds`**, **`optimum1`**, **`optimum2`**, and **`cm`** engines for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`) with no external executable, no temporary files, and no stdio output.

- **CLS ID / Version**: `cls.nanozip.10` (`1.0.0`), MIT License (see [`third_party/nanozip/LICENSE`](../third_party/nanozip/LICENSE))
- **Windows x64**: `cls-nanozip.dll`
- **Linux x86_64 & ARM64**: `cls-nanozip.so`
- **Thread safety (`CLS_THREAD_SAFE = 0`)**: upstream NanoZip engines use global state; all `ClsMain` calls are serialized by a lightweight OS mutex (`CRITICAL_SECTION` on Windows, `pthread_mutex_t` on Linux/ARM64), so parallel FreeArc pipelines such as `-mt4 -m4x4` run safely without data races.

## Modes (`-mnanozip:<mode>`)

| Mode | NanoZip CLI equiv. | Internal pipeline | Typical use case | Memory est. `mem=128m, b=16m` (MiB comp / decomp) |
|---|---|---|---|---|
| `f` | `-cf` | `lzpf` variant A (literals, arithmetic LZ77, audio/image prefilters, exe filter, 32 KiB blocks) | Fast logs & binaries | `68 / 66` |
| `F` | `-cF` | `lzpf` variant B (24-bit hash, 8 KiB buffer; subtracts 64 MiB window budget) | Fast larger text/binaries | `132 / 130` |
| `d` | `-cd` | `lzhd` (LZ77 + record modeling, text transforms, exe filter, audio/image, `<= 1 MiB` blocks) | Balanced speed / ratio | `80 / 72` |
| `D` | `-cD` | `lzhds` (`lzhd` + extended context) | Stronger LZ balance | `103 / 72` |
| `o` | `-co` **(default)** | `optimum1` (exe filter, text/dictionary pipeline, audio/image, param1/2, param14/15, LZ/BWT selector, bucketed BWT) | Text, XML, x86/x64 PE | `154 / 150` |
| `O` | `-cO` | `optimum2` (optimum2 parser variant of `o`) | Text, XML, x86/x64 PE | `172 / 168` |
| `c` | `-cc` | `CM` (context mixing) + full preprocessing pipeline (text/dict, audio/image, param1/2, exe) | Maximum ratio (high CPU/RAM) | `172 / 176` |

- Working-set estimates cover window/ring buffers, hash/match-finder tables, `mem`-scaled CM tables, model contexts, engine scratch, and plugin `3 * chunk` streaming buffers, reported back to FreeArc via `CLS_MEMORY` and `CLS_DECOMPRESSION_MEMORY`.
- Incompressible chunks automatically fall back per chunk to **`STORED`** records (zero data expansion beyond the framing header and CRC-32).
- Upstream `NZ_NO_SELFCHECK` double-pass verification is omitted since FreeArc validates CRC-32 and supports `unarc t`.

## Parameters

Syntax: `-mnanozip:<params>` where parameters are separated by `:` (or `,`):

| Parameter | Values | Default | Description |
|---|---|---|---|
| `<mode>` / `m=` / `mode=` | `f`, `F`, `d`, `D`, `o`, `O`, `c` (also accepts `-cf`..`-cc`) | `o` | Compression engine mode |
| `mem=` (or `m=` starting with a digit) | `16m`–`1024m` | `128m` | Engine memory budget (binary `k`/`m`/`g` suffixes, bare integer = bytes) |
| `b=` | `64k`–`256m` | `16m` | Independent streaming `NZPK` chunk size |

Invalid, empty, malformed, out-of-range, or overflowing parameters (including trailing empty separators like `o:`) cleanly return `CLS_ERROR_INVALID_COMPRESSOR` from `CLS_PREPARE_METHOD`.

## Stream Format (`NZPK` v1)

- **16-byte stream header**: `"NZPK"`, version `1`, mode, reserved zero flags, `block_size` (`uint32` LE, validated strictly within `64 KiB..256 MiB`), reserved zero field.
- **Chunk records**: type (`1` = chunk, `0` = EOF), flags (`bit 0 = STORED`), `raw_size`, `comp_size`, IEEE `crc32`, followed by `comp_size` payload bytes. Truncated or trailing post-EOF data is rejected as `CLS_ERROR_BAD_COMPRESSED_DATA`.
- **15-byte compressed chunk codec header**: `[mode][a_bits][b_bits][window u32][mem u32][hcrc u32]` (little-endian; `hcrc` covers the first 11 bytes). At decode time, `hcrc`, `mem` (`16m..1024m`), `mode`, `window`, and `(a_bits, b_bits)` are validated against `pick_window(mode, mem, expected_out)` and `pick_cm_tune(mem, expected_out)` before allocation.
- Pure CLS callback I/O (`CLS_PARTIAL_READ` loop tolerating tiny partial reads + `CLS_FULL_WRITE`), with defensive bounds (`chunk <= 256 MiB`, `window <= 512 MiB`, `a_bits <= 30`, `b_bits <= 26`, `decr <= 3`, 4-byte decode tail slack).

## Embedded Table Packing (`lz0`)

The `optimum1`/`optimum2` engines and text-transform dictionary in `nanozip-re` originally embedded `~804 KB` of static lookup data (`kOptimumColdStateB64` + `kOptimum2ColdStateRleB64` + two duplicate copies of `kCharDictBig_{Initial,Lo,Hi}`). To keep `.so`/`.dll` binaries compact with zero external build dependencies:

- `kCharDictBig_{Initial,Lo,Hi}` (`163,840 B`) is deduplicated into a single shared instance served by [`nz_cd_texttransform_dict.cpp`](../third_party/nanozip/src/nz_cd_texttransform_dict.cpp) to [`nz_text_transform.cpp`](../third_party/nanozip/src/nz_text_transform.cpp).
- All three tables are pre-compressed offline with [`seb3773/lz0`](https://github.com/seb3773/lz0) (`lz0 c -9 --raw --c-header`):
  - [`nz_optimum_cold_lz0.h`](../third_party/nanozip/include/nz_optimum_cold_lz0.h): `346,456 B` base64 (`259,840 B` raw) -> **`683 B`**
  - [`nz_optimum2_cold_lz0.h`](../third_party/nanozip/include/nz_optimum2_cold_lz0.h): `129,760 B` base64 (`97,320 B` RLE) -> **`755 B`**
  - [`nz_char_dict_big_lz0.h`](../third_party/nanozip/include/nz_char_dict_big_lz0.h): `327,680 B` duplicated (`163,840 B` unique) -> **`58,394 B`**
- At runtime, each table is decompressed once into memory via thread-safe C++11 function-local static initialization using the MIT single-header [`lz0dec_min.h`](../third_party/nanozip/include/lz0dec_min.h) (zero globals, zero internal allocations), with zero throughput loss on encode/decode hot loops and bit-exact table parity.

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-nanozip.so` (`862,664 B`)
- `cls/build/win64/cls-nanozip.dll` (`1,342,464 B`)
- `cls/build/linux-arm64/cls-nanozip.so` (`788,968 B`)

Requirements: `g++`, `x86_64-w64-mingw32-g++` (GCC 12+, win32 thread model), `aarch64-linux-gnu-g++` (`-std=c++17`). ARM64 uses pure scalar fallbacks (no unguarded x86 intrinsics).

## Usage Examples

Copy `cls-nanozip.so` (Linux) or `cls-nanozip.dll` (Windows x64) beside `arc` / `unarc` / `unarc.dll` (or into your `arc.ini` directory):

```bash
# Default: optimum1, mem=128m, chunk=16m
arc a -cfg- -mnanozip archive.arc folder/

# Explicit modes and chunk sizes
arc a -cfg- -mnanozip:o:mem=64m:b=1m archive.arc folder/
arc a -cfg- -mnanozip:O:mem=128m archive.arc folder/
arc a -cfg- -mnanozip:c:mem=256m:b=16m archive.arc folder/
arc a -cfg- -mnanozip:f:b=1m archive.arc folder/
unarc x -cfg- -y -dpout/ archive.arc

# Multi-threaded FreeArc pipeline (serialized cleanly by internal mutex)
arc a -cfg- -mt4 -m4x4:b1m:nanozip:o archive.arc folder/

# Optional arc.ini presets: nzfast, nzfastbig, nzmid, nzmidbig, nzopt, nzopt2, nzcm
arc a -mnzopt archive.arc folder/
arc a -mnzcm archive.arc folder/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

## Verification

- Upstream engines are stripped of all debug/trace/stdio (`FILE*`/`fprintf`/`fwrite`/`NZ_ENV`/`NZO2_*`) while preserving bit-exact codecs and stream contracts.
- Multi-platform integration checks (`f`/`d`/`o`/`O`/`c`, chunking, `-m4x4` serialization, invalid option rejection, Win64/Wine + `unarc.dll`, Linux ARM64 QEMU, and malformed `NZPK` header rejection tested by the `cls_probe` harness — note the plugin itself returns `CLS_ERROR_NOT_IMPLEMENTED = -2` on `CLS_PROBE`) are verified by [`tests/test_cls.sh`](../../tests/test_cls.sh).
