# cls-tovyct — FreeArc-c CLS v0.11 plugin for tovyCT 1.2.0

Native 64-bit Free Pascal plugin `cls-tovyct` wrapping **YadeWira/tovyCT
1.2.0** (MIT, pinned commit `d977e10d67f3e6a101aa796a8cfc3cea320d09cd`) for
general-purpose text/data compression: BWT + libbsc QLFC entropy coding plus
tovyCT's reversible text transform (capital folding and a frequent-word
dictionary). Streams use tovyCT format v4 (frozen), v5 (segmented entropy
payload) or v6 (fast QLFC coder) inside the hardened TVC1 v1 container.

Targets: Linux x86_64 (`build/linux/cls-tovyct.so`), Windows x64
(`build/win64/cls-tovyct.dll`), Linux ARM64 (`build/linux-arm64/cls-tovyct.so`).

## Options (`-mtovyct:...`)

Keys are case-insensitive, separated by `:`, `key=value`. Unknown keys, empty
segments (`::`), a leading or trailing `:`, missing values, multiple `=`,
unknown size suffixes and out-of-range values are rejected with
`CLS_ERROR_INVALID_COMPRESSOR` (`-7`). `b > maxout` is rejected with `-7`.

| Option | Default | Range / values | Effect |
|---|---:|---|---|
| `b=<size>` | `16m` | `64k..256m`, `<= maxout` | Chunk (record) size (`CLS_BLOCK`) |
| `maxout=<size>` | `256m` | `1m..512m`, `>= b` | Decode anti-bomb output cap |
| `blog=<16..27>` | `23` | `16..27` (8 MiB by default) | Internal tovyCT block log; `27` is accepted and uses the largest block log tovyCT 1.2.0 supports (`26`) |
| `c=<1..3>` / `coder=<1..3>` | `1` | `1` static (v4), `2` adaptive (v4), `3` fast (v6) | QLFC coder |
| `text=<0\|1\|2>` | `1` | `0` off, `1` auto, `2` try both | Text transform |
| `nosamp=<0\|1>` | `0` | `0`/`1` | `no_samples` (smaller stream, serial decode) |
| `seg=<1..8>` | `1` | `1..8` | Independent entropy segments (v5 when `>= 2`) |
| `digest=<0\|1>` | `0` | `0`/`1` | Internal BLAKE3-128 stream digest |
| `t=<1..8>` | `1` | `1..8` | Internal tovyCT worker threads (`1` avoids oversubscription under `-m4x4`) |
| `verify=<0\|1>` | `1` | `0`/`1` | Check `raw_crc32` of decoded records |
| `preset=<fast\|compact\|max>` | — | `fast`=`c=3`, `compact`=`c=1`, `max`=`c=2:text=2` | Convenience preset, applied in order of appearance |

Canonical form returned by `CLS_PREPARE_METHOD`:
`c=<1..3>:b=<size>:maxout=<size>:blog=<16..27>:text=<0..2>:nosamp=<0|1>:seg=<1..8>:digest=<0|1>:t=<1..8>:verify=<0|1>`.

## Direct use and `arc.ini`

Put `cls-tovyct.so` (Linux/ARM64) or `cls-tovyct.dll` (Windows) beside `arc`,
`unarc` and `unarc.dll`. No `arc.ini` entry is required:

```sh
arc a -cfg- -mtovyct archive.arc files/
arc a -cfg- -mtovyct:c=2:text=2 archive.arc files/
arc a -cfg- -mtovyct:c=3+lzma archive.arc files/
```

The optional `arc.ini` shipped here adds aliases: `tovyctfast = tovyct:c=3`,
`tovyctcompact = tovyct:c=1`, `tovyctmax = tovyct:c=2:text=2`. It is loaded
automatically when placed beside `arc` (omit `-cfg-`), or with `-cfg arc.ini`.
It deliberately does **not** define an alias named `tovyct`: FreeArc-c would
shadow the CLS plugin method with that alias and expand it recursively,
degrading `-mtovyct` and breaking aliases such as `tovyctmax`. Use `-mtovyct`
/ `-mtovyct:...` directly for the unwrapped method.

## TVC1 v1 container

Streams are independent of the host, the read chunking and the architecture.
Every record is either stored raw (`REC_RAW`) or as a native tovyCT stream
(`REC_TVCT`) when the tovyCT stream is strictly smaller than the raw chunk;
otherwise the chunk is stored raw.

### Stream header (12 bytes)

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 4 | magic | `TVC1` |
| 4 | 1 | version | `1` |
| 5 | 1 | flags | `0` (rejected otherwise) |
| 6 | 2 | reserved | `0` (rejected otherwise) |
| 8 | 4 | hdr_crc32 | IEEE CRC-32 of bytes `[0..7]` |

