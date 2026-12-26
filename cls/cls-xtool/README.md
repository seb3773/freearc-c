# cls-xtool — Native C++17 port of `xtool` + `xtool-plugins` for FreeArc-c (CLS v0.10)

Native 64-bit CLS v0.10 precompression plugin, thread-safe (`CLS_THREAD_SAFE = 1`),
with no mutable global state, no `stdout`/`stderr` writes, no fatal
`exit()`/`abort()`/`assert()` calls, and no temporary files for built-in
in-memory codecs (only the optional `.ini`/`PrecompEXE` external-CLI path stages
`data.in`/`data.out` inside a private temp directory removed before return).

- **Plugin ID**: `cls.xtool.10`
- **Version**: `1.0.0`
- **Targets**: Linux x86_64 (`cls-xtool.so`), Windows x64 (`cls-xtool.dll`),
  Linux ARM64 (`cls-xtool.so`)
- **CLS opcodes**: `CLS_INIT`, `CLS_DONE`, `CLS_FLUSH`, `CLS_PREPARE_METHOD`,
  `CLS_COMPRESS`, `CLS_DECOMPRESS`
- **I/O model**: strictly streaming via `CLS_PARTIAL_READ` (tolerates short
  reads down to 17 bytes or less) and `CLS_FULL_WRITE`
- **Error mapping**: `std::bad_alloc` -> `CLS_ERROR_NOT_ENOUGH_MEMORY`; unknown
  or invalid option -> `CLS_ERROR_INVALID_COMPRESSOR`; corrupt, truncated, or
  CRC/checksum-mismatched stream -> `CLS_ERROR_BAD_COMPRESSED_DATA`; explicitly
  requested Oodle library, `.ini`, or plugin missing -> `CLS_ERROR_GENERAL`

## 1. Build and installation

Built alongside the rest of the 64-bit CLS suite from the repository root:

```bash
make -C cls -j$(nproc) all-platforms
```

Copy the compiled plugin (and optionally the standalone `xtool-dbgen` `.xtl` database generator) next to `arc` / `unarc` / `unarc.dll` (and run `bash tests/test_cls.sh` to validate all targets):

| Platform | Plugin binary | `.xtl` DB generator | Host binaries |
|---|---|---|---|
| Linux x86_64 | `cls/build/linux/cls-xtool.so` | `cls/build/linux/xtool-dbgen` | `arc`, `unarc`, `libunarc.so` |
| Windows x64 | `cls/build/win64/cls-xtool.dll` | `cls/build/win64/xtool-dbgen.exe` | `arc.exe`, `unarc.exe`, `unarc.dll` |
| Linux ARM64 | `cls/build/linux-arm64/cls-xtool.so` | `cls/build/linux-arm64/xtool-dbgen` | `arc`, `unarc` |

Windows x64 imports only `KERNEL32.dll` and `msvcrt.dll`. Linux links standard
system libraries (`libstdc++.so.6`, `libgcc_s.so.1`, `libm.so.6`, `libc.so.6`);
no third-party codec shared libraries are required. Built-in codecs: `zlib`,
`libdeflate`, `preflate`, `lz4`/`lz4hc`/`lz4f`, `zstd`, `liblzo2` 2.10 (`lzo1x`, `lzo1x_999`, `lzo2a`, `lzo1c`), CPU
`GDeflate`, `CRILAYLA`, `LZ4Dunia`, crypto transforms, and C++ container parsers are all statically
linked. The only optional runtime dependencies are Oodle (user/game-supplied),
external `_PrecompFuncs` plugins, `.xtl` database files, and `.ini`/resource files or `PrecompEXE`
CLI tools described below.

Ready-to-merge preset aliases are provided in `cls/cls-xtool/arc.ini`.

## 2. CLI parameters

FreeArc syntax: `arc a -cfg- -m<chain> archive.arc files...`.
The string passed to the plugin is `xtool:<parameters>`; any FreeArc compressor
can be chained afterwards with `+` (for example `-mxtool:gzip+lzma` or
`-mxtool:dd:d=2+zstd:l=19`).

### 2.1 Plugin options (`xtool:...`)

