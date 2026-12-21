# cls-mcm - FreeArc-c CLS v0.11 plugin "mcm" (mcm v0.84)

`cls-mcm` is a 64-bit CLS v0.11 plugin for FreeArc-c. It wraps adapted
sources of the MCM file compressor (`mathieuchartier/mcm` v0.84, GPL-3.0,
upstream commit `1c44c95a3c90df01939757a8cceb556d8b55a7d0`).

**Important compatibility note:** the `MCM1` v1 container of this plugin is
**not wire-compatible** with the old closed-source 32-bit FileForums
`cls-mcm.dll`, and it is not wire-compatible with the upstream `mcm` archive
format. It keeps the familiar `mcm` modes (`t`, `f`, `m`, `h`, `x`, `s`) and
memory levels, but uses a new hardened, self-verifying container described
below. You cannot exchange archives between this plugin and the old DLL.

## Files

| Path | Role |
|---|---|
| `cls-mcm.cpp` | CLS v0.11 glue only: `ClsMain`, CLS operations, chunk loop, callbacks |
| `mcm1_rules.h` | Shared C/C++ MCM1 v1 constants and profile/filter validation rules |
| `mcm_options.hpp` | Strict option parser, canonical paramstr, memory estimates |
| `mcm_container.hpp` | CRC-32, little-endian helpers, bounded record I/O, host writer, callbacks |
| `mcm_classify.hpp` | Content classification (`Detector`) and profile mapping |
| `mcm_codec.hpp` | mcm mode dispatch, `REC_MCM` encode/decode, record emitter |
| `mcm/` | Adapted mcm v0.84 engine (in-memory streams, no stdio) |
| `cls.h` | Verbatim copy of the canonical CLS v0.11 header |
| `mcm.map` | Linker version script: exports `ClsMain` only |
| `Makefile` | Builds Linux x86_64, Windows x64 and Linux ARM64 targets |
| `arc.ini` | Optional FreeArc-c aliases (never redefines bare `mcm`) |
| `LICENSE` | Exact copy of `upstream_mcm/COPYING` (GPL-3.0) |
| `NOTICE` | Upstream attribution and pinned commit |
| `verify_harness.c` | Adversarial C harness (`dlopen`), ASan/UBSan/LSan ready |
| `verify.sh` | Full verification script (build, hygiene, tests, ratios, cross) |
| `build/linux/cls-mcm.so` | Stripped Linux x86_64 plugin |
| `build/win64/cls-mcm.dll` | Stripped Windows x64 plugin (MinGW-w64) |
| `build/linux-arm64/cls-mcm.so` | Stripped Linux ARM64 plugin |

## Build

```sh
make clean all      # builds the three targets
make verify         # runs ./verify.sh
```

Compile options: `-std=c++17 -O3 -DNDEBUG -fno-rtti -fvisibility=hidden
-ffunction-sections -fdata-sections -fwrapv -fno-strict-aliasing
-fsigned-char -Wall -Wextra`, linked with `-Wl,--gc-sections
-Wl,--exclude-libs,ALL`. There are no `-Wno-*` suppressions and the build is
clean with 0 warnings on all three targets. Linux targets also use
`-Wl,--version-script=mcm.map -Wl,-z,noexecstack -Wl,--as-needed`; the ARM64
target explicitly links the sysroot `libstdc++.so.6` so the plugin loads
cleanly under `qemu-aarch64 -L /usr/aarch64-linux-gnu`. The Windows target
uses `-shared -static-libgcc -static-libstdc++ -s`.

## Install and use

Put `cls-mcm.so` (or `cls-mcm.dll`) beside `arc` / `unarc` / `unarc.dll`, or
in the `arc.ini` directory.

```sh
arc a -cfg- -mmcm archive.arc files/
arc a -cfg- -mmcm:m:l=6 archive.arc files/
arc a -cfg- -mmcm:x:l=5 archive.arc files/
unarc p -cfg- archive.arc > out.bin
```

With `arc.ini` (do not pass `-cfg-`):

```ini
[Compression methods]
mcmturbo = mcm:t:l=4
mcmfast  = mcm:f:l=5
mcmmid   = mcm:m:l=6
mcmhigh  = mcm:h:l=6
mcmmax   = mcm:x:l=6
```

Use them as `-mmcmturbo`, `-mmcmmax`, etc. The file never defines a bare
`mcm` alias, so `-mmcm` always resolves to the CLS plugin.

## Options