### Records (20-byte header + payload)

| Offset | Size | Field | Notes |
|---:|---:|---|---|
| 0 | 1 | kind | `0x00` raw, `0x01` tovyCT (v4/v5/v6), `0xFF` end |
| 1 | 3 | reserved | `[0,0,0]`, rejected otherwise |
| 4 | 4 | raw_len | u32 LE |
| 8 | 4 | pay_len | u32 LE |
| 12 | 4 | raw_crc32 | IEEE CRC-32 of the raw chunk |
| 16 | 4 | pay_crc32 | IEEE CRC-32 of the stored payload |

Format invariants:

- Empty input produces a 12-byte header + 20-byte `REC_END` = 32 bytes.
- `REC_RAW`: `raw_len == pay_len` and `raw_crc32 == pay_crc32`.
- `REC_TVCT`: `pay_crc32` is verified **before** the tovyCT decoder runs; the
  stream's own declared size is compared with `raw_len`; the decoded size must
  equal `raw_len`; `raw_crc32` is verified when `verify=1`.
- `REC_END`: every field is zero. Any trailing byte after `REC_END` is
  rejected with `-8`.
- Lengths are checked against `maxout` before any read or allocation, so a
  forged `0xFFFFFFFF` length fails immediately without OOM. Payloads are read
  in 256 KiB slices (`IO_QUANTUM`) and arrays grow slice by slice.
- Trailing `REC_END` check uses `CLS_PARTIAL_READ` (falls back to
  `CLS_FULL_READ` on `-2`); all negative callback codes, including
  `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`), are propagated verbatim on header,
  record header, payload and `REC_END` reads/writes.
- Decode failures return `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`); option errors
  return `-7`.

### Guard policy

`tvct_set_guard(1)` and `GuardEnable` are **never called** and are absent from
all three binaries. tovyCT's guard-page module is linked only because
`tvct.codec` uses its allocation helpers (`GuardAlloc`/`GuardFree`/`GuardRun`
with the guard off: `GuardRun` simply calls its callback). The host's signal
handlers are never touched. Hostile-input safety comes from the bounded
container checks above, the pre-decoder CRC, `maxout`, and tovyCT's own bounds.

## CLS v0.11 integration

- Exports only `ClsMain` (`cdecl`) on all three platforms.
- `CLS_ID = "tovyct"`, `CLS_VERSION = "1.2.0-cls1"`, `CLS_THREAD_SAFE = 1`.
- `CLS_STREAM_MODE = CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE |
  CLS_MODE_DETERMINISTIC` (`13`). A `-2` from an old CLS v0.10 host is ignored;
  other callback errors are propagated.
- `CLS_PROBE` returns `CLS_ERROR_NOT_IMPLEMENTED` (`-2`): tovyCT has no single
  input magic to detect.
- `CLS_PREPARE_METHOD`: validates options (`-7` on error), calls `CLS_BLOCK`
  (`min(b, INT_MAX)`), `CLS_MEMORY` (≈ `12 × 2^blog × t + 32 MiB`, clamped to
  `INT_MAX`), `CLS_DECOMPRESSION_MEMORY` (≈ `9 × 2^blog × t + 16 MiB`, clamped
  to `INT_MAX`), `CLS_EXPAND_DATA = 1`, and canonicalizes the parameters
  through `CLS_SET_PARAMSTR` (`-2` tolerated, other errors propagated).
- Exceptions are confined inside `ClsMain`: `EOutOfMemory` returns `-3`, other
  exceptions `-1`. There is no stdout/stderr output and no `Halt`/`ExitProcess`.

### Source layout

| File | Role |
|---|---|
| `cls_tovyct.lpr` | library entry, CLS dispatch, exception confinement, only `ClsMain` exported |
| `tovyct_opts.pas` | options, bounds, canonical parameter string, `CLS_BLOCK`/memory estimates |
| `tovyct_io.pas` | CLS callback I/O helpers, 256 KiB slices, verbatim negative codes |
| `tovyct_codec.pas` | tovyCT codec glue (`TBufferStream`, `TCodecOptions`, chunk compress/decode) |
| `tovyct_tvc1.pas` | TVC1 v1 framing, CRC-32, bounds, record validation |
| `tovyct_probe.pas` | `CLS_PROBE` returns `-2` |
| `tovyct_heap.pas` | Windows DLL heap (`HeapAlloc`) for FPC 3.2.2 |

### Thread safety and determinism