| Option | Values | Default | Effect |
|---|---|---|---|
| `d=N` / `depth=N` | 1..8 | 1 | Recursive depth when scanning nested streams (`d=2`, `d=3`, ...) |
| `b=SZ` / `c=SZ` / `s=SZ` | 4m..64m | 16m | XTPK chunk size (`k`/`m`/`g` suffix supported; `4m`..`64m` inclusive) |
| `dd` / `dedup` (or `dd=1/0`) | boolean | off | Internal stream deduplication keyed by `XXH3_128` (`kind=2` record) |
| `df=P` | 0..100 (`5` = 5%) | 5% | Maximum Zstd reconstruction patch size ratio relative to original stream |
| `pl=N` | 1..19 | 1 | Zstd compression level for reconstruction patches |
| `t=N` / `threads=N` | 1..64 | 1 | Accepted for compatibility (actual parallelism comes from FreeArc `4x4` / `-mtN`) |
| `oodle[=PATH]` | file or directory | auto-discovery | Load Oodle from an explicit file or directory; bare `oodle` token requires an Oodle library to be found |
| `plugins=DIR` | directory | — | Extra search directory for `_PrecompFuncs` plugins and `.ini` files |
| `ini=PATH` | `.ini` file or dir | auto-discovery | Load an `.ini` file (or dir) and enable all of its stream definitions |
| `db=PATH` | `.xtl` file or dir | auto-discovery | Load an `.xtl` (`XTD1`) database file or directory of `*.xtl` files |
| `k=HEX` / `key=HEX` | 32/48/64 hex chars | — | UE4 AES key (16/24/32 bytes) for `ue4` |
| `xor=KEY` or `xor=@FILE` | hex, or `@file` | — | Enable XOR pre-scan using a hex key or binary key file |
| `rc4=KEY` or `rc4=@FILE` | hex, or `@file` | — | Enable RC4 pre-scan |
| `aes=KEY[-IV-MODE]` | hex; `ecb`/`cbc`/`ctr` | `ecb` | Enable AES pre-scan; use `-` or `.` separators inside FreeArc (see §2.4) |
| `m=LIST`, `codecs=LIST` | `+`/`,`/space-separated | all | Enable only the listed codecs/parsers |
| `xtini`, `xtbits`... | bare token | — | Select an `.ini` stream by `Name` (or `.ini` file stem to select all its streams); multiple `Name` tokens from the same `.ini` can be combined |
| `xmock`... | bare token | — | Select a codec exposed by an external `_PrecompFuncs` plugin |

Without explicit selection tokens (`default_set`), the plugin enables all
built-in open-source codecs (plus all streams from `.ini` files loaded explicitly
with `ini=`), and enables Oodle-dependent codecs/parsers whenever an Oodle
library is available. Any bare codec/stream token or `m=` switches to explicit
selection mode where only the named items run.

### 2.2 Built-in codec and parser tokens

- **DEFLATE/ZLIB/GZIP/PNG + preflate**: `zlib`, `deflate`, `preflate`,
  `reflate`, `rawdeflate`, `preflate_def`, `reflate_def` (`deflate` family:
  ZLIB, GZIP, multi-IDAT PNG, and raw dynamic DEFLATE streams); dedicated
  `gzip` and `png` tokens.
- **LZ4**: `lz4`, `lz4hc`, `lz4f` (LZ4/LZ4HC blocks and LZ4F frames).
- **Zstandard**: `zstd` (standard Zstd frames plus `.ini` dictionary streams).
- **LZO (`lzo`, `lzo1x`, `lzo2a`, `lzo1c`)**: generic scan detects `lzo1x` streams (trying `lzo1x_1` and `lzo1x_999` levels `1..9` before Zstd patch fallback); `lzo2a` (`-999`) and `lzo1c` (`-999`) activate via `.ini`, `.xtl`, plugins, or explicit `-mxtool:lzo2a` / `-mxtool:lzo1c`.
- **GDeflate**: `gdeflate` (32-way DirectStorage CPU codec, no DLL required).
- **CRILAYLA**: `crilayla` (CRI Middleware `.cpk` backwards LZSS stream with `"CRILAYLA"` magic and `0x100`-byte literal header; scanned automatically in default mode or selected explicitly via `crilayla`).
- **LZ4Dunia**: `lz4dunia` (Dunia 2 engine raw LZ4/LZ4HC block or 1..4-byte prefixed LZ4/LZ4F stream; usable via `.ini` `Codec=lz4dunia` with `OldSize`/`NewSize` or explicit `-mxtool:lz4dunia` on standalone streams).
- **Oodle**: `oodle`, `lzna` (7), `kraken` (8), `mermaid` (9), `selkie` (11),
  `hydra` (12), `leviathan` (13) — requires an external Oodle library (see §4.2).