Keys, values and bare mode tokens are case-insensitive. Values are
canonicalized to lowercase. Invalid syntax, unknown keys, leading zeros,
missing size suffixes, leading/trailing/double `:` and out-of-range values are
rejected with `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Default | Values | Role |
|---|---|---|---|
| `mode=` or bare `t`/`f`/`m`/`h`/`x`/`s` | `m` | `t` Turbo `CM<3,false>`, `f` Fast `CM<4,false>`, `m` Mid `CM<6,false>`, `h` High `CM<10,false>`, `x` Max `CM<13,true>`, `s` Simple `CM<6,false>` | Context profile |
| `l=` / `mem=` | `6` | `0..10` | mcm memory level (`mem_usage_`) |
| `b=` | `64m` | `64k..256m`, suffix `k`/`m`/`g` required | Chunk size (`CLS_BLOCK`) |
| `maxout=` | `256m` | `1m..512m`, suffix `k`/`m`/`g` required | Record output cap (anti-bomb) |
| `lzp=` | `auto` | `auto`, `0`, `1` | LZP enable/disable (`auto` and `1` enable) |
| `filt=` | `auto` | `auto`, `0`, `1` | Internal filters (`auto`/`1`: dict for text, E8E9 for binary; `0`: no filter) |
| `verify=` | `1` | `0`, `1` | Verify `raw_crc32` on decode |

Canonical form example:
`mode=m:l=6:b=64m:maxout=256m:lzp=auto:filt=auto:verify=1`.

Mode `s` always uses the simple profile and no filter, whatever `filt=` says.
With `filt=auto`/`1`, a chunk is classified as text or binary with the adapted
`Detector` block analyzer: text-majority chunks use the text profile with the
dictionary filter, other chunks use the binary profile with the E8E9 x86
filter. With `filt=0` the text/binary profile is still selected by content,
but no prefilter is used.

## CLS v0.11 interface

- `CLS_ID` = `"mcm"`, `CLS_VERSION` = `"0.84-cls1"`, `CLS_THREAD_SAFE` = `1`.
- `CLS_STREAM_MODE` = `13` (`STREAMING | BLOCK_SAFE | DETERMINISTIC`);
  `-2` from an old v0.10 host is tolerated, other negative errors propagate.
- `CLS_PROBE` returns `-2` (general-purpose compressor).
- `CLS_PREPARE_METHOD` validates options (`-7`), sets
  `CLS_BLOCK = min(b, INT_MAX)`, `CLS_MEMORY`,
  `CLS_DECOMPRESSION_MEMORY` (both clamped to `INT_MAX`),
  `CLS_EXPAND_DATA = 1`, and canonicalizes `CLS_SET_PARAMSTR` (the
  parameter length includes the terminating NUL; `-2` tolerated, other errors
  propagated).
- `CLS_DONE` / `CLS_FLUSH` return `0`; unknown operations return `-2`;
  a `NULL` callback returns `-1`.
- Negative callback codes from `CLS_PARTIAL_READ` / `CLS_FULL_WRITE`
  (especially `-9`) are propagated exactly.
- Exceptions never cross `ClsMain`: `std::bad_alloc` gives `-3`; other
  errors give `-8` on decompression and `-1` on compression. The engine uses
  an internal `McmError` exception.

## MCM1 v1 container

All integers are little-endian.

- **Stream header (12 bytes):** `magic[4] = "MCM1"`, `version u8 = 1`,
  `flags u8 = 0`, `reserved u16 = 0`, `hdr_crc32 u32` (CRC-32 IEEE over the
  first 8 bytes).
- **Record header (20 bytes):** `kind u8` (`REC_RAW = 0x00`,
  `REC_MCM = 0x01`, `REC_END = 0xFF`), `reserved[3] = 0`, `raw_len u32`,
  `pay_len u32`, `raw_crc32 u32`, `pay_crc32 u32`.
  - `REC_RAW`: `raw_len == pay_len`, `raw_crc32 == pay_crc32`, payload is
    the raw bytes.
  - `REC_MCM`: payload starts with the 4-byte sub-header `mode u8`,
    `mem_level u8`, `filters u8`, `reserved u8 = 0`, followed by the raw mcm
    block stream (range-coded CM bytes, with no extra uncompressed prefix).
    The first four bytes decoded from that stream are `filtered_len u32 LE`,
    the length of the byte stream fed to CM (equal to `raw_len` without a
    prefilter, or the prefiltered length with dict/E8E9); the next
    `filtered_len` decoded bytes are that stream. The range coder must consume
    every payload byte after the sub-header, and any trailing byte is
    rejected.
    `filters` bits: bit 0 = LZP, bits 1-2 = filter type (`0` none, `1` x86
    E8E9, `2` dict, `3` invalid), bits 3-4 = content profile (`0` reserved,
    `1` text, `2` binary, `3` simple), bits 5-7 = 0. Allowed combinations are
    (text, none), (text, dict), (binary, none), (binary, x86), (simple,
    none); mode `s` requires the simple profile.
  - `REC_END`: all four fields zero and `reserved[3] = 0`. Any byte after
    `REC_END` is rejected.
- **Input chunking on compression:** the input is split into chunks of
  `min(b, maxout)` bytes. Each chunk is encoded as one `REC_MCM` record if
  the complete payload is strictly smaller than the raw chunk and the mode
  succeeds; otherwise it is stored as `REC_RAW`. An empty input produces
  exactly 32 bytes (`MCM1` header + `REC_END`).
- **Decoding checks:** `pay_crc32` is verified before any mcm code is
  called; `raw_len <= maxout` is enforced before payload buffering; payloads
  are read in bounded 256 KiB (`IO_QUANTUM`) slices with no pre-allocation
  from forged lengths; sub-header values are validated; the decoded
  `filtered_len` must be non-zero and within the filter bound; the mcm stream
  must consume the complete payload with no trailing byte; the reconstructed
  output length must equal `raw_len`; `raw_crc32` is checked when `verify=1`.
- **Empty input:** 32-byte valid stream, restores 0 bytes.

## Measured ratios

Measured with the Linux x86_64 plugin, `arc a -cfg- -mt1`, single-file
archives (archive headers included; same metadata for each method).
Text fixture: generated article-style English documentation (chapters,
headings, paragraphs, repeated notes), 1,200,000 bytes. Code fixture:
generated C source, 520,000 bytes. Binary fixture: real x86-64 ELF
(`bin/linux/unarc`), 393,912 bytes.

| Fixture | Raw bytes | `-m9` | `-mmcm:t:l=4` | `-mmcm:m:l=5` | `-mmcm:x:l=5` |
|---|---:|---:|---:|---:|---:|
| English text | 1,200,000 | 22,481 | 23,868 | 21,601 | **20,629** |
| C source | 520,000 | 8,328 | 4,265 | 2,741 | **2,457** |
| x86-64 ELF | 393,912 | 173,817 | 167,268 | 153,064 | **150,892** |

On the text fixture, `-mmcm:m:l=5` and `-mmcm:x:l=5` are strictly smaller
than `-m9`. `verify.sh` asserts this on its regenerated text fixture.

## Memory usage

`CLS_MEMORY` and `CLS_DECOMPRESSION_MEMORY` report conservative upper bounds,
clamped to `INT_MAX`. CM table sizes come from the engine helpers
`CM::EstimateTableBytes` / `cm::EstimateCMTablesBytes`. Compression adds the
chunk buffers `2 * min(b, maxout) + mcm1_max_filtered_len(min(b, maxout)) +
256 KiB` (raw chunk, payload, filtered stream and one IO quantum) plus 48 MiB
fixed overhead (8 MiB dictionary word arena, word list/analyzer maps,
detector, filter buffers and CM object). Decompression adds `maxout + 8 MiB`
(bounded payload buffer, IO quantum, filter and CM overhead). Levels 0-8
stay below 1.1 GiB, level 9 needs about 1.8 GiB, and level 10 exceeds
`INT_MAX` (reported clamped to `INT_MAX`); tables are allocated lazily
(mmap/calloc) so only touched pages consume RSS.

Default mode `m`, default `b=64m`, default `maxout=256m`:

| `l` | `CLS_MEMORY` (MiB) | `CLS_DECOMPRESSION_MEMORY` (MiB) | Measured RSS compress (MiB) | Measured RSS decompress (MiB) |
|---:|---:|---:|---:|---:|
| 0 | 365.1 | 324.8 | 36.2 | 33.9 |
| 1 | 368.0 | 327.7 | 39.0 | 36.6 |
| 2 | 373.7 | 333.4 | 44.6 | 42.4 |
| 3 | 385.2 | 344.9 | 56.2 | 53.9 |
| 4 | 408.2 | 367.9 | 77.2 | 75.1 |
| 5 | 454.2 | 413.9 | 109.9 | 107.6 |
| 6 | 546.2 | 505.9 | 151.1 | 148.6 |
| 7 | 730.2 | 689.9 | - | - |
| 8 | 1098.2 | 1057.9 | - | - |
| 9 | 1834.2 | 1793.9 | - | - |
| 10 | `INT_MAX` (clamped) | `INT_MAX` (clamped) | - | - |

Measured RSS: 1.2 MB text fixture, mode `m`, default chunk/cap, single
thread, peak RSS from `wait4` (`ru_maxrss`), Linux x86_64. It is lower than
the reported bound because unused hash pages are not touched and the fixture
is much smaller than the default 64 MiB chunk.

## Thread safety

`CLS_THREAD_SAFE = 1`. Every mutable engine object (CM model, hash tables,
mixers, dictionary builder, detector, streams) is created per call on the
stack or heap. The only shared static data are immutable tables: the CRC-32
table is a function-local `static const` initialized once with thread-safe
C++11 static initialization, and all other lookup tables are `const` or
`constexpr` member tables. No mutable global or function-local static is
modified after initialization. `verify.sh` runs a 4-thread concurrent
compression + decompression test (text + binary), including byte-identity
across threads, under ASan/UBSan/LSan.

## ARM64 fallback (SSE2 bit-exact)

`mcm/Util.hpp` defines `MCM_HAS_SSE2` (native SSE2 on x86_64, disabled on
ARM64 and other non-x86 targets, or forced with `MCM_FORCE_SCALAR_SSE2`).
On x86_64, the code keeps the native `_mm_loadu_ps` / `_mm_storeu_ps`
paths. `Prefetch` uses `__builtin_prefetch` under GCC/Clang (all targets)
and `_mm_prefetch` only under MSVC; prefetch hints do not affect output.
On ARM64, `memcpy16` copies 16 bytes safely.

`mcm/Mixer.hpp` keeps native `_mm_*` intrinsics on x86_64 and replaces the
integer SSE2 operations with a portable `M128I` (8 signed 16-bit lanes) and
inline scalar functions that reproduce the exact semantics:

- `mcm_madd_epi16`: signed 16x16 products, 32-bit wrapping horizontal sum.
- `mcm_adds_epi16`: signed 16-bit saturating add.
- `mcm_mulhi_epi16`: signed 16x16 product with arithmetic `>> 16`.
- `mcm_shuffle_epi32`: 32-bit lane permutation from the immediate.
- `mcm_extract_epi16` / `mcm_insert_epi16`: zero-extended 16-bit extract /
  16-bit insert.
- `mcm_cvtsi32_si128` / `mcm_cvtsi128_si32`: low 32 bits.
- `mcm_slli_epi32` / `mcm_add_epi32`: 32-bit lane shift left / add.

Both targets compile with `-fsigned-char`. `verify.sh` proves bit-exactness
in both directions (`Linux x86_64 <-> Linux ARM64`) by comparing the
reconstructed output and the raw MCM1 stream bytes produced on x86_64 SSE2
and ARM64 scalar, for `m:l=2` (mixer) and `x:l=1` (extra SSE3 stage).

## Binary hygiene

Required flags are used on all targets: `-O3 -DNDEBUG -fno-rtti
-fvisibility=hidden -ffunction-sections -fdata-sections -Wl,--gc-sections
-Wl,--exclude-libs,ALL`.

- **Linux x86_64 (`build/linux/cls-mcm.so`, 403,824 bytes):** stripped;
  `nm -D --defined-only` shows only `ClsMain`; `NEEDED` =
  `libstdc++.so.6`, `libgcc_s.so.1`, `libc.so.6`; no `RPATH`/`RUNPATH`;
  `GNU_STACK` = `RW`; no stdout/console/`exit`/`abort` symbols imported by
  the plugin.
- **Windows x64 (`build/win64/cls-mcm.dll`, 562,176 bytes):** stripped
  (`-static-libgcc -static-libstdc++ -s`); exports only `ClsMain`; imports
  only `KERNEL32.dll` and `msvcrt.dll`; no `libgcc_s`, `libwinpthread` or
  `libstdc++` runtime DLL dependency. The static MinGW C/C++ runtime
  unavoidably pulls a fixed low-level CRT baseline (for example `abort`,
  `fputc`, `fputs`, `fwrite`, `vfprintf`, `__iob_func`, `_read`, `_close`,
  plus memory/string/locale/thread helpers). The plugin source calls none of
  these APIs; `verify.sh` requires every imported symbol to be on that
  documented allowlist and rejects high-level file, console and exit APIs
  (`fopen`, `fread`, `fprintf`, `scanf`, `sprintf`, `puts`, `system`, `exit`,
  etc.).
- **Linux ARM64 (`build/linux-arm64/cls-mcm.so`, 395,584 bytes):** stripped;
  exports only `ClsMain`; `NEEDED` = `libstdc++.so.6`, `libgcc_s.so.1`,
  `libc.so.6`; no `RPATH`/`RUNPATH`; `GNU_STACK` = `RW`.
- The engine performs no file I/O and no console output; all streams are in
  memory. `unarc p` gives bit-exact stdout and 0-byte stderr.

## Engine adaptation notes

- Code layout: `cls-mcm.cpp` contains only CLS v0.11 glue and chunk/record
  orchestration; container rules, options, bounded I/O, classification and
  codec dispatch live in `mcm1_rules.h`, `mcm_options.hpp`,
  `mcm_container.hpp`, `mcm_classify.hpp` and `mcm_codec.hpp`. The shared
  rule header is also used by `verify_harness.c`. Dead scaffolding was
  removed from the adapted engine: frequency counters, the deduplicator and
  disabled dedupe path, unused stream/bitstream classes and LEB128/16-bit
  helpers, unused masks/options/dictionary typedefs, dead `Detector`
  statistics fields and lookahead hooks, unused `Analyzer` methods, unused
  SSE variants and fixed-probability hooks, and the old disabled state table.
- Error handling: every runtime `assert()` in the adapted engine was
  replaced by `check()` throwing `McmError`; no runtime `assert()` remains in
  plugin sources. `ClsMain` catches every exception (`std::bad_alloc` ->
  `-3`, other errors -> `-8` on decode / `-1` on encode).
- `std::cout` / `std::cerr` / `printf` / progress meters / timing and stats
  output were removed; file I/O was replaced by in-memory `Stream`
  subclasses (`ReadMemoryStream`, `WriteVectorStream`, `HostWriteStream`).
- `Detector` no longer depends on WAV/JPEG helpers; `Analyzer` is used only
  to build dictionary code words for text chunks.
- Determinism fixes: `miss_len_` is initialized unconditionally in
  `CM::init()` (upstream only initialized it in a disabled stats block);
  no time, PID, pointer values or randomness enter the compressed stream.
- Hardening: bounds checks in dictionary parsing/filtering throw `McmError`;
  `BufferedStreamWriter::flush()` consumes its buffer before writing and its
  destructor never lets an exception escape.
- Upstream decode bug fix: the binary-profile miss fast path (after 25,000
  missed matches) returned only `0x10 | low_nibble`; it now rebuilds the
  full byte from both nibbles. Without this fix, mixed/random data failed to
  round-trip.
- Misaligned 32-bit loads in `MatchModel::search` were replaced by
  `memcpy` for clean UBSan runs and safe ARM64 behavior.
- The word-counter arena for dictionary building is 8 MiB (instead of the
  upstream 256 MiB), keeping per-chunk dictionary construction cheap.

## Verification

`./verify.sh` (exit 0 on success) performs: clean build of the 3 targets
with 0 warnings and source checks (no runtime `assert()`, no stdio/console/
exit call, no `-Wno-*` in the Makefile, README binary sizes match actual
`stat` sizes); binary hygiene (exports, `NEEDED`, `GNU_STACK`, stripped, complete Win64 import
allowlist); fixture generation (1.2 MB article-style English documentation,
520 KB C source, real x86-64 ELF, mixed data, empty file, random noise);
bit-exact round-trips for `t/f/m/h/x/s`, `l=1/4/6`, `b=64k`, `filt=0`,
`verify=0`, `lzp=0/1`, `filt=1` (98 combinations); ratio assertions against
`-m9`; MCM1 CLI checks (empty file, RAW fallback, 4x64 KiB chunks, 2x1 MiB
maxout records; the 32-byte empty MCM1 stream is checked directly by the
harness); `arc.ini` aliases; `-mt4 -m4x4:b256k:mcm:t:l=3`; solid `-s100m`
with selective extraction (`-9`); `unarc p` stdout/stderr checks; rejection of
15 invalid options; Wine Win64 (`arc.exe`, `unarc.exe`, `unarc.dll` through a
MinGW host), QEMU ARM64 (`arc`, `unarc`) and bidirectional cross-compatibility
with identical MCM1 streams; `verify_harness.c` (300 checks, including
truncated `REC_MCM` range streams and `SET_PARAMSTR` NUL length) under
ASan + UBSan + LSan; README harness count matches; and `git status` check
(no changes outside `_work/mcm_ws/`).

## License

GPL-3.0. See `LICENSE` (exact copy of `upstream_mcm/COPYING`) and `NOTICE`.