- On Unix, `cthreads` is the first unit, `IsMultiThread := True` is set, and
  the plugin keeps no shared mutable state. libbsc's static QLFC model table is
  initialized once in `CLS_INIT` (`bsc_coder_init(0)`) before any worker can
  compress. Each call is self-contained; `t=1` is the default so external
  `-m4x4` parallelism is not oversubscribed.
- On Windows x64, `tovyct_heap.pas` is the first unit of the library: it
  replaces FreePascal 3.2.2's DLL heap with the process heap (`HeapAlloc`),
  avoiding the deadlock/crash when a short-lived loader thread ends while the
  DLL stays loaded (`unarc.dll`, 7-Zip).
- Streams are deterministic: identical input and parameters give identical
  bytes, independent of read chunking, thread count and architecture.
  `verify.sh` builds a small stream driver (`verify_tvc1_dump.c`) for all
  three targets and asserts that the TVC1 streams it produces are
  byte-identical across Linux x86_64, Linux ARM64 (QEMU) and Win64 (Wine),
  for two vectors: `c=2:text=2:seg=4:digest=1:b=64k` (v5, text transform,
  segments, digest, multi-record) and `c=3:text=2:t=2` (v6 fast QLFC, AVX
  dispatch on x86-64, two internal threads).
- `verify.sh` runs the adversarial harness with 4 concurrent
  compress/decompress threads and checks no deadlock and bit-exact results.

## Build

```sh
make            # all: linux, win64, arm64
make linux      # build/linux/cls-tovyct.so
make win64      # build/win64/cls-tovyct.dll
make arm64      # build/linux-arm64/cls-tovyct.so
make verify     # ./verify.sh
make clean
```

- C kernels (`tvct_kernels.c`, `tvct_text.c`, `tvct_guard.c`, `tvct_crc.c`),
  libsais and the libbsc QLFC coder are compiled from `upstream_tovyct/` with
  `-O3 -ffunction-sections -fdata-sections -fPIC` on Linux/ARM64 (no `-fPIC`
  on Win64), `-DTVCT_PORTABLE`, `-DLIBBSC_NO_UNALIGNED_ACCESS`, and **no
  `-march=native`**.
- On x86-64 (Linux and Windows) a second copy of `qlfc.cpp` is compiled with
  `-mavx`, its symbols renamed `tvct_avx_*`, and `coder.cpp` selects it at run
  time when the CPU supports AVX; the produced bytes are identical either way.
- Upstream `tvct.bsc.pas` carries `{$LINKLIB stdc++}`. The compiled C++ subset
  needs no libstdc++ (only C allocation and memory functions), so the Makefile
  provides an empty `libstdc++.a` in the object directory; the linker is
  satisfied and no `libstdc++.so.6` NEEDED entry is added.