- **Unravel**: `unravel` (built-in LZ4 engine, no `liblz4.dll` needed): scans
  generic Unravel streams (32-bit size-prefixed LZ4 blocks, 64 KiB chunks) and
  recompresses with LZ4HC; also usable in `.ini` files via `Codec=unravel`
  (`xunravel`).
- **Built-in C++ container parsers**:
  - open-source (no Oodle required): `unity`, `ue3`, `ue4` (AES key via `k=`),
    `bsa` (aliases `bethesda`, `skyrim`), `hitman3`, `sr22`, `spidey` (alias
    `spiderman`), `hpk`;
  - Oodle-dependent (auto-enabled if Oodle is present, or return an error if
    requested explicitly without Oodle): `anvil`, `daysgone`, `kakt`, `madness`;
    `unreal` enables both `ue3` and `ue4`.
- **Deduplication**: `dd` / `dedup`, or `dd=1`/`dd=0`.
- **Crypto**: `xor=...`, `rc4=...`, `aes=...` (encrypted-stream pre-scanner;
  also combinable inside `.ini` streams via `xor=...`).

### 2.3 Usage examples

```bash
# Defaults: all built-in codecs, outer lzma
arc a -cfg- -mxtool+lzma archive.arc folder/

# Explicit GZIP / ZLIB / PNG / ZIP
arc a -cfg- -mxtool:gzip+lzma archive.arc file.gz
arc a -cfg- -mxtool:png+lzma archive.arc image.png
arc a -cfg- -mxtool:deflate+lzma archive.arc bundle.zip

# LZ4F + deduplication + recursion depth 2
arc a -cfg- -mxtool:lz4f:dd:d=2+lzma archive.arc folder/

# Internal Zstd precompression + outer Zstd level 19
arc a -cfg- -mxtool:dd:d=2+zstd:l=19 archive.arc folder/

# FreeArc multithreading (4 threads, 4 MiB blocks, 4x4)
arc a -cfg- -mt4 -m4x4:b4m:xtool:dd:d=2+lzma archive.arc folder/

# Custom .ini + named stream selection
arc a -cfg- -mxtool:ini=game.ini:mystream+lzma archive.arc data.bin

# Crypto transforms
arc a -cfg- -mxtool:xor=00112233445566778899aabbccddeeff+lzma a.arc x.bin
arc a -cfg- -mxtool:xor=@key.bin+lzma a.arc x.bin
arc a -cfg- -mxtool:rc4=00112233445566778899aabbccddeeff+lzma a.arc x.bin
arc a -cfg- -mxtool:aes=<hex32>-<hex16>-cbc+lzma a.arc x.bin
arc a -cfg- -mxtool:ue4:k=<hex32>+lzma a.arc ue4.bin

# Explicit or auto-discovered Oodle (requires user-supplied liboo2core*.so / oo2core_*.dll
# beside arc/unarc or passed via oodle=PATH; otherwise returns CLS_ERROR_INVALID_COMPRESSOR = -7)
arc a -cfg- -mxtool:oodle=liboo2corelinux64.so+lzma a.arc oodle.bin
arc a -cfg- -mxtool:oodle+lzma a.arc oodle.bin

# Note: CLS_PREPARE_METHOD intentionally keeps for_decompress=true so extraction succeeds
# without external ini=/db= files; unknown bare tokens are rejected at compress time (-7).

# Extraction (same external libs/plugins/ini required when used, see §6)
unarc x -cfg- -y -dpout archive.arc
```

### 2.4 FreeArc method-string syntax caveats

FreeArc splits `-m` chains on `+` (methods), `:` (parameters), and `/` (file
groups). An absolute path or any `/` inside `ini=`, `oodle=`, or `xor=@file`
is interpreted by FreeArc as a method group boundary and fails with
`method "..."`. Always pass a filename relative to the current working directory
(e.g., invoke `arc` from the folder containing `game.ini`, `liboo2core...`, or
`key.bin`), and use `-` or `.` inside `aes=` (`aes=KEY-IV-cbc`) instead of `/`.
When invoked outside FreeArc's `-m` splitter, `aes=KEY/IV/MODE` is also parsed.

## 3. XTPK v1 container format

This plugin is **not** compatible with legacy `XTOOL_PRECOMP` (`$304C5458`): it
uses a strict, hardened `XTPK` version 1 framing designed for untrusted input:

- **32-byte file header**: magic `XTPK`, version `1` (byte 4), reserved zero
  byte 5, reserved zero 16-bit word, `block_size` (`4 MiB..64 MiB`), zero
  flags, header offset `32`, reserved zero field, CRC-32 of the first 24 bytes,
  reserved zero word.
- **Sequence of `XBLK` chunks (40-byte header)**: block index, raw size, stored
  size, reserved zero flags, raw `XXH64` and `CRC-32`, reserved zero word,
  followed by payload bytes.
- **`XPK1` payload**: record count, raw size, reserved zero word, followed by
  records of one of four kinds:
  - `kind=0`: literal raw bytes;
  - `kind=1`: precompressed stream (DEFLATE/ZLIB/GZIP/PNG + preflate,
    LZ4/LZ4HC/LZ4F, Zstd, LZO1x/LZO2a/LZO1c, GDeflate, CRILAYLA, LZ4Dunia,
    Oodle, crypto, BSA, Unravel, parsers, external plugins, `PrecompEXE`);
  - `kind=2`: deduplicated duplicate stream (`XXH3_128` hash, `stream_id` back-ref);
  - `kind=3`: nested stream (recursive `XPK1` payload, bounded by max depth).
  Each stream record encodes stage metadata (codec, method, flags, parameters,
  extension size) plus extension bytes (container headers, preflate reconstruction
  data, Zstd delta patch, dictionaries, keys/IVs, prefix/suffix bytes, `PEX1`
  tool metadata) followed by stream data.
- **24-byte `XEND` footer**: block count, total raw size, reserved zero fields.
- Any structural anomaly (bad magic/version, `block_size` out of bounds or
  `> 0x7fffffff`, non-zero flags/reserved fields, `CRC-32`/`XXH64` mismatch,
  out-of-range counts, unknown stage, corrupt sub-stream, mid-stream or 1-byte
  truncation) returns `CLS_ERROR_BAD_COMPRESSED_DATA` with zero memory leaks.
- **Bit-exact reconstruction**: direct recompression when byte-identical to
  input; otherwise `preflate` reconstruction metadata (for DEFLATE); otherwise a
  Zstd delta patch (`df=`, `pl=`), testing candidate recompression methods.

## 4. Declarative `.ini` engine, `.xtl` databases, Oodle, GDeflate, and `PrecompEXE`

### 4.1 `.ini` / `.iniEx` engine

C++17 port of `PrecompINI`, `PrecompINIEx`, and `ParseExpression`:

- `[Stream1]`, `[Stream2]`, ... sections (`PrecompINI`) supporting `Name`, `Codec`,
  `BigEndian`, `Signature`, `Footer`, `Structure=Signature(4),DSize(4),CSize(4),Stream`,
  `StreamOffset`, `CompressedSize`, `DecompressedSize`, `Condition1..N`,
  `DepthSize`, and resource sections (`[zdict]`, `[fifa_dict]`, `[fifa_key]`,
  etc., via `data=hex` or external resource files).
- `[StreamList1]`, `[StreamList2]`, ... sections (`PrecompINIEx`) supporting
  multi-entry table loops via `Structure1`, `StructureN`, `StructureS`,
  `CounterStart1..N`, `CounterEnd1..N`, `CounterStep1..N` (exposing `CounterN`,
  `CounterMinN`, `CounterMaxN`), `StreamPosition`, `Condition1_1..N`,
  `ConditionN_1..N`, `ConditionS_1..N`, and iterative custom expressions.
- Arithmetic and bitwise expression evaluator: `+ - * /`, `div`, `mod`,
  `shl`, `shr`, `and`, `or`, `xor`, `not`, `Bits(x,a,b)`, `min(a,b)`,
  `max(a,b)`, `abs(x)`, `ifthen(c,a,b)`, relational comparisons, etc.
- Supported `.ini` codecs: `zlib`/`deflate`/`preflate`/`gzip`/`png`, `lz4`/`lz4hc`/`lz4f`,
  `lz4dunia`, `zstd[:lN][:zdict]`, `lzo1x`/`lzo2a`/`lzo1c`, `gdeflate`, `crilayla`,
  `unravel`, Oodle (`oodle`/`lzna`/`kraken`/`mermaid`/`selkie`/`hydra`/`leviathan`),
  crypto (`xor`/`rc4`/`aes`), and `PrecompEXE`, chainable with `/`.