- ARM64: the preinstalled aarch64 cross RTL lacks `Classes` (needed by
  `tvct.codec`'s `TStream`). The Makefile compiles `Classes` and `cthreads`
  from the installed FPC 3.2.2 sources into `build/obj/linux-arm64/rtl-extra/`
  when the base RTL lacks `classes.ppu`; upstream sources are not modified.
- FPC flags: `-O3 -n -Mobjfpc -dTVCT_LIBSAIS`; Linux/ARM64 link with
  `-Cg -k-z -knoexecstack`; all binaries are stripped with `--strip-unneeded`.

## Binary hygiene (measured by `./verify.sh`)

| Artifact | Size | Exports | NEEDED / imports | GNU_STACK |
|---|---:|---|---|---|
| `build/linux/cls-tovyct.so` | 1 516 080 B | `ClsMain` | `libc.so.6`, `ld-linux-x86-64.so.2` | `RW` |
| `build/win64/cls-tovyct.dll` | 3 119 744 B | `ClsMain` | `kernel32.dll`, `oleaut32.dll`, `user32.dll`, `msvcrt.dll` | n/a |
| `build/linux-arm64/cls-tovyct.so` | 1 550 728 B | `ClsMain` | `libc.so.6` | `RW` |

- No RPATH/RUNPATH; no `libstdc++`, `libm`, `libpthread`, `libdl`, `libgcc_s`,
  `libwinpthread` or `libstdc++-6.dll` dependency. `ld-linux-x86-64.so.2` is the
  standard dynamic loader, referenced by `__tls_get_addr` from upstream
  `tvct_guard.c`'s `__thread` variables.
- `tvct_set_guard` / `GuardEnable` absent from sources and binaries.

## Measured ratios

Single-file archives made with the bundled FreeArc-c (`arc a -cfg-`, one file,
archive bytes including FreeArc header overhead), fixtures generated
deterministically by `verify.sh`:

| Fixture | Raw | `-m9` | `c=3` | `c=1` | `c=2:text=2` | `seg=4` |
|---|---:|---:|---:|---:|---:|---:|
| `doc_en.txt` (English documentation) | 1 500 000 | 305 499 | 299 328 | 297 117 | **291 874** | 298 071 |
| `code_logs.txt` (source + structured logs) | 500 006 | 53 491 | 48 355 | 47 572 | **46 350** | 47 574 |
| `mixed.bin` (mixed binary/text) | 300 000 | 281 882 | 284 862 | 281 383 | **280 561** | 281 385 |
| `noise.bin` (pure random 128 KiB) | 131 072 | — | raw fallback | raw fallback | raw fallback | raw fallback |
| `empty.bin` | 0 | — | 32-byte stream | 32-byte stream | 32-byte stream | 32-byte stream |

`-mtovyct:c=2:text=2` is strictly smaller than `-m9` on `doc_en.txt`
(291 874 < 305 499, −4.5 %) and on `code_logs.txt` (46 350 < 53 491,
−13.3 %). Pure random noise falls back to `REC_RAW` as required; the empty file
produces the minimal 32-byte TVC1 stream. Values are archive sizes from the
last verification run; FreeArc stores file metadata in its archive header, so
the total can move by ±1 byte between runs while the TVC1 streams themselves
are bit-identical (asserted across targets).

## Verification

`./verify.sh` rebuilds all three targets, checks binary hygiene, generates the
fixtures, runs bit-exact `arc`/`unarc` round-trips for `c=1`, `c=2`, `c=3`
(v6), `seg=4` (v5), `seg=8:c=3`, `text=0|1|2`, `nosamp=1`, `digest=1`,
`blog=20`, `blog=27`, `b=64k`, `verify=0`, `t=8`, `t=4:c=2:text=2` and
`preset=max`, asserts the ratio against `-m9`, checks the `arc.ini` aliases,
`-mt4 -m4x4:b256k:tovyct:c=3`, a solid `-s100m` archive with selective
single-file extraction (`-9`), `unarc p` (stdout bit-exact, stderr empty),
rejects 21 invalid options, runs Wine Win64 (`arc.exe`, `unarc.exe`, `unarc.dll` through
`verify_host_dll.c`, which runs `unarc_run` in three successive short-lived
worker threads that exit while the DLL stays loaded and checks all three
extractions), QEMU ARM64 (`arc`, `unarc`), bidirectional
cross-compatibility Linux x86_64 ↔ Win64 and Linux x86_64 ↔ Linux ARM64,
compares TVC1 streams byte-for-byte across x86_64 / ARM64 / Win64 for the v5
and v6 vectors, runs the
adversarial C harness (`verify_harness.c`, 462 checks, including isolated
per-read-call error propagation and 4 concurrent threads), and confirms the
main repository gains no path from this plugin (the script snapshots
`git status -s` before and after; any external concurrent modifications are
reported but never reverted).

## Known limits

- tovyCT 1.2.0's frozen stream format accepts block logs 16..26. `blog=27` is
  accepted by the option parser (matching the requested range) and uses 26.
- `-mtovyct` alone runs only the tovyCT codec; for mixed binary/text archives
  pair it with LZMA (`-mtovyct:c=2:text=2+lzma`), as the `mixed.bin` row shows
  (tovyCT wins by only 0.5 % there, and `c=3` is slightly larger than `-m9` on
  binary data).
- `CLS_PROBE` always answers `-2` (no input magic).
- `verify=0` skips the container `raw_crc32` check (both for `REC_TVCT` outputs
  and `REC_RAW` payloads); the structural record invariant
  `raw_crc32 == pay_crc32` and the pre-decoder `pay_crc32` check on `REC_TVCT`
  are always enforced.
- `t>1` is deterministic and supported, but the default `t=1` is recommended
  when FreeArc-c already runs `-m4x4` in parallel.
- `-mtovyct:` with a trailing colon is normalized to no parameters by
  FreeArc-c's method parser before the plugin sees it; the plugin itself
  rejects a trailing `:` in the parameter string (checked by the harness).

## Credits and licenses

- tovyCT 1.2.0 © 2026 YadeWira, MIT — see `LICENSE` and `NOTICE`.
- Bundled third-party code: libsais 2.10.4 (Apache-2.0), libbsc 3.4.0 QLFC coder
  (Apache-2.0), pjablake3 (MIT) — see `NOTICE`.
- CLS v0.11 SDK binding: `cls.pas` copied verbatim from `src/Compression/_CLS/cls.pas`.
- Pinned upstream commit:
  `d977e10d67f3e6a101aa796a8cfc3cea320d09cd`
  (`https://github.com/YadeWira/tovyCT.git`).