- `.ini` & resource discovery: plugin directory (`cls-xtool.so` /
  `cls-xtool.dll` via `dladdr`/`GetModuleHandleExW`), host binary directories
  (`arc`/`unarc`/`unarc.dll`), current working directory, and `ini=` / `plugins=`
  paths. Auto-discovered `.ini` files (including `arc.ini` or files without
  `[Stream1]` / `[StreamList1]`) register their named streams so they activate
  on explicit token selection (`Name` or `.ini` stem); explicit `ini=file.ini`
  enables all streams defined inside that `.ini`.
- External CLI plugins declared with `PrecompEXE = <path/executable>` inside an
  `.ini` or `arc.ini` are discovered and executed natively (see §4.4).

### 4.2 Dynamic Oodle loader

No proprietary Oodle code is bundled. Loaded dynamically on demand via
`LoadLibraryW` (Win64) or `dlopen` (POSIX):

- **Windows**: `oo2core_9_win64.dll` ... `oo2core_3_win64.dll`,
  `oo2ext_*_win64.dll`, `oo2core_win64.dll` (plus `oo2core_mock.dll` for
  testing).
- **Linux x86_64**: `liboo2corelinux64.so`, `liboo2corelinux64.so.9` ... `.3`
  (plus `liboo2core_mock.so` / `liboo2coremock.so` for testing).
- **Explicit `oodle=FILE_OR_DIR`**: requires the exact file or a directory
  containing a matching library relative to the process working directory; if
  missing, returns `CLS_ERROR_GENERAL` with no silent fallback to auto-discovery.
- **Without `oodle=`**: searches the plugin directory, `arc`/`unarc`/`unarc.dll`
  directory, and current working directory.
- If no Oodle library is found during a generic scan, Oodle streams and
  Oodle-dependent parsers are skipped cleanly; if `oodle` or an Oodle parser is
  requested explicitly without a library, compression returns
  `CLS_ERROR_GENERAL`.
- **Extraction**: the same Oodle library must be available to `unarc`/`unarc.dll`
  (place it next to `unarc`/`unarc.dll` when using bare `oodle`, or run from a
  directory where the relative `oodle=` path resolves).
- **Algorithms**: `lzna` (7), `kraken` (8), `mermaid` (9), `selkie` (11),
  `hydra` (12), `leviathan` (13), supporting both legacy and newer
  `OodleLZ_Decompress` / `OodleLZ_Compress` signatures.

### 4.3 GDeflate CPU codec

32-way GDeflate (DirectStorage format) implemented in portable CPU C derived
from the Apache-2.0 `libdeflate` GDeflate fork (`cls/third_party/xtool/gdeflate/`,
with `COPYING.libdeflate` MIT for upstream `libdeflate`), with x86 SSE/AVX and
ARM NEON/scalar dispatch. Works without `dstorage.dll` on Windows x64, Linux
x86_64, and Linux ARM64.

### 4.4 External CLI plugins (`PrecompEXE`)

`PrecompEXE` is used solely to faithfully support game `.ini` files that
explicitly declare an external CLI tool (`PrecompEXE = ...` / `Exec = ...`).
(Note that upstream `xtool`'s optional `PrecompMedia.pas` codecs — FLAC, PackJPG,
Brunsli, and JoJpeg loaded via external DLLs — are already better covered in
FreeArc-c by native `cls-precomp` and `cls-wavpack`.)

An external CLI tool is declared via `PrecompEXE = <path/executable>` inside an
`.ini` or `arc.ini`:

- In a `[StreamN]` section with `PrecompEXE=...` (`Codec=precomp`, `precompexe`,
  `precompcli`, `cli`, or omitted -> defaults to `precomp`), matching streams are
  processed by the CLI tool.
- In a standalone `[PrecompEXE]` / `[Precomp]` section (or a named `[mytool]`
  section with `PrecompEXE=...`), the tool processes whole files when selected
  by `-mxtool:<name>` (or `precomp...` when a single standalone declaration
  exists).
- Legacy `Encode=` / `Decode=` declarations in named sections are also accepted,
  supporting `<stdin>`, `<stdout>`, `<filein>`, `<fileout>`, `<insize>`, and
  `<outsize>` placeholders.

Supported keys: `PrecompArgs` / `PrecompEncodeArgs` (replaces `PrecompEncode`),
`PrecompDecodeArgs` / `PrecompDecode` (defaults to `-d`), `PrecompWorkDir`
(relative to the declaring `.ini` directory, created if missing; defaults to
the executable directory), and `PrecompMode=stdin|file`. Default mode runs
`<exe> <args>` stdin-to-stdout via `ExecStdin` (`CreateProcessW` on Win64,
`fork`/`execvp` on POSIX). Using `<filein>`/`<fileout>` or `PrecompMode=file`
runs in file mode (`data.in`/`data.out` inside `PrecompWorkDir` or explicit
paths) via `Exec` with `CommandLine` and `WorkDir`.

Executable lookup searches the declaring `.ini` directory, other loaded `.ini`
directories (including `arc.ini`), `plugins=`, default search paths (module
folder, `arc`/`unarc`/`unarc.dll` folder, cwd), and `ini=` directories; `.exe`
is appended automatically on Windows, and POSIX verifies `X_OK`.

Every CLI invocation verifies round-trip bit-exactness before emitting a
compressed record. Missing executables, non-zero exit codes, empty/oversized
outputs, or non-invertible outputs fail hard with `CLS_ERROR_GENERAL` (never
falling back silently to literal storage). XTPK codec 14 stores a `PEX1`
extension block (original size, mode flags, tool name, resolved executable path,
raw spec, `WorkDir`, encode/decode args, filenames); extraction runs the saved
tool (re-resolving from the spec in search directories if the saved path moved)
or fails cleanly if unavailable.

### 4.5 `.xtl` databases (`PrecompSearch` and `xtool-dbgen`)

Port of `PrecompSearch.pas` + `DbgMain.pas` using standard upstream `XTD1`
(`0x31445458`) `.xtl` databases:

- **Generating `.xtl` databases (`xtool-dbgen`)**: use the companion CLI binary
  (`xtool-dbgen` / `xtool-dbgen.exe`) when compressed streams inside a game
  archive lack plaintext size headers or sit inside custom containers:
  ```bash
  xtool-dbgen -mzlib extracted_streams/ game_archive.pak game.xtl
  ```
  Supports `-m<codec>` (repeatable or chained with `/`), `-c<size>` (scanning
  window, default `16m`, min `4m`), and `-t<threads>` (`N` or `Np` percentage),
  emitting `XTD1` records with 64 KiB prefix signatures/CRC-32, 4 MiB
  `HashList` blocks, and 20-byte packed `EntryList` offsets/sizes.
- **Scanning in `cls-xtool`**:
  - Explicit: `arc a -cfg- -mxtool:db=game.xtl+lzma out.arc game_archive.pak`
    (accepts an `.xtl` file or directory; missing or malformed explicit `db=`
    files return an error).
  - Auto-discovery: place `game.xtl` next to `cls-xtool` / `arc` or in the
    working directory and select `-mxtool:game+lzma`.
- **Extraction**: `.xtl` files are only needed during compression (unless the
  recorded `Codec=` uses Oodle, an external `_PrecompFuncs` plugin, or `PrecompEXE`).

## 5. External `_PrecompFuncs` binary plugins

- Binary ABI compatible with `PrecompUtils.pas`: `_PrecompFuncs` table (43
  callbacks + `Reserved[0..84]`), `#pragma pack(1)` `LStrInfo1/2/3` structs with
  `Option: Word`, `cdecl`, `XChar = char16_t` (UTF-16) on `_WIN32` and `char`
  (UTF-8) on POSIX.
- Implemented callbacks: `Allocator`, `GetCodec`, `GetParam`, `AddDepthStream`,
  `Compress`, `Decompress`, `Encrypt`, `Decrypt`, `Hash`, `EncodePatch`,
  `DecodePatch`, `AddResource`, `AddResourceEx`, `GetResource`, `SearchBinary`,
  `SwapBinary`, `Swap16/32/64`, `FileOpen/Close/Seek/Size/Read/Write`,
  `IniRead`, `IniWrite`, `Exec` and `ExecStdin` (`CreateProcessW` on Win64,
  `fork`+`execvp` on POSIX with parsed `CommandLine` and `WorkDir`),
  `GetDepthCodec`, `ReadFuture`, `LogScan1/2`, `LogProcess`, `LogRestore`,
  `LogPatch1/2`, `AcceptPatch`, `Transfer`, and `Storage`.
  `ExecStdout`, `ExecStdio`, and `ExecStdioSync` intentionally return `false`
  (unsupported).
- Loader hardening:
  - **Windows x64**: pre-validates PE x64 headers before calling `LoadLibraryW`,
    skipping `cls-*.dll`, `unarc*.dll`, 32-bit x86 DLLs (`0x14c`), and non-PE
    files cleanly without loader popups;
  - **Linux x86_64 / ARM64**: validates ELF machine type (`check_elf_arch`)
    before `dlopen`, ignoring `cls-*.so`, `libunarc.so`, PE DLLs, or mismatched
    ELF binaries;
  - searched directories: `plugins=DIR`, plugin directory, `arc`/`unarc`/
    `unarc.dll` directory, and current working directory.

## 6. Platform matrix and extraction requirements

| Feature | Windows x64 | Linux x86_64 | Linux ARM64 |
|---|---|---|---|
| zlib/deflate/gzip/png + preflate, lz4/lz4hc/lz4f, zstd, lzo1x/lzo2a/lzo1c, gdeflate, crilayla, lz4dunia, crypto, `.ini`/`.iniEx`, `.xtl` DB (`db=`/`xtool-dbgen`), non-Oodle C++ parsers | built-in, zero dependencies | built-in, zero dependencies | built-in, zero dependencies |
| Oodle codecs & parsers (`anvil`, `daysgone`, `kakt`, `madness`, Oodle `ue3`/`ue4`) | requires user/game-supplied `oo2core_*_win64.dll` next to `cls-xtool.dll`/`arc.exe`/`unarc.dll` | requires official `liboo2corelinux64.so` next to `cls-xtool.so`/`arc`/`unarc` | no public Oodle SDK; only works if user provides an ARM64 `.so` named `liboo2corelinux64.so` |
| `_PrecompFuncs` binary plugins | Win64 DLLs only (32-bit x86 DLLs rejected cleanly) | native x86_64 `.so` C-ABI plugins only (closed Win32/Win64 DLLs cannot load) | native ARM64 `.so` plugins only |
| External `PrecompEXE` CLI plugins | user-supplied `.exe` (`CreateProcessW`) | user-supplied POSIX binary (`fork`/`execvp`) | user-supplied ARM64 binary (`fork`/`execvp`) |

**Extraction (`unarc` / `unarc.dll`)**: archives containing Oodle streams,
`.ini`-defined custom codecs/resources, external `_PrecompFuncs` plugin streams,
or `PrecompEXE` streams require the same external libraries/plugins/tools at
extraction time in the same discovery directories (or reachable via `oodle=` /
`ini=` relative paths; `PrecompEXE` records the resolved path and spec inside
`PEX1`). Archives using only built-in open-source codecs extract standalone with
`cls-xtool` alone. `arc.ini` preset aliases are never required during
extraction because FreeArc records the expanded method chain in the archive.

## 7. Known limitations and third-party licenses

- Incompatible with legacy `xtool` `XTOOL_PRECOMP` (`$304C5458`) streams;
  produces and reads hardened `XTPK` v1 streams only.
- `t=`/`threads=` is accepted without spawning internal worker threads; use
  FreeArc's `-mtN` / `4x4` (`CLS_THREAD_SAFE=1`).
- `ExecStdout`, `ExecStdio`, and `ExecStdioSync` in `_PrecompFuncs` return
  `false`; only `Exec` and `ExecStdin` are implemented.
- `PrecompEXE` requires user-supplied CLI binaries (none are bundled) at both
  compression and extraction time; stdin->stdout (`ExecStdin`) is the default
  mode, with file mode via `Exec`.
- Paths containing `/` inside `ini=`, `db=`, `oodle=`, or `xor=@...` are rejected by
  FreeArc's `-m` group splitter (use paths relative to cwd, see §2.4).
- No proprietary Oodle library is included in this repository.
- Built-in game parsers target standard structural variants cleanly without
  crashing on unfamiliar layouts.
- **Third-party licenses** (see `cls/third_party/xtool/`):
  `LICENSE.apache-2.0.txt` (Preflate / XTool parts), `LICENSE.xtool-mit.txt`,
  `LICENSE.xtool-plugins-mit.txt`, `lzo/COPYING` (GPL-2.0), `xxhash/`
  (BSD-2-Clause), `gdeflate/LICENSE.gdeflate` (Apache-2.0) and
  `gdeflate/COPYING.libdeflate` (MIT). `zlib`, `lz4`, and `zstd` are shared
  from `cls/third_party/` under their respective licenses.
