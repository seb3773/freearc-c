# FreeArc Native C/C++


A modern, standalone, **100% native C/C++** implementation of the **FreeArc** (`.arc`) archive format.

---

## Background & Motivation

### The Missing C/C++ Archiver
Historically, FreeArc's archive encoder (`arc`) **never existed in C or C++**.

The original FreeArc project created by Bulat Ziganshin was divided into two fundamentally different parts:
* **The Low-Level Codecs (`Compression/`) & Extractor (`unarc`)**: Written in C/C++, serving exclusively as backend filter libraries (compiled as DLLs/SOs) and a lightweight extraction utility (`unarc`). The C/C++ codebase contained **zero archive creation, block generation, or file management logic**.
* **The Archiver (`arc`)**: A massive monolithic program written in **Haskell** (over 40,000 lines of code across `Arc.hs`, `Package.hs`, etc.). All core archiving logic—block layout, directory structuring, file sorting, solid stream grouping, CLI parsing, and encryption management—was implemented purely in Haskell and compiled with GHC 6.10 / 6.12 under 32-bit Windows back in 2008–2010.

Because the original Haskell codebase depends strictly on legacy GHC 6.x compilers from over 15 years ago, compiling it on modern Linux distributions (Debian 12, Arch, Ubuntu, Fedora) is practically impossible due to deep compiler bitrot and incompatible runtime dependencies.

### Prior Attempts
* **`mirror/freearc`**: A Git mirror of the original SourceForge SVN repository (frozen around 2010). ~90% of the archiver codebase is 32-bit Haskell. The C/C++ sources only build the extraction tool (`unarc`) and standalone filter DLLs.
* **`despawnerer/freearc`**: An attempt to make the legacy Haskell codebase compile with recent GHC on macOS. However, archive extraction was left incomplete (*"[ ] Extracting existing FreeArc archives (not done)"*), and it still requires a heavy Haskell / Cabal toolchain.
* **`Bulat-Ziganshin/FA` ("FreeArc Next")**: Around 2015, Bulat Ziganshin started an experimental C++ rewrite, but abandoned the project before it reached a functional archiver.

### The 15-Year Linux Dilemma
Consequently, to create or maintain FreeArc archives on Linux, users and developers were left with only two choices:
1. Run the legacy 32-bit Windows binary (`arc.exe`) through **Wine**.
2. Set up an antiquated 32-bit Linux VM or chroot with a 2008-era **GHC 6** Haskell environment.

### The Solution: A Pure C/C++ Native Re-engineering
This project fills this 15-year gap with a **100% native C/C++ suite** built directly with modern GCC or Clang:
* **Zero Haskell, Zero GHC, Zero Wine**: Compiles natively on Linux (`x86_64`, `aarch64`, `riscv64`) and Windows x64 (`MinGW-w64`) with zero external runtime dependencies.
* **100% Bit-Exact Format Parity**: Generates compliant `HEADER_BLOCK` / `DATA_BLOCK` / `DIR_BLOCK` / `FOOTER_BLOCK` streams with bit-exact parity against legacy FreeArc 0.67 (`Arc.exe`) across `-m0`..`-m9x`, while lifting the legacy 32-bit 2 GiB virtual address ceiling.
* **True 64-bit Architecture & Intra-Stream `4x4` MT**: Scales cleanly to multi-gigabyte dictionaries and multi-core `4x4` chunked solid compression without breaking stream continuity.
* **Hardened 64-bit Codecs & Integrated Ecosystem**: Fixes legacy LP64 pointer/struct/allocator bugs across LZMA, PPMD, GRZip, LZP, and MM, adds integrated PBKDF2/AES/Blowfish/Twofish/Serpent cryptography, standalone `arc.sfx` / `arc.sfx.exe` stubs, built-in SREP `v1`–`v4`, and 64-bit CLS v0.10/v0.11 plugins.

---

## Highlights

* **100% Native C/C++**: Zero Haskell, zero GHC, zero Wine, zero third-party runtime library dependencies (system C/C++ runtime only) across Linux and Windows x64.
* **100% Bit-Exact Legacy Parity**: Full bit-for-bit parity on `DATA` and `DIR` blocks against original Windows FreeArc 0.67 (`Arc.exe`) across all codecs, filters, and auto-profiles (`-m0` through `-m9x` / `-mx`).
* **True 64-bit Memory Freedom (No 2 GB Barrier)**: Runs in a flat 64-bit address space with 64-bit `-lc` compression memory budgets (e.g. `-lc8g` for `SREP`, `4x4`, and `LZMA` workspace), multi-gigabyte dictionaries up to the LZMA1 format ceiling of `3.75 GiB` (e.g. `-ld3600m`), and high concurrency (`-mt14`, `-mt32`).
* **Intra-Stream Multithreading (`4x4`)**: Multi-core parallel compression inside single solid streams (`4x4:lzma`, `4x4:tor`) without creating extra solid block boundaries.
* **Intelligent Auto-Profiles & File Grouping**: Built-in `arc.groups` classification (`$text`, `$code`, `$compressed`, `$exe`, `$iso`, `$precomp`, `$obj`, `$bmp`, `$wav`, plus `$dna` and `$compressed_img` in `-nobitexact`) with content-based detection and PE/ELF verification.
* **Full Archive Management**: Complete command set — add (`a`/`create`), comment (`c`/`cw`), modify (`ch`/`modify`), lock (`k`), join (`j`), update (`u`), freshen (`f`), delete (`d`), move (`m`/`mf`), list (`l`/`lb`/`v`/`lt`), test (`t`), extract (`x`/`e`), pipe (`p`/`-so`), repair (`r`/`repair`), and recovery records (`rr`).
* **High-Ratio Codecs**: Full suite of FreeArc compression algorithms:
  * **LZMA** (fast to maximum levels: `-m1` to `-m9x` / `-mx`, with `4x4` multi-threading, plus vendored LZMA SDK 25.01 fast encoder/decoder & x86-64/ARM64 ASM decode kernels)
  * **Tornado** (ultra-fast LZ77 variant with 64-bit CTZ and AVX2/SSE2 match-extension kernels)
  * **PPMD** (high-order prediction by partial matching, 64-bit allocator, parallel `4x4` decompression with transparent hugepage & arena reuse)
  * **GRZip** (Burrows-Wheeler transform compression with adaptive block mode and `O(1)` MTF rank table)
  * **TTA** (lossless true audio compression with SIMD vectorization)
  * **4x4** (intra-stream chunked multi-threaded compression wrapper)
  * **Storing** (uncompressed store)
* **Intelligent Preprocessors & Filters**:
  * **BCJ / EXE**: x86 32/64-bit branch target preprocessor (`-bcj` / `-exe`)
  * **REP**: High-speed multi-megabyte repetition filter (`-rep`) with multi-threaded hasher and vectorized match extension
  * **DELTA**: Multi-byte differential filter (`-delta`)
  * **DICT**: Text dictionary preprocessor (`-dict`) with thread-safe parallel encoding and early abort for incompressible blocks
  * **LZP**: Lempel-Ziv + Prediction filter (`-lzp`)
  * **MM**: Multimedia 8/16/24/32-bit channel interleaved preprocessor (`-mm`)
  * **SREP (Built-in Encoder & Decoder)**: Native SREP `v1`–`v4` deduplication (`-msrep:...` / `-srep`) with full `arc.ini` parity and hardened decoding — see [Built-in SREP Integration](#built-in-srep-integration-experimental-companion) below.
* **Strong Encryption**:
  * AES (128/192/256-bit), Blowfish, Twofish, and Serpent (CTR/CFB modes with PKCS#5 PBKDF2 HMAC-SHA-512), plus modern authenticated AEAD (`aes-128-gcm`, `aes-192-gcm`, `aes-256-gcm` with Argon2id v1.3 KDF).
  * Encrypt data blocks (`-p`) or full header + data (`-hp`), with optional binary keyfile support (`-kf` / `--keyfile`).
* **Autonomous SFX Engine (Linux, Windows x64, ARM64, and optional RISC-V 64)**:
  * Four modern C/C++ variants per built platform ([**`SFX_REFERENCE.md`**](SFX_REFERENCE.md)): full CLI (`arc.sfx`), compact (`arc-mini.sfx`), minimalist native GUI (`arc-gui.sfx`: Win32 + zero-dep X11), and temporary self-cleanup installer (`arc-inst.sfx` driven via `-z` comment metadata). RISC-V 64 stubs require running `make riscv64` first (not prebuilt in `build/linux-riscv64/`).
  * Create native or cross-platform SFX packages directly (`arc a -sfx setup ...`, `arc a -sfx=win64-gui Setup ...`, `arc a -sfx=mini ...`) or convert existing archives (`arc s archive.arc`).
  * **On-demand single-file CLS embedding (`--embed-cls` / `-ec`)**: automatically compresses and embeds target-platform `cls-*` plugins (plus optional satellite files via `--embed-cls=extra1,extra2`) inside the SFX (`ACLS` container), extracts them lazily into a private temp dir with strict runtime priority, and wipes them on exit ([**`SFX_REFERENCE.md`**](SFX_REFERENCE.md#5-bundling--embedding-64-bit-cls-plugins-in-sfx)).
  * Concatenation support (`cat build/linux/arc.sfx my.arc > my.run && chmod +x my.run`, or `copy /b arc-gui.sfx.exe+my.arc setup.exe` on Windows).
* **Full POSIX Fidelity**:
  * Preserves exact Unix file modes and permissions (`chmod 0755`, etc.).
  * Restores symbolic links (`symlink -> target`) transparently.
  * Deep directory hierarchies, wildcard patterns, and `@listfile` support.
* **Unix Pipelines**:
  * Decompress single or multiple files directly to standard output (`arc p`, `unarc p`, or `-so` together with a command such as `unarc x -so archive file`).

---

## Generated Binaries

Binaries produced by the build (stripped production builds generated into `build/<platform>/` by `make`; sizes below are a v1.5.2 x86_64 Linux build snapshot and vary with toolchain/`sstrip`; `libunarc.so`/`libunarc.a` are built by `make lib`, not `make`):

### Linux (x86_64) — `./build/linux/`
| Binary | Size | Description |
|---|---|---|
| `build/linux/arc` | 1.75 MiB (`1,831,984 B`) | Full archiver and archive manager (create, update, freshen, delete, move, lt, SFX conversion) |
| `build/linux/unarc` | 515 KiB (`527,120 B`) | Standalone unpacker, lister, and integrity tester |
| `build/linux/arc.sfx` | 511 KiB (`522,992 B`) | Full Linux ELF SFX stub (CLI, all codecs + encryption + CLS/`--embed-cls` + `--verify-checksum`) |
| `build/linux/arc-mini.sfx` | 210 KiB (`215,104 B`) | Lightweight Linux ELF SFX stub (`LZMA`/`SREP`/`REP`/`BCJ`/`Delta`/`4x4`/CLS/`--embed-cls`) |
| `build/linux/arc-gui.sfx` | 523 KiB (`535,280 B`) | Minimalist Linux X11 GUI SFX stub (zero X11 link deps; console fallback headless) |
| `build/linux/arc-inst.sfx` | 515 KiB (`527,088 B`) | Linux Installer SFX stub (temp extract, `-z` `Run=` execution, auto-cleanup) |
| `build/linux/libunarc.so` | 523 KiB (`535,136 B`) | Shared C/C++ decoder library (`dlopen` / `-lunarc`) |
| `build/linux/libunarc.a` | 4.66 MiB (`4,888,194 B`) | Static C/C++ decoder archive (link with `-lstdc++ -lpthread -lm`) |
| `build/linux/unarc.h` | 6.1 KiB (`6,227 B`) | Public C header (legacy `FreeArcExtract` + modern `unarc_run` API) |

### Linux ARM64 (aarch64) — `./build/linux-arm64/`
| Binary | Size | Description |
|---|---|---|
| `build/linux-arm64/arc` | 1.70 MiB (`1,781,968 B`) | Full archiver and archive manager compiled natively for Linux ARM64 (AArch64) |
| `build/linux-arm64/unarc` | 646 KiB (`662,000 B`) | Standalone unpacker, lister, and integrity tester for Linux ARM64 |
| `build/linux-arm64/arc.sfx` | 646 KiB (`662,000 B`) | Full Linux ARM64 ELF SFX stub |
| `build/linux-arm64/arc-mini.sfx` | 322 KiB (`329,816 B`) | Lightweight Linux ARM64 ELF SFX stub |
| `build/linux-arm64/arc-gui.sfx` | 646 KiB (`662,000 B`) | Minimalist Linux ARM64 X11 GUI SFX stub |
| `build/linux-arm64/arc-inst.sfx` | 646 KiB (`662,000 B`) | Linux ARM64 Installer SFX stub |
| `build/linux-arm64/libunarc.so` | 707 KiB (`724,320 B`) | Shared C/C++ decoder library for Linux ARM64 |
| `build/linux-arm64/libunarc.a` | 1.17 MiB (`1,221,696 B`) | Static C/C++ decoder archive for Linux ARM64 |
| `build/linux-arm64/unarc.h` | 6.1 KiB (`6,227 B`) | Public C header |

### Windows (x86_64) — `./build/win64/`
| Binary | Size | Description |
|---|---|---|
| `build/win64/arc.exe` | 1.92 MiB (`2,010,112 B`) | Standalone Windows 64-bit archiver (static MinGW-w64, zero runtime DLL dependencies) |
| `build/win64/unarc.exe` | 734 KiB (`751,104 B`) | Standalone Windows 64-bit unpacker and integrity tester |
| `build/win64/arc.sfx.exe` | 739 KiB (`756,736 B`) | Full Windows 64-bit CLI SFX stub |
| `build/win64/arc-mini.sfx.exe` | 421 KiB (`431,104 B`) | Lightweight Windows 64-bit SFX stub (`LZMA`/`SREP`/`REP`/`BCJ`/`Delta`/`4x4`/CLS/`--embed-cls`) |
| `build/win64/arc-gui.sfx.exe` | 748 KiB (`765,952 B`) | Native Win32 GUI SFX stub (`-mwindows`, destination picker, progress bar, password prompt) |
| `build/win64/arc-inst.sfx.exe` | 745 KiB (`762,368 B`) | Windows 64-bit Installer SFX stub (`-z` `Run=` execution + tempdir cleanup) |
| `build/win64/unarc.dll` | 685 KiB (`700,928 B`) | Windows 64-bit decoder DLL (static C/C++ runtime, OS DLLs only) |
| `build/win64/libunarc.dll.a` | 5.2 KiB (`5,298 B`) | MinGW-w64 import library for `unarc.dll` |
| `build/win64/unarc.h` | 6.1 KiB (`6,227 B`) | Public C header |

### Linux RISC-V 64 (`riscv64`) — `./build/linux-riscv64/`
Built via `make riscv64` / `make lib-riscv64` (requires `g++-riscv64-linux-gnu`; `build/` is generated and untracked, so the sizes below are a local-build snapshot):
| Binary | Size | Description |
|---|---|---|
| `build/linux-riscv64/libunarc.so` | 373 KiB (`382,176 B`) | Shared C/C++ decoder library for Linux RISC-V 64 |
| `build/linux-riscv64/libunarc.a` | 1.92 MiB (`2,010,710 B`) | Static C/C++ decoder archive for Linux RISC-V 64 |
| `build/linux-riscv64/unarc.h` | 6.1 KiB (`6,227 B`) | Public C header |

---

## Quick Start

### Build from Source

```bash
# Clone the repository
git clone https://github.com/seb3773/freearc-c.git
cd freearc-c

# Compile Linux x86_64 production binaries (into ./build/linux/)
# Optional (Linux): X11 headers (libx11-dev / libX11-devel) are used when present;
# without them arc-gui.sfx still builds using built-in ABI declarations and
# loads libX11.so.6 at runtime via dlopen.
make

# Compile Linux ARM64 (aarch64) production binaries (into ./build/linux-arm64/)
make arm64

# Compile Windows 64-bit native binaries (into ./build/win64/)
make win64

# Compile Linux RISC-V 64 binaries (into ./build/linux-riscv64/, requires g++-riscv64-linux-gnu)
make riscv64

# (Or compile standard CLI platforms simultaneously)
make all-platforms

# Compile decoder libraries: Linux .so/.a, Windows unarc.dll, Linux ARM64 .so/.a
make lib          # ./build/linux/{libunarc.so,libunarc.a,unarc.h}
make dll          # ./build/win64/{unarc.dll,libunarc.dll.a,unarc.h} (alias: make lib-win64)
make lib-arm64    # ./build/linux-arm64/{libunarc.so,libunarc.a,unarc.h}
make lib-riscv64  # ./build/linux-riscv64/{libunarc.so,libunarc.a,unarc.h}
make lib-all      # all of the above (plus riscv64 if cross-compiler is installed)

# Compile 64-bit CLS v0.10/v0.11 plugins across all available platforms
make -C cls all-platforms   # or: make cls (53 default C/C++ plugins)
make cls-rust               # optional Rust plugins (precomp2, pco, orz, paqi)
make cls-pascal             # optional Free Pascal plugins (paia, ppa, tovyct, pja)

# Run the automated CLI validation suites
make test         # Linux x86_64 CLI suite
make test-arm64   # Linux ARM64 CLI suite (via QEMU)
make test-win64   # Windows 64-bit CLI suite (under Wine)
make test-riscv64 # Linux RISC-V 64 CLI suite (via QEMU)
make test-all     # Standard CLI suites (Linux, Win64, ARM64)

# Run dedicated subsystem & sanitizer suites
make test-cls      # 64-bit CLS v0.10/v0.11 host & all 53 default C/C++ plugins (plus any built optional plugins; Linux, Win64, ARM64)
make test-sfx      # Self-extracting executable (SFX) & --embed-cls suite
make test-checksum # SHA-256 / MD5 sidecar generation & verification
make test-security # Hostile archive & path/symlink hardening suite
make test-asan     # Core + security suites under ASan+UBSan (restores release binaries)
make test-lib
make test-lib-win64
make test-lib-arm64
make test-lib-riscv64
make test-srep    # Built-in SREP encoder/decoder & legacy 0.67 cross-decompression suites

# (Optional) Build standalone Debian .deb package
make deb
```

### Install

```bash
sudo make install
```
By default, binaries are installed to `/usr/local/bin` (`arc`, `unarc`) and `/usr/local/lib/freearc` (`arc.sfx`, `arc-mini.sfx`, `arc-gui.sfx`, `arc-inst.sfx`, plus compatibility symlinks in `/usr/local/lib/arc`). Man pages are installed by `build_deb.sh`. To customize:
```bash
sudo make install PREFIX=/usr
```
Print version and codename with `arc --version` / `unarc --version`.

---

## Command-Line Usage

> [!TIP]
> For a **Quick Decision Guide** (recommended profiles & why **`-nobitexact`** outperforms legacy Bit-Exact presets while staying 100% compatible with `unarc 0.67`), the complete list of commands, compression method chains, all `arc` / `unarc` / `arc.sfx` switches, and option compatibility rules, see [**`CLI_REFERENCE.md`**](CLI_REFERENCE.md) and the single-page interactive guide [**`docs/freearc-c-handbook.lz0.html`**](docs/freearc-c-handbook.lz0.html) ([Version française](docs/freearc-c-handbook.fr.lz0.html) · [Русская версия](docs/freearc-c-handbook.ru.lz0.html); LZ0 self-extracting offline editions built from [`docs/freearc-c-handbook.html`](docs/freearc-c-handbook.html), [`docs/freearc-c-handbook.fr.html`](docs/freearc-c-handbook.fr.html), and [`docs/freearc-c-handbook.ru.html`](docs/freearc-c-handbook.ru.html) via [`seb3773/lz0`](https://github.com/seb3773/lz0)).

### Creating Archives

```bash
# Create a standard solid archive (omitting -m stores uncompressed unless arc.ini sets a default)
arc a -m5 backup.arc documents/

# Maximum compression with executable and dictionary filters
arc a -m5 -bcj -dict project.arc src/

# Using specific codecs: Tornado, PPMD, or GRZip
arc a -m tor fast.arc logs/
arc a -m ppmd text.arc books/
arc a -m grzip data.arc files/

# Encrypted archive (AES-256 with hidden directory listing)
arc a -hp "MySecretPassword" private.arc finance/

# Write standard SHA-256 / MD5 sidecar checksums (opt-in; also works as <stem>.sha256 with --checksum-stem)
arc a --sha256 backup.arc documents/
arc a --checksum=both --checksum-stem backup.arc documents/
```

### Updating & Managing Archives

```bash
# Update newer files and add new files
arc u project.arc src/

# Freshen existing files only (no new files added)
arc f project.arc src/

# Delete files matching a pattern from the archive
arc d project.arc "*.tmp" "build/*"

# Move files to archive (removes source files after archiving)
arc m archive.arc old_logs/
```

### Self-Extracting Executables (SFX)

```bash
# Create a standard self-extracting executable (setup.sfx on Linux, setup.exe on Windows)
arc a -sfx setup app_payload/

# Lightweight mini, GUI, or installer variants (including cross-OS creation from Linux)
arc a -sfx=mini -msrep+lzma light_bundle app_payload/
arc a -sfx=win64-gui WindowsSetup app_payload/
arc a -sfx=inst -zinstall.cfg installer.run app_payload/

# Self-contained GUI SFX embedding its target-OS CLS plugins (single-file output)
arc a -sfx=win64-gui --embed-cls -msrep+zstd WindowsSetup app_payload/

# Run an SFX executable or convert an existing .arc archive
./setup.sfx -d /opt/my_app
arc s package.arc package.sfx
arc s -sfx=mini --embed-cls package.arc standalone.sfx
```

> See [**`SFX_REFERENCE.md`**](SFX_REFERENCE.md) for all four SFX variants (`arc.sfx`, `arc-mini.sfx`, `arc-gui.sfx`, `arc-inst.sfx`), cross-platform `-sfx=` aliases, runtime options, and `-z` installer metadata directives.

### Extracting & Listing

```bash
# List archive contents
unarc l backup.arc

# Verbose listing with Unix permissions, packed sizes, and CRC32
unarc v backup.arc

# Technical listing (block index, CRC32, compression method, solid blocks & ratios; filterable by patterns)
unarc lt backup.arc
arc lt backup.arc "*.txt"

# Test archive integrity
unarc t backup.arc

# Verify .sha256 / .md5 sidecar before testing or extracting (strict opt-in; fails if sidecar is missing or mismatched)
unarc t --verify-checksum backup.arc
unarc x --verify-sha256 -dp /destination/path backup.arc

# Read non-standard FreeArc-derived archives with a custom reflected CRC-32 polynomial (e.g. FA_Protect-built FitGirl .bin archives; issue #14, reported by @fobsthedev, clarified by @Masquerade64)
unarc l --crc-poly=0x0895171b fg-03.bin

# Extract with full directory tree
unarc x -dp /destination/path backup.arc

# Extract flat (without directory paths)
unarc e -dp /destination/path backup.arc

# Extract a file directly to stdout (pipeline)
unarc p backup.arc README.txt | grep "version"
```

### Legacy CLI Compatibility & Drop-In Replacement

Both `arc` / `unarc` on Linux and `arc.exe` / `unarc.exe` on Windows 64-bit are designed as drop-in replacements for the common FreeArc 0.67 CLI surface, CI pipelines, and automated repack installers (review the legacy caveats below before reusing older scripts):

* **Command `create`**: Alias for `a` (creates archive if absent, updates/appends if existing; e.g. `arc create {options} newarchive.arc @list.lst`).
* **Intermediate Directories**: Automatically creates missing parent directories for destination archives and extracted files.
* **Base Disk Path (`-dpDIR` / `--diskpath=DIR`)**: Configures root directory for packing or unpacking, supporting standard paths and brace-wrapped paths (`--diskpath={path/to/folder}`).
* **Operation & Diagnostic Logging (`--logfile=FILE` / `-loFILE`)**: All console output, file progress, banners, summaries, and error logs are mirrored into the specified log file (even in quiet `-q` mode).
* **Decompression Memory Limiting (`-ld<mem>` / `--LimitDecompMem=<mem>`)**:
  * *At compression (`arc`)*: Constraints algorithms (LZMA dictionary, PPMD memory) to ensure archives fit within the target RAM limit during extraction.
  * *At extraction (`unarc`)*: Validates required block memory before unpacking and safely aborts with an informative error if the limit is exceeded, preventing out-of-memory crashes.
* **Compression Memory Limiting (`-lc<mem>` / `--LimitCompMem=<mem>`)**: Constrains compressor RAM usage during archive creation.
* **Multithreading Control (`-mt<num>` / `--MultiThreaded=<num>`)**: Configures worker thread concurrency for compression algorithms.
* **Legacy script caveats**: `-n<mask>` is supported as an include filter in `arc` (matching legacy FreeArc 0.67; bare `-n` remains a no-op in `arc` and never-overwrite in `unarc`); `-i0`/`-i1`/`-i2` and `-ioff` are include patterns, not progress/shutdown switches; attached `-sfxMODULE`/`-scCHARSETS` forms must be replaced by `-sfx=STUB`; legacy `-mm<MODE>` fails explicitly (`rc=2`; plain `-mm` is the filter); commands `m`/`mf` replace `-df`/`-d` and `f`/`u` replace `-f`/`-u`. Security-sensitive 0.67 long options (`--password[=]`, `--HeadersPassword[=]`, `--encryption[=]`, `--OldPassword[=]`) fail closed in `arc` (`rc=2`) instead of creating an unencrypted archive; use `-p`/`-hp`/`-ae`/`-op` (`--include=`, `--exclude=`, `--method=`, `--volume=`, `--archive-comment=`, and `--arccmt=` are supported). See [`CLI_REFERENCE.md`](CLI_REFERENCE.md#legacy-freearc-067-script-migration-notes).

### Configuration File (`arc.ini`) Support

`freearc-c` fully supports the historical FreeArc `arc.ini` configuration format across Linux and Windows:

* **Automatic Discovery Hierarchy**:
  1. Explicit CLI specification: `-cfg<path>` or `--config <path>`
  2. Executable directory: `arc.ini` located alongside `arc` / `unarc`
  3. Current working directory: `./arc.ini`
  4. System-wide configuration: `/etc/arc.ini` (Unix/Linux)
* **Disabling Config Loading**: `-cfg-` or `--no-config` skips searching and loading any `arc.ini`. A missing `-cfg` file silently falls back to defaults.
* **CWD Security**: `[External compressor:*]` sections and `--fpm*` entries in an auto-discovered CWD `./arc.ini` are ignored with a warning; pass `-cfg ./arc.ini` explicitly to trust them.
* **Inspection**: `--print-config` displays the built-in `[Compression methods]` definitions, any custom `[Compression methods]` aliases from `arc.ini`, and the count of loaded `[External compressor:*]` sections.
* **Supported INI Sections**:
  * `[Default options]`: Global or per-command default switches automatically injected (e.g. `arc = -mx -nobitexact`, `unarc = -o+`). Supports key-value syntax (`nobitexact = true`), bare options (`-nobitexact`), and command-specific rules (`arc = ...`, `a create = ...`). All default options can be overridden or cancelled via the command line (e.g. `-nobitexact-`).
  * `[Compression methods]`: Custom compression method aliases, multi-group pipelines with `/` (e.g. `$text=ppmd / $wav=tta / lzma`), and numeric wildcard `#` (e.g. `lzma# = lzma:#m`).
  * `[External compressor:NAME]`: Registration and piping rules for external tools (`lolz`, `xtool`, etc.) across `arc`, `unarc`, and `unarc.dll` (including Inno Setup wrappers: `unarc.dll` auto-discovers `arc.ini` in its own directory and resolves relative tool binaries next to `arc.ini` or `unarc.dll` before falling back to `PATH`). For `srep`, both compression (`arc`) and decompression (`unarc` / `unarc.dll`) use the built-in engine automatically by default; pass `--external-srep` to force `[External compressor:srep]` explicitly.
  * **Native 64-Bit CLS Plugins (`cls-*.dll` / `cls-*.so`)**: FreeArc-c includes a modernized cross-platform CLS v0.10/v0.11 host (`C_CLS.cpp`) supporting **64-bit `cls-*.dll`** on Windows x64 (`LoadLibraryW`, searched alongside `unarc.dll`, the executable, and `arc.ini`) and **`cls-*.so`** on Linux x86_64/ARM64 (`dlopen`).
    * *Why dedicated 64-bit CLS builds?* Legacy FreeArc `0.67` binaries were 32-bit, so older community `cls-*.dll` files (including 32-bit bridge DLLs like `cls-lolz.dll`) are 32-bit (`i386`) and cannot be loaded in-process by 64-bit `arc.exe` / `unarc.dll`. FreeArc-c ships open-source portable **64-bit Win64 + Linux** plugins in [`cls/`](cls/) (61 plugins in total: 53 default C/C++ plus 4 optional Rust and 4 optional Free Pascal — see [`CLS_64BITS.md`](CLS_64BITS.md) for the full table, plus [`cls_stdio_bridge.hpp`](cls/common/cls_stdio_bridge.hpp)) that build natively for both OSes and stream in-memory without temporary files:
      ```bash
      make -C cls all-platforms
      # Drop cls-zstd.dll (Win64) or cls-zstd.so (Linux) beside arc / unarc / unarc.dll:
      arc a -mzstd:l=19:ldm archive.arc folder/
      ```
    * See [**`CLS_64BITS.md`**](CLS_64BITS.md) for the full 32-bit vs 64-bit explanation, Linux/Windows custom plugin compilation guide, and examples.
  * **FPM Extension Plugins (`fpm-*.dll` / `fpm-*.so`)**: Above stream-level CLS codecs, FreeArc-c provides an optional, lazy-loaded **FreeArc Plugin Module (FPM)** ABI v1 (`--fpm=<name|path>[:opts]`, `--fpm-dir=<dir>`) for archive-level extensions without modifying the `.arc` format. Zero runtime overhead when unused, excluded from all SFX stubs and `libunarc` (`+0 B`), and never auto-loaded from the current working directory. Bundled plugins (22): [`fpm-manifest`](fpm/fpm-manifest/) (JSONL/CSV sidecar inventory with per-block `compressor`, `block_compsize`, `uid`/`gid`, `first_volume`), [`fpm-xattr`](fpm/fpm-xattr/) (POSIX xattrs / Win32 attributes sidecar respecting `-n` and `--checksum-stem`), [`fpm-notify`](fpm/fpm-notify/) (completion/error notifications via `cmd=`, webhook, `libnotify.so.4`/`notify-send`, or `syslog`), [`fpm-hash`](fpm/fpm-hash/) (in-flight BLAKE3/SHA-256/MD5/SFV/XXH3-64/XXH3-128 volume sidecars via `FPM_ARC_BYTES`, `repack`/`all`, `eol=`, `mode=`), [`fpm-pathcheck`](fpm/fpm-pathcheck/) (cross-platform path & collision validator with `pre_add` `warn`/`skip`/`abort`), [`fpm-probe`](fpm/fpm-probe/) (sampled pre-flight entropy, duplicate / opt-in `exact=1` BLAKE3 & CLS recommender with `dry_run=1`), [`fpm-filehash`](fpm/fpm-filehash/) (per-file BLAKE3/SHA-256/MD5/SFV/XXH3-64/XXH3-128 lists compatible with `b3sum`/`sha256sum`/`md5sum`/`xxhsum`/RSFV/RapidCRC/NewCrc + `check=<path>`), [`fpm-repack`](fpm/fpm-repack/) (game-directory repack inventory & `arc.groups` generator), [`fpm-selective`](fpm/fpm-selective/) (rule-based selective classifier & `@listfile` exporter), [`fpm-exif`](fpm/fpm-exif/) (JPEG/PNG/TIFF/WebP/GIF metadata & EXIF auditor), [`fpm-dicom`](fpm/fpm-dicom/) (privacy-safe DICOM header & series cataloger), [`fpm-1c`](fpm/fpm-1c/) (1C:Enterprise backup inventory & cold-backup lock checker, EN/[RU](fpm/fpm-1c/README.ru.md)), [`fpm-charset`](fpm/fpm-charset/) (UTF-8 path, Cyrillic NFC & legacy text encoding auditor, EN/[RU](fpm/fpm-charset/README.ru.md)), [`fpm-hdf5`](fpm/fpm-hdf5/) (zero-dependency HDF5/NetCDF-4/MAT v7.3/NetCDF Classic metadata cataloger), [`fpm-sign`](fpm/fpm-sign/) (zero-dependency Minisign-compatible Ed25519 archive signing & fail-closed pre-extraction verification), [`fpm-ignore`](fpm/fpm-ignore/) (zero-dependency `.arcignore`/`.gitignore` & size-based `PRE_ADD` filter), [`fpm-convert`](fpm/fpm-convert/) (one-step external container converter via static minimal `libarchive 3.8.12` + `7z`/`unar` fallback), [`fpm-fastq`](fpm/fpm-fastq/) (streaming FASTQ/FASTQ.GZ QC), [`fpm-fits`](fpm/fpm-fits/) (zero-CFITSIO FITS/FITS.GZ header & HDU cataloger), [`fpm-geo`](fpm/fpm-geo/) (zero-dependency TIFF/BigTIFF/GeoTIFF IFD & GeoKeys cataloger), [`fpm-metrics`](fpm/fpm-metrics/) (command-level JSON/JSONL/Prometheus metrics exporter), and [`fpm-rinex`](fpm/fpm-rinex/) (GNSS RINEX/CRINEX metadata & completeness). See [**`FPM.md`**](FPM.md) and [`fpm/README.md`](fpm/README.md).
    * *Audio specialist ([`cls-wavpack`](cls/cls-wavpack/) vs built-in `tta`):* Built-in `-mtta` typically remains slightly smaller on ordinary 16/24-bit integer WAV and 7.1 PCM, while `cls-wavpack` complements it on **32-bit IEEE float WAV** (`~9–50` percentage points better), **AIFF / AIFF-C** (`tta` leaves non-RIFF AIFF uncompressed), **RF64 / BW64** (`> 4 GiB`), headerless `raw=` PCM, and **~2×–4× faster decoding**.
    * For external CLI tools (`lolz_x64.exe` / `cls-lolz_x64.exe`, `xtool`, or `pja`), declare `[External compressor:NAME]` in `arc.ini` (see [`cls/presets/lolz/`](cls/presets/lolz/), [`cls/presets/pja/`](cls/presets/pja/), and [`arc.ini.example`](arc.ini.example)):
  ```ini
  [External compressor:lolz]
  header    = 0
  packcmd   = lolz_x64 {options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
  unpackcmd = cls-lolz_x64 $$arcpackedfile$$.tmp $$arcdatafile$$.tmp

  [External compressor:xtool]
  header    = 0
  packcmd   = xtool precomp {options} -c32mb $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
  unpackcmd = xtool decode {options} $$arcpackedfile$$.tmp $$arcdatafile$$.tmp
  ```

### Optional Quick-Test GUI (`./gui/`)

For users who want to quickly test `arc` / `unarc` without typing command-line flags, a lightweight standalone Rust GUI (`eframe` / `egui`) is included in [`gui/`](gui/). It is simply a small convenience wrapper around the CLI binaries (not intended as a full-featured archive manager) and is also available as optional standalone GUI packages on GitHub Releases — place `freearc-gui` / `freearc-gui.exe` alongside `arc` and `unarc` (or in your `PATH`), or build it locally with:
```bash
cd gui && cargo build --release
```

---

## Performance & Multithreading Architecture

The native C/C++ engine incorporates a multi-tier multithreading architecture and targeted hardware optimizations while preserving strict 100% bit-exact output determinism:

* **True Intra-Stream Multithreading (`4x4` Codec)**:
  * For single solid streams (`arc a archive.arc ...`), FreeArc compresses/decompresses chunks in parallel across `N` worker threads into a single continuous solid `DATA_BLOCK` without breaking solid ratios.
  * Automatically deployed in auto-profiles (`-m4`..`-m9` and `-mx` / `-m4x`..`-m9x` in `-nobitexact`) whenever `>= 3` CPU cores are detected.
* **x86-64 / ARM64 Assembly Kernels (`MF_ASM=1` / `LZMA_ASM=1`)**:
  * Hand-written x86-64 match finders for bit-exact LZMA (`LzFind_x86_64.S`), `-nobitexact` LZMA SDK 25 (`LzFind25_x86_64.S`), and Tornado (`tor_match_x86_64.S`) using shared System V / Win64 ABI macros and runtime `CPUID`/`XGETBV` AVX2/SSE2 match-extension dispatch (`fa_cpu_x86_64.S`), alongside `LzmaDecOpt.S` (x86-64) and `LzmaDecOpt_arm64.S` (ARM64) LZMA decoder kernels.
  * Branchless binary-tree descent (`cmov`), ahead-of-time node prefetching, and AVX2/SSE2 match extension with C fallback (`MF_ASM=0` / `LZMA_ASM=0`) for portability.
* **Multi-Threaded Codec Internals & Fast Extraction**:
  * **LZMA2 SDK 25 Optimal Parser (`-nobitexact`)**: AVX2/SSE2 vectorized match extension inside `GetOptimum` paired with adaptive BT4 pruning (`stagnation abort` and `good-match` cutoffs).
  * **Parallel `4x4` PPMd & Fast Range Coding**: Multi-threaded `Dict` (`DictEncode`) + `LZP` + `PPMd` compression/decompression across CPU cores, per-thread arena reuse, 2 MB transparent hugepage (`THP`) sub-allocator hints, write coalescing, and division-free range coding.
  * **REP & DICT Vectorization**: Multi-threaded `REP` hasher with vectorized forward/backward match extensions, and early-abort skip logic in `DICT` for incompressible blocks.
* **True 64-bit Address Space & Memory Scaling**:
  * Legacy FreeArc 0.67 was constrained by 32-bit virtual memory limits on large datasets, high thread counts, or dictionaries `> 1 GB`.
  * `freearc-c` operates with native 64-bit pointers across Linux (`x86_64`, `aarch64`, `riscv64`) and Windows (`win64`), scaling cleanly to multi-gigabyte dictionaries.
* **Overlapping Asynchronous I/O Pipeline & Multi-Block Engine**:
  * Dual-buffering background reader with on-the-fly SIMD CRC-32 and background block writer/worker pool for multi-block modes (`-s-`, `-s<size>`, `-s<N>f`) with deterministic sequential flushing.
* **Bit-Exact Auto-Profiles & File Routing**:
  * Faithful emulation of original FreeArc Haskell auto-presets (`-m0` to `-m9`, `-mx`, `-m1x` to `-m9x`) and built-in `arc.groups` classification (`$text`, `$code`, `$compressed`, `$exe`, `$iso`, `$precomp`, `$obj`, `$bmp`, `$wav`, plus `$dna` and `$compressed_img` in `-nobitexact`).
  * Multi-threaded content-based datatype detection routing audio to `TTA`, bitmaps to `MM+GRZip/LZMA`, and object files to `DELTA+LZMA`, with standard `gerpn` ordering in Bit-Exact mode (`file_sort_smart` in `-nobitexact`).
* **Hardware-Accelerated CRC-32 (PCLMULQDQ / ARMv8 CRC32x)**:
  * Carry-less multiplication (`_mm_clmulepi64_si128`) on x86-64 and hardware `__crc32d`/`__crc32b` on ARM64, with slicing-by-8 scalar fallback elsewhere.
* **Vectorized TTA & `O(1)` GRZip MTF**:
  * Single-pass stereo deinterleaving/decorrelation and SIMD polynomial prediction in TTA, and `O(1)` inverse rank table (`MTF_Pos[256]`) in GRZip.
* **Compiler & Link-Time Optimization**:
  * Linux x86_64 production builds use `-O3`, Link-Time Optimization (`-flto=auto`), dead code elimination (`-Wl,--gc-sections`), and stripping (`sstrip` / `strip --strip-all`); Windows x64 and Linux ARM64 builds compile with `-O3` and `-s`.

---

## Ratio Optimization Mode: `-nobitexact`

The primary goal of this project is a faithful reimplementation of FreeArc in C/C++, reproducing the exact behavior of the historical 0.67 binary so archives remain bit-for-bit identical with it. While building `freearc-c`, several opportunities emerged to push ratios and throughput further where parameters or heuristics were previously throttled for 32-bit constraints or historical bit-exactness.

Specifying **`-nobitexact`** (alias: **`--max-ratio`**) lifts those legacy bit-exactness caps during **archive creation** while keeping the resulting container and streams **100% compatible with the FreeArc 0.6x format** and extractable by legacy Windows `unarc.exe 0.67`. It adds no proprietary codecs or format changes—gains come strictly from smarter file sorting, group routing, parameter selection, and MDL probing over existing standard algorithms.

### Benchmark Results on Matt Mahoney 10 GB Corpus (`10,000,000,000 B` / `9.313 GiB` payload)

Measured on an **11th Gen Intel® Core™ i3-1115G4 @ 3.00GHz** (2 cores / 4 threads, AVX2/AVX-512, NVMe SSD):

| Compressor / Profile | Archive Size | Ratio | Encoding Time | Decoding Time |
| :--- | :--- | :--- | :--- | :--- |
| **FreeArc 0.67 legacy (`-m5`)** | 3,641,108,696 B (3.391 GiB) | 36.41% | `23.80 min` (`1,428.00 s`) | `239.97 s` (`t`) / `289.18 s` (`x`) |
| **FreeArc-c Bit-Exact (`-m5`)** | 3,641,108,730 B (3.391 GiB) | 36.41% | `19.51 min` (`1,170.45 s`) | `177.69 s` (`t`) / `184.88 s` (`x`) |
| **FreeArc-c `-nobitexact` (`-m5`)** | 3,350,993,828 B (3.121 GiB) | 33.51% | `18.59 min` (`1,115.24 s`) | `386.09 s` (`x`) |
| **FreeArc 0.67 legacy (`-m9`)** | 2,944,952,842 B (2.743 GiB) | 29.45% | `103.32 min` (`6,198.97 s`) | `528.40 s` (`t`) / `592.59 s` (`x`) |
| **FreeArc-c Bit-Exact (`-m9`/`-mx`)** | 2,940,460,345 B (2.739 GiB) | 29.40% | `99.96 min` (`5,997.81 s`) | `373.94 s` (`t`) / `387.04 s` (`x`) |
| **FreeArc-c `-nobitexact` (`-m9`/`-mx`)** | **2,926,616,302 B (2.726 GiB)** | **29.27%** | `138.67 min` (`8,319.95 s`) | `327.24 s` (`t`) / `334.59 s` (`x`) |
| **7-Zip 26.02 Ultra (`-mx=9 -ms=on`)** | 3,652,676,518 B (3.402 GiB) | 36.53% | `82.19 min` (`4,931.5 s`) | `76.3 s` |
| **Zstandard 1.5.4 (`--ultra -22 -T4`)** | 3,816,208,568 B (3.554 GiB) | 38.16% | `118.38 min` (`7,102.8 s`) | `27.7 s` |

#### Multi-Core Windows Scaling (`v1.4.8`, `10C / 16T`)

Independent Windows 11 Pro run reported in [Issue #9](https://github.com/seb3773/freearc-c/issues/9) by `sergey3695` using **FreeArc-c v1.4.8** (`win64`) on an **Intel® Core™ i7-12650H** (10 cores / 16 threads, 32 GiB DDR5, NVMe SSD, `79,431` files / `10,000,000,000 B` = `9.31 GiB`):

| Profile | Engine | Archive Size | Ratio | Encoding Time (vs Legacy) | Decoding (`unarc` Modern / Legacy `0.67`) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **`-m1`** | Legacy `0.67` | `4,298,703,957 B` | `42.99%` | `43.31 s` (`2.61T`) | `18.07 s` / `32.89 s` |
| **`-m1`** | FreeArc-c Bit-Exact | `4,280,026,197 B` | `42.80%` | `38.21 s` (`2.16T`, `1.13×`) | `19.08 s` / `40.00 s` |
| **`-m1`** | FreeArc-c `-nobitexact` | `4,262,635,300 B` | `42.63%` | `39.52 s` (`2.30T`, `1.10×`) | **`12.23 s`** / `24.28 s` |
| **`-m3`** | Legacy `0.67` | `3,837,806,498 B` | `38.38%` | `218.93 s` (`2.37T`) | `27.35 s` / `69.57 s` |
| **`-m3`** | FreeArc-c Bit-Exact | `3,832,903,982 B` | `38.33%` | `124.08 s` (`3.65T`, **`1.76×`**) | `34.62 s` / `84.75 s` |
| **`-m3`** | FreeArc-c `-nobitexact` | `3,812,633,123 B` | `38.13%` | **`63.57 s`** (`9.70T`, **`3.44×`**) | **`23.04 s`** / `49.04 s` |
| **`-m5`** | Legacy `0.67` | `3,641,735,068 B` | `36.42%` | `590.06 s` (`4.10T`) | `83.17 s` / `150.88 s` |
| **`-m5`** | FreeArc-c Bit-Exact | `3,641,735,219 B` | `36.42%` | **`224.88 s`** (`14.32T`, **`2.62×`**) | **`39.02 s`** / `87.90 s` |
| **`-m5`** | FreeArc-c `-nobitexact` | `3,546,466,488 B` | `35.46%` | `349.83 s` (`10.42T`, `1.69×`) | `61.35 s` / `99.80 s` |
| **`-m9`** | Legacy `0.67` | `2,946,820,603 B` | `29.47%` | `5,525.22 s` (`92.09 min`, `1.12T`) | `170.81 s` / `454.63 s` |
| **`-m9`** | FreeArc-c Bit-Exact | `2,940,623,345 B` | `29.41%` | `4,962.11 s` (`82.70 min`, `1.19T`, `1.11×`) | `115.68 s` / `337.84 s` |
| **`-m9`** | FreeArc-c `-nobitexact` | **`2,924,686,580 B`** | **`29.25%`** | **`866.87 s`** (`14.45 min`, `8.67T`, **`6.37×`**) | **`61.09 s`** / `142.23 s` |
| **`-mex9`** | Legacy `0.67` | `3,025,370,709 B` | `30.25%` | `2,091.27 s` (`34.85 min`, `2.34T`) | `42.63 s` / `101.52 s` |
| **`-mex9`** | FreeArc-c Bit-Exact | `3,032,484,513 B` | `30.32%` | **`565.67 s`** (`9.43 min`, `13.20T`, **`3.70×`**) | **`40.47 s`** / `118.26 s` |
| **`-mex9`** | FreeArc-c `-nobitexact` | `2,935,682,301 B` | `29.36%` | `799.89 s` (`13.33 min`, `9.16T`, `2.61×`) | `60.69 s` / `134.90 s` |

*Benchmarks measured on FreeArc-c v1.4.8 by [`@sergey3695`](https://github.com/sergey3695) — see [Issue #9](https://github.com/seb3773/freearc-c/issues/9).*

> **Key takeaways on 16 threads:** `-nobitexact -m9` shrinks the 10 GB corpus to **29.25% (`-22.13 MB` vs Legacy `-m9`)** in **`14.45 min` vs `92.09 min` (`6.37×` faster encode; `5.72×` faster than Bit-Exact `-m9`)**, and modern `unarc.exe` extracts it in **`61.09 s`** (**`7.44×` faster** than legacy `unarc 0.67` on Legacy `-m9` and **`2.33×` faster** on the same `-nobitexact` archive). `-nobitexact -m5` trims **`-95.27 MB`** over Bit-Exact `-m5` while remaining **`1.69×` faster** than Legacy `-m5` (whereas Bit-Exact `-m5` runs at **`2.62×`** Legacy speed with **`14.32T`** saturation).

> [!NOTE]
> **Architectural Note on Bit-Exact Parity vs 32-bit `Arc.exe 0.67`:**
> - **100% Block-by-Block Parity (`-m5`: `289 / 289`, `-m9`: `281 / 283`):** Across the entire 10 GB Matt Mahoney corpus (`83,436` files, `10,000,000,000 B`), `FreeArc-c` Bit-Exact `-m5` matches `Arc.exe 0.67` identically on **all `289 / 289` solid blocks (`0` block diffs, `3,640,446,566 B == 3,640,446,566 B` compressed payload)**, including `$text` (`Dict` `qsort()` parity in [src/Compression/Dict/dict.cpp](src/Compression/Dict/dict.cpp)), `$obj`, `mm+grzip`, `tta`, `gerpn` / `reorder`, and `arc.groups` filtering. On `-m9`, **all `281 / 283` un-clamped blocks** match `Arc.exe 0.67` to the exact byte, and both `-m5` and `-m9` archives pass legacy `unarc.exe 0.67 t` cross-verification (`257.31 s` for `-m5`, `571.14 s` for `-m9`).
> - **64-bit `-m9` Memory Headroom vs 32-bit `Arc.exe 0.67` (`LimitCompMem`):** The only 2 differing blocks in `-m9` (`B225` `$obj` `507 MB` and `B226` main `7.56 GB`) occur because the historical 32-bit Windows `Arc.exe 0.67` binary is constrained by its 2 GiB user-space virtual memory limit, silently clamping `-m9` downward at runtime (`rep:1600mb+exe+delta+lzma:163mb` and `rep:489mb+delta+lzma:163mb`). As a native 64-bit build, **FreeArc-c Bit-Exact `-m9` preserves the exact un-clamped `-m9` preset (`rep:2040mb+exe+delta+lzma:254mb` and `lzma:254mb` on `$obj`, saving `4,492,551 B` on those two blocks)** while remaining faster than legacy `Arc.exe` (`99.96 min` vs `103.32 min` encode, `373.94 s` vs `528.40 s` decode `t`).

* **Per-Level Scaling (`1.300 GiB` Mixed Corpus Subset — `23,610` files, `1,395,675,499 B`)**:
  `-m1..-m5` prioritize fast everyday throughput (`-m5`: `535,937,911 B`), while `-m6..-m9` scale independently in ratio, encode speed, and decode speed against `Bit-Exact` (`-m6..-m9`), with full `unarc.exe 0.67` compatibility:

  | Level | `Bit-Exact` Size | `-nobitexact` Size | Size Gain | Enc (`Bit` -> `nbx`) | Dec `unarc t` / `x` (`Bit` -> `nbx`) | `unarc 0.67` |
  | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
  | **`-m6`** | `531,832,601 B` | **`525,069,819 B`** | **−6.76 MB** | `487.23 s` -> **`153.16 s` (`3.18×`)** | `87.79 s / 87.42 s` -> **`66.83 s / 67.36 s`** | **All OK** |
  | **`-m7`** | `529,429,290 B` | **`523,901,937 B`** | **−5.53 MB** | `571.55 s` -> **`423.12 s` (`1.35×`)** | `90.39 s / 91.33 s` -> **`68.54 s / 69.86 s`** | **All OK** |
  | **`-m8`** | `528,493,074 B` | **`523,559,290 B`** | **−4.93 MB** | `601.54 s` -> **`430.25 s` (`1.40×`)** | `92.40 s / 92.58 s` -> **`76.21 s / 75.34 s`** | **All OK** |
  | **`-m9`** | `528,437,734 B` | **`523,167,755 B`** | **−5.27 MB** | `645.75 s` -> **`556.19 s` (`1.16×`)** | `102.41 s / 104.34 s` -> **`72.07 s / 79.52 s`** | **All OK** |

* **vs 7-Zip Ultra & Zstandard (`-m9`)**: On the Matt Mahoney 10 GB corpus (`83,437` files, `10,000,000,000 B`), `-nobitexact -m9` achieves **`2,926,616,302 B` (`29.27%`)**, saving **692.43 MiB** over 7-Zip 26.02 (`-mx=9 -ms=on`) and **17.49 MiB (`18.34 MB`)** over FreeArc 0.67 legacy (`-m9`).
* **100% Backward Compatible with `unarc.exe 0.67`**: All `-nobitexact` archives (`-m1..-m9` and `-m1x..-m9x` / `-mx`) pass full integrity verification (`unarc.exe t`, `All OK`, `rc=0`) under both native Windows and Wine using the historical FreeArc 0.67 CLI unpacker (`452.91 s` for the `10 GB` `-m9` archive).

> [!NOTE]
> **Legacy 32-bit `unarc.dll` (0.67) vs `-m7..-m9` Memory Budget:**
> Historical 32-bit `unarc.exe 0.67` is built with `LARGEADDRESSAWARE` (4 GiB virtual address space on 64-bit Windows), so it unpacks all `-m1..-m9` archives cleanly. By contrast, a 32-bit host process loading the old 32-bit `unarc.dll 0.67` **without** `LARGEADDRESSAWARE` (2 GiB VA limit, e.g. stock Inno Setup installers) can hit `tempfile`/allocation limits on **`-nobitexact -m7..-m9`** (which pair `rep:512m..2040m` with parallel `4x4` workers) as well as **un-clamped 64-bit Bit-Exact `-m9`** (`rep:2040m+lzma:254m`, whereas Bit-Exact `-m1..-m8` fit within 2 GiB). For those heavy presets, use the modern 64-bit `FreeArc-c` `unarc.dll` (drop-in `FreeArcExtract`), `unarc.exe`, or an LAA-enabled host. If you specifically need to target a legacy non-LAA 32-bit `unarc.dll` host at encoding time, prefer **`-m5` / `-m6`** (both `-nobitexact` and Bit-Exact) or cap per-stage dictionaries with **`-ld`** (e.g. `-ld768m` or `-ld512m`, noting `-ld` applies per stage so total VA remains below 2 GiB).

### Architecture in `-nobitexact` Mode

* **Two-Tier Preset Strategy (`-m1..-m4` fast, `-m5` balanced, `-m6..-m9` high-ratio)**: `-nobitexact -m5` uses `rep:192m`, `$text` `dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+4x4:b32mb:ppmd:8:96mb:r`, and `4x4:lzma` `96mb` workers with `normal:bt4:48:mc32`; `-m6..-m9` / `-m6x..-m9x` (`-mx`) scale `rep` from `384m` to `2040m`, LZMA worker dicts from `64m` up to `256m` caps (`128m` under the standard budget) with `fb` `64..273` and `mc` `32..128`, plus AVX2/SSE2 optimal parsing and `LzFind25_x86_64.S` kernels.
* **Content-Aware Solid Sorting (`file_sort_smart` + SimHash LSH)**: Groups files by datatype/extension class, structural entropy & Morton-coded byte signature (or 4% GC bins for `$dna`), subpath stem clustering, file size, and locality-sensitive hashing (SimHash) across large text/default blocks.
* **Specialized Group Pipelines & Isolation**:
  * `$code`: `rep+lzma:...:lc4:lp0:pb0` tuned for source code (or folded into `$text` below 64 MB).
  * `$text`: `-m6..-m9` apply `rep:384m..2040m+dict:p:128m:80%+4x4:b32mb:ppmd:9..12:384mb:r` (PPMd memory falls back to `256m` under the standard RAM budget; content-routed `.tar` files deduplicate against unpacked trees without LZP overhead); `-m5` uses `rep:192m+dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+4x4:b32mb:ppmd:8:96mb:r`; `-m1..-m4` use their own Tornado/LZMA pipelines (`-m2` routes `$text` to `grzip:m4`).
  * `$dna`: `rep:...:l128:s64+` paired with `4x4:b64m:ppmd:7` (`-m5`/`-m6`), `4x4:t2:b128m:lzma:128m:normal:bt4:64:mc32..48:lc3:lp0:pb0` (`-m7`/`-m8`), and `lzma:254m:normal:bt4:64:mc64:lc3:lp0:pb0` (`-m9`).
  * `$bmp`: Solid `$bmp` blocks use `mm+rep:256m+4x4:b64m:grzip:m1:l2048:a` on `-m6..-m9`, selecting explicit `mm:3*8+` / `mm:1*8+` / `mm:4*8+` via MDL probing.
  * `$exe`: PE/ELF magic verification (`detect_x86_exec_magic`) isolates x86/x86_64 binaries while keeping non-x86 executables separate; on `-m6..-m9`, `$obj` forms its own solid block separate from `default`.
  * `$compressed`, `$compressed_img` & `$precomp`: Fast routing bypasses disk entropy probing for compressed containers (`rep+4x4:tor:8m:c3`), applies entropy-checked `4x4:b64m:r0:lzma` to JPEG/PNG/GIF/WebP in `-m6..-m9`, and `rep+4x4:lzma` to PDF/SWF containers.
  * **Custom `arc.groups` / `--groups` & `-m$group=.../` Precedence**: When an on-disk `arc.groups` file, `--groups=<FILE>`, or an explicit slash group route (`-m$group=.../`) is active under `-nobitexact`, non-`$default` group rules match first (case-insensitively on `$group` names) and bypass `-nobitexact` content probing for those matched files, while preserving small custom groups instead of folding them into `$default`. Unmatched files still benefit from full `-nobitexact` content-based auto-detection (`$text`, `$code`, `$exe`, `$bmp`, etc.), making it seamless to route specific extensions to custom or CLS pipelines alongside `-nobitexact`.
* **Fast 4 MiB MDL Block Selection**: Probes distributed 4×1 MiB windows (`tor:8m:c3`, `delta+lzma:4m` vs `lzma:4m`, `ppmd`, explicit `mm:3*8/1*8/4*8` + `grzip:m1/m2`, and LZMA `lc/lp/pb` modes) on blocks `>= 12 MiB` (`>= 2 MiB` for `$bmp`) to skip ineffective filters or switch straight to Tornado on incompressible payloads.

### Built-in SREP Integration (Experimental Companion)

As noted in the disclaimer below, I am not Bulat Ziganshin, and bit-exact parity remains the default contract of `freearc-c`. However, because SREP was authored by Bulat within the same ecosystem and C++ architecture, integrating it natively is a natural convenience with zero format changes: `-msrep:...` / `-srep` encodes and decodes SREP `v1`–`v4` out of the box with no side-by-side `srep.exe` or `arc.ini`, while preserving CLI & `arc.ini` switch parity (see [`CLI_REFERENCE.md`](CLI_REFERENCE.md#option-precedence-combinations--compatibility-matrix)), producing standard `0x01`-framed streams compatible with legacy `unarc 0.67 + srep`, and honoring `--external-srep`.

Shipping clean-room native SREP codecs ([`src/Compression/SREP/srep_enc.cpp`](src/Compression/SREP/srep_enc.cpp) and [`src/Compression/SREP/srep_dec.cpp`](src/Compression/SREP/srep_dec.cpp)) keeps decoder-only builds strictly `FREEARC_DECOMPRESS_ONLY`, optimizes both encode and decode throughput (zero-temp-archive in-memory piping, threaded Pass 1 hashing, single-pass `KeyedDigest`/unrolled MD5, `O(1)` chunked history, and min-heap `Future-LZ` pending matches), and hardens decoding with 64-bit bounds checks, strict `-lc`/`-ld` RAM caps, and OS-cleaned temporary window spill.

---

## Decoder Library & DLL API (`unarc.dll` / `libunarc`)

FreeArc-c provides an embeddable 64-bit decoder library sharing the exact same decompression engines (LZMA/LZMA2 x64 ASM, Tornado, PPMd, GRZip, REP, SREP `v1`–`v4`, LZP, Delta, Dict, BCJ, MM/TTA, `4x4`, and AES/Blowfish/Twofish/Serpent cryptography) while turning fatal CLI exits into clean negative return codes and callbacks. Calls are thread-safe (serialized via an internal mutex while preserving internal `4x4` multithreading).

See [`src/unarc.h`](src/unarc.h) for the full C interface, supporting two APIs:

1. **Legacy Win32/Win64 DLL API** (compatible with original FreeArc `Addons/Unarc-DLL` callers):
   ```c
   int  FreeArcExtract(unarc_legacy_callback callback, ...); /* NULL- or ""-terminated strings */
   void UnloadDLL(void);
   ```
2. **Modern 64-bit C API** (full 64-bit sizes, `userdata` pointer, explicit `argc`/`argv`):
   ```c
   int         unarc_run(int argc, const char *const *argv, unarc_callback callback, void *userdata);
   const char *unarc_version(void);
   const char *unarc_last_error(void);
   const char *unarc_error_string(int errcode);
   void        unarc_cleanup(void);
   ```
   Supported callback events (`what`): `"total"`, `"read"`, `"write"`, `"filename"`, `"overwrite?"`, `"password?"`, `"error"`, `"total_files"`, `"origsize"`, `"compsize"`, and `"list_item"` (modern API `l`/`v`/`lt` listing; legacy `FreeArcExtract` also emits `"timer"`).

### Linking Examples

```bash
# Linux dynamic linking against libunarc.so
gcc app.c -Ibuild/linux -Lbuild/linux -Wl,-rpath,'$ORIGIN' -lunarc -o app

# Linux static linking against libunarc.a
gcc -DUNARC_STATIC app.c -Ibuild/linux build/linux/libunarc.a -lstdc++ -lpthread -lm -o app

# Windows 64-bit (MinGW-w64) linking against unarc.dll via import library
x86_64-w64-mingw32-gcc app.c -Ibuild/win64 build/win64/libunarc.dll.a -o app.exe
```

---

## Project Structure

```
.
├── build/
│   ├── linux/           # Linux x86_64 binaries & libs (arc, unarc, arc.sfx, libunarc.so/.a, unarc.h)
│   ├── linux-arm64/     # Linux ARM64 binaries & libs (arc, unarc, arc.sfx, libunarc.so/.a, unarc.h)
│   ├── linux-riscv64/   # Linux RISC-V 64 binaries & libs (arc, unarc, arc.sfx, libunarc.so/.a, unarc.h)
│   └── win64/           # Windows 64-bit binaries & DLL (arc.exe, unarc.exe, arc.sfx.exe, unarc.dll, libunarc.dll.a, unarc.h)
├── build.sh             # Fast multi-mode Linux build script
├── build_deb.sh         # Complete Linux build + test + Debian .deb packager
├── arc.ini.example      # Annotated sample configuration file
├── arc.groups.example   # Optional file-type groups mapping formats to 64-bit CLS plugins
├── Makefile             # Root Makefile (CLI, lib/dll, riscv64, cls, test*, deb, install, clean targets)
├── README.md            # Project documentation
├── CLS_64BITS.md        # 64-bit CLS v0.10/v0.11 guide (Windows DLL & Linux .so plugins, dev examples)
├── FPM.md               # FPM (FreeArc Plugin Module) ABI v1 guide & C SDK (archive-level plugins)
├── CLI_REFERENCE.md     # Complete CLI reference, profiles, methods & option matrix
├── SFX_REFERENCE.md     # Self-extracting executable (SFX) variants & --embed-cls reference
├── FORMAT.md            # FreeArc .arc container technical specification
├── docs/                # Single-page HTML Handbook EN/FR/RU (source .html, LZ0 self-extracting .lz0.html, minify_handbook.py, MIT lz0.py)
├── LICENSE              # GPL-2.0 License
├── man/                 # Standard roff manual pages (arc.1, unarc.1)
├── src/                 # Native C/C++ & x86-64/ARM64 ASM source code
│   ├── arc.cpp          # Archiver CLI, routing, sorting & management logic
│   ├── unarc.cpp        # Unpacker CLI & extraction logic
│   ├── unarc.h          # Public C library & Win64 DLL header
│   ├── unarc_dll.cpp    # Thread-safe C library / Win64 DLL entry points & recovery layer
│   ├── ArcStructure.h   # FreeArc archive format structures & parser
│   ├── ArcProcess.h     # High-level archive processing routines
│   ├── ArcCommand.h     # CLI options parser & dispatcher
│   ├── ArcIni.h         # arc.ini discovery and configuration parser
│   ├── CUI.h            # Console UI helpers and technical lt block/file table formatting
│   ├── Checksum.h/.cpp  # Accelerated MD5 & SHA-256 sidecar generation/verification
│   ├── Environment.h/.cpp # Hardware detection, CRC-32, SIMD and platform helpers
│   ├── nbx_feat.h/.cpp  # Fast -nobitexact content feature & multimedia/incompressibility analyzer
│   ├── WinCompat.h      # Windows 64-bit POSIX compatibility shims
│   ├── FpmHost.h/.cpp   # Lazy FPM plugin loader (excluded from SFX & libunarc)
│   └── Compression/     # Codecs (4x4, LZMA, LZMA2/sdk25, PPMD, GRZip, Tornado, TTA, SREP enc/dec, CLS, Filters, asm/)
├── cls/                 # Native 64-bit CLS v0.10/v0.11 plugins (53 default C/C++ + 4 optional Rust + 4 optional Free Pascal = 61 — see CLS_64BITS.md), common/cls_stdio_bridge.hpp, templates/ & presets/ (lolz, pja)
├── fpm/                 # FreeArc Plugin Modules (ABI v1 fpm.h, Makefile, 22 plugins — see FPM.md)
├── gui/                 # Optional lightweight Rust (eframe) CLI wrapper GUI for quick testing
├── bench/               # Decoder & encoder A/B benchmark harnesses and fuzzers
├── tests/
│   ├── run_tests.sh        # Linux x86_64 automated test suite
│   ├── run_tests_win64.sh  # Windows 64-bit & Wine interoperability test suite
│   ├── run_tests_arm64.sh  # Linux ARM64 QEMU conformance test suite
│   ├── run_tests_riscv64.sh # Linux RISC-V 64 QEMU test suite
│   ├── run_tests_lib.sh    # Decoder library/DLL test runner (Linux, Win64, ARM64, RISC-V 64)
│   ├── test_lib_host.c     # C host test harness (FreeArcExtract, unarc_run, static & dlopen/LoadLibrary)
│   ├── test_bitexact.sh    # Bit-exact parity & crypto roundtrip checker
│   ├── test_parity_067.sh  # Direct 0.67 Wine parity across -m1..-m9x, multi-chunk dict, MT 4x4:lzma & sort orders
│   ├── test_arc_ini.sh     # arc.ini configuration parity & external compressor safety suite
│   ├── test_checksum.sh    # MD5 / SHA-256 sidecar generation & pre-extraction verification suite
│   ├── test_cls.sh         # CLS v0.10/v0.11 cross-platform host & default C/C++ plugins test suite (61 plugins exist in cls/: 53 + 4 Rust + 4 FPC)
│   ├── test_cls_abi.py     # CLS ABI/hardening suite across all built plugins
│   ├── test_fpm_abi.py     # FPM ABI v1 conformance suite
│   ├── reference/          # Legacy reference archives/fixtures
│   ├── test_srep_decoder.sh # Built-in SREP v1..v4 decoder conformance & fuzz suite
│   ├── test_srep_encoder.sh # Built-in SREP encoder, -lc spill & 0.67 interop suite
│   ├── test_security.sh    # Adversarial archive, path traversal & bounds-hardening suite
│   ├── test_sfx.sh         # Self-extracting executable (SFX) & --embed-cls test suite
│   ├── test_recovery.sh    # Reed–Solomon recovery record (rr / r) test suite
│   ├── test_legacy_compat.sh # Legacy FreeArc 0.67 CLI/command/option compatibility suite
│   └── test_compat_modes.sh # Compatibility modes & legacy 0.67 Wine parity suite
└── tests_files/         # Test artifacts
    ├── corpus/          # Standard test corpus (binaries, text, code, nested dirs)
    └── samples_legacy/  # Legacy FreeArc .arc archives (example.arc, data2.arc)
```

---

## Debian / Ubuntu Packaging

Build a standard `.deb` package with a single command:
```bash
./build_deb.sh
```
This automatically compiles the Linux x86_64 suite, runs the test suite, and packages stripped binaries, manpages, and documentation into a standalone Debian package (`freearc_1.5.2_amd64.deb`).

To install the generated package:
```bash
sudo dpkg -i freearc_1.5.2_amd64.deb
```

---

## Authors & Credits

* **Original FreeArc Format & Algorithms**: Bulat Ziganshin
* **Native C/C++ Implementation**: [seb3773](https://github.com/seb3773)
* **Special Thanks & Contributions**:
  * [@ant-sh](https://github.com/ant-sh) for rigorous stress-testing on large real-world multi-gigabyte datasets, valuable edge-case bug reports, and validating extraction parity against the reference engine.
  * [@sergey3695](https://github.com/sergey3695) for detailed bug reports, proposed code fixes, and multi-core corpus benchmarking.
  * [@audiofeel](https://github.com/audiofeel) for real-world `unarc.dll` integration feedback and building [`FAExtract`](https://github.com/audiofeel/FAExtract), an Inno Setup extraction wrapper powered by FreeArc-c's `unarc.dll`.
* **Bundled 64-Bit CLS Plugins (`cls/`) Upstream Libraries**:
  * `cls-zstd`: [facebook/zstd](https://github.com/facebook/zstd) (v1.6.0, BSD-3-Clause)
  * `cls-lz4`: [lz4/lz4](https://github.com/lz4/lz4) (v1.12.0, BSD-2-Clause)
  * `cls-zpaq`: [zpaq/zpaq](https://github.com/zpaq/zpaq) / [mattmahoney.net/zpaq](https://mattmahoney.net/zpaq/) (`libzpaq` v7.15 by Matt Mahoney, Public Domain / Unlicense)
  * `cls-brotli`: [google/brotli](https://github.com/google/brotli) (v1.2.1, MIT)
  * `cls-bzip3`: [iczelia/bzip3](https://github.com/iczelia/bzip3) (v1.5.5, LGPL-3.0-or-later)
  * `cls-lizard`: [inikep/lizard](https://github.com/inikep/lizard) (v2.2, `45be437`, BSD-2-Clause)
  * `cls-lzav`: [avaneev/lzav](https://github.com/avaneev/lzav) (v7.2 by Aleksey Vaneev, MIT)
  * `cls-bcm`: [encode84/bcm](https://github.com/encode84/bcm) (by Ilya Muravyov, Apache-2.0) & [IlyaGrebnov/libsais](https://github.com/IlyaGrebnov/libsais) (Apache-2.0 with LLVM Exceptions)
  * `cls-bitshuffle`: [kiyo-masui/bitshuffle](https://github.com/kiyo-masui/bitshuffle) (by Kiyoshi Masui, MIT)
  * `cls-reflate`: [icodywu/zlib-turbo](https://github.com/icodywu/zlib-turbo) (v1.2.3, based on [madler/zlib](https://github.com/madler/zlib) v1.4, zlib License) & [ebiggers/libdeflate](https://github.com/ebiggers/libdeflate) (v1.27, MIT)
  * `cls-base64`: [aklomp/base64](https://github.com/aklomp/base64) (BSD-2-Clause)
  * `cls-uharc`: [seb3773/uharc](https://github.com/seb3773/uharc) (pure C99 UHARC 0.6b ALZ/PPM/LZP reimplementation, MIT)
  * `cls-rz`: [seb3773/RZ-c](https://github.com/seb3773/RZ-c) (pure C11 Razor RZ 1.03.7 ROLZ/DP/LMS/x86 reimplementation, MIT)
  * `cls-sqx`: [seb3773/Squeez-c](https://github.com/seb3773/Squeez-c) (pure ANSI C99 SQX v1.1/v2.0 methods 1–7: LZH, Audio 2.0, PPMd var. I, Ultra, MIT)
  * `cls-paqi`: [baiango/paqi](https://github.com/baiango/paqi) (optional Rust 2D context-mixing codec, pinned core without `image`/AV2, strictly bit-exact JPEG/BMP/PPM/TGA only, MIT-0)
  * `cls-nintendo`: pure C11 bit-exact `Yaz0`/`Yay0`/`MIO0` (+ explicit `fmt=lz10|lz11`) precompressor (MIT, zero deps)
  * `cls-wavpack`: [dbry/WavPack](https://github.com/dbry/WavPack) (`libwavpack`, BSD-3-Clause)
  * `cls-kanzi`: [flanglet/kanzi-cpp](https://github.com/flanglet/kanzi-cpp) (v2.6.0, Apache-2.0)
  * `cls-nanozip`: [YadeWira/nanozip-re](https://github.com/YadeWira/nanozip-re) (NanoZip `lzpf`/`lzhd`/`optimum`/`CM` engines, MIT)
  * `cls-precomp`: [schnaader/precomp-cpp](https://github.com/schnaader/precomp-cpp) (in-memory VFS port with `preflate`, `Brunsli`, `PackJPG`, `PackMP3`, `giflib`, `bzip2`, Apache-2.0)
  * `cls-xtool`: [Razor12911/xtool](https://github.com/Razor12911/xtool) & [Razor12911/xtool-plugins](https://github.com/Razor12911/xtool-plugins) (C++17 port with `preflate`, `LZ4`, `Zstd`, `minilzo` GPL-2.0, CPU `gdeflate` Apache-2.0, `CRILAYLA`, `LZ4Dunia`, `xxHash`, `.ini` / `PrecompEXE` / Oodle loader / `_PrecompFuncs` ABI)
  * `cls-zlib`: [icodywu/zlib-turbo](https://github.com/icodywu/zlib-turbo) (v1.2.3, based on [madler/zlib](https://github.com/madler/zlib) v1.4, zlib License)
  * `cls-bsc`: [inikep/libbsc](https://github.com/inikep/libbsc) / Ilya Grebnov (v3.4.1, `libsais` v2.12.2, BWT & Sort Transform `ST3`–`ST8` + QLFC, Apache-2.0)
  * `cls-lzma2`: [conor42/fast-lzma2](https://github.com/conor42/fast-lzma2) (v1.2.1 via [YadeWira/ultra-fast-lzma2](https://github.com/YadeWira/ultra-fast-lzma2), parallel radix match-finder LZMA2 + XXH32, BSD-3-Clause)
  * `cls-webp`: [webmproject/libwebp](https://github.com/webmproject/libwebp) (v1.6.0, lossless VP8L image compression for BMP/TGA/raw textures, BSD-3-Clause)
  * `cls-unpackmp2`: C99 port by [seb3773](https://github.com/seb3773) (reconstructed from [Shegorat/cls-unpackmp2](https://github.com/Shegorat/cls-unpackmp2), MPEG Layer II `.um2` stream precompressor, BSD-3-Clause)
  * `cls-dds`: Self-contained pure C99 DDS (`DXT1`–`DXT5`, `ATI1`/`ATI2`, DX10 BC1–BC5, BC6H DXGI 94–96, BC7 DXGI 97–99) precompressor (`auto` default, `DDSP` v2 reading v1, `CLS_PROBE`, GPL-2.0)
  * `cls-pcap`: Self-contained pure C99 Classic PCAP (`LE`/`BE`, `µs`/`ns`) & PCAPNG (`LE`/`BE`, `SHB`/`IDB`/`EPB`/`SPB`) precompressor (`PCPP` v1 CRC-32, GPL-2.0)
  * `cls-lzham`: [richgel999/lzham_codec_devel](https://github.com/richgel999/lzham_codec_devel) (v1.1, streaming LZ+Huffman+Arithmetic, Public Domain / MIT)
  * `cls-ecm`: Pure C99 port of Neill Corlett's ECM ([RDCH106/ECM](https://github.com/RDCH106/ECM), CD-ROM Mode 1/2 sector EDC/ECC precompressor, GPL-3.0-or-later)
  * `cls-brunsli`: Google [Brunsli](https://github.com/google/brunsli) + Brotli (dedicated thread-safe lossless `$jpg` JPEG recompression filter, MIT)
  * `cls-balrogg`: [iczelia/balrogg](https://github.com/iczelia/balrogg) (in-process pure C99 lossless Ogg Vorbis / Opus / MP3 / MOD / IT / S3M / XM recompressor, GPL-3.0)
  * `cls-lzo`: Oberhumer [LZO 2.10](http://www.oberhumer.com/opensource/lzo/) (streaming 64-bit port of `lzo1`/`1a`/`1b`/`1c`/`1f`/`1x`/`1y`/`1z`/`2a` with hardened `LZOC` v1 framing, GPL-2.0-or-later)
  * `cls-mp12`: [PMPA](https://github.com/YadeWira/PMPA) by Yade Bravo / YadeWira (pure C99 lossless MPEG-1/2 Audio Layer I & II recompressor with context-mixed arithmetic coding, MIT)
  * `cls-packpnm`: [packjpg/packPNM](https://github.com/packjpg/packPNM) (lossless BMP/PPM/PGM/PBM recompressor, LGPL-3.0)
  * `cls-glza`: [kidq330/GLZA](https://github.com/kidq330/GLZA) by Kennon Conrad (pure-C grammar compressor, Apache-2.0)
  * `cls-raw16`: [team-charls/charls](https://github.com/team-charls/charls) (stateless lossless JPEG-LS for 8/16-bit TIFF/FITS/PNM/raw DEMs, BSD-3-Clause)
  * `cls-cso`: Self-contained CSO v1/v2 & ZSO v1 precompressor + vendored `preflate` (Apache-2.0) & [lz4/lz4](https://github.com/lz4/lz4) (BSD-2-Clause)
  * `cls-ktx2`: Self-contained KTX2 precompressor + vendored [facebook/zstd](https://github.com/facebook/zstd) (BSD-3-Clause), zlib, & [richgel999/miniz](https://github.com/richgel999/miniz) 2.2.0 (MIT)
  * `cls-wwise`: Wwise `.wem`/`.bnk` and FSB5 PCM precompressor (ww2ogg 0.24 BSD, WavPack BSD, [iczelia/balrogg](https://github.com/iczelia/balrogg) GPL-3.0)
  * `cls-mesh`: Self-contained glTF/GLB & raw mesh precompressor + vendored [zeux/meshoptimizer](https://github.com/zeux/meshoptimizer) v1.3+ (`f098fa617d9e063e47b1729a05bd15ba6e1db9e7`, MIT; thread-safe index-encoder version patch)
  * `cls-minecraftw`: Self-contained Minecraft `.mca`/`.mcr` precompressor (Hilbert 32×32 concept from [ChaoticTrials/sbk](https://github.com/ChaoticTrials/sbk), MIT) + vendored `preflate` (Apache-2.0) & [lz4/lz4](https://github.com/lz4/lz4) (BSD-2-Clause)
  * `cls-nest`: Self-contained recursive nested-container precompressor + vendored `preflate` (Apache-2.0), [google/brunsli](https://github.com/google/brunsli)/[brotli](https://github.com/google/brotli) (MIT), & [facebook/zstd](https://github.com/facebook/zstd) (BSD-3-Clause)
  * `cls-precomp2` *(optional Rust)*: [darkskygit/precomp2](https://github.com/darkskygit/precomp2) (v0.3.4, `ba299bc`, Apache-2.0)
  * `cls-paia` *(optional Free Pascal)*: [YadeWira/PAIA](https://github.com/YadeWira/PAIA) (`73b28a4`, MIT; includes [FLIF-hub/FLIF](https://github.com/FLIF-hub/FLIF) v0.4 decoder Apache-2.0, [libwebp](https://github.com/webmproject/libwebp) 1.5.0 tables BSD-3-Clause, & [YadeWira/PJA](https://github.com/YadeWira/PJA) helpers MIT)
  * `cls-ppa` *(optional Free Pascal)*: [YadeWira/PPA](https://github.com/YadeWira/PPA) (v0.9.5, `960a6dd`, MIT; vendors [YadeWira/PJA](https://github.com/YadeWira/PJA) 0.9.26, [YadeWira/pBLAKE3](https://github.com/YadeWira/pBLAKE3), [ebiggers/libdeflate](https://github.com/ebiggers/libdeflate) 1.26, [zlib-ng/zlib-ng](https://github.com/zlib-ng/zlib-ng) 2.3.3, & [google/zopfli](https://github.com/google/zopfli) 1.0.3)
  * `cls-tovyct` *(optional Free Pascal)*: [YadeWira/tovyCT](https://github.com/YadeWira/tovyCT) (v1.2.0, `d977e10`, MIT; vendors [IlyaGrebnov/libsais](https://github.com/IlyaGrebnov/libsais) 2.10.4 Apache-2.0, [IlyaGrebnov/libbsc](https://github.com/IlyaGrebnov/libbsc) 3.4.0 QLFC Apache-2.0, & `pjablake3` from [YadeWira/PJA](https://github.com/YadeWira/PJA) `542504b` MIT)
  * `cls-pja` *(optional Free Pascal)*: [YadeWira/PJA](https://github.com/YadeWira/PJA) (v0.9.27, `63b2386`, MIT; lossless JPEG / JPEG-LS / JPEG 2000 / HTJ2K recompressor)
  * `cls-pco` *(optional Rust)*: [pcodec/pcodec](https://github.com/pcodec/pcodec) (`pco` v1.1.0, Apache-2.0)
  * `cls-balz`: BALZ v1.20 by Ilya Muravyov (ROLZ + CM + E8/E9, Public Domain; wrapper GPL-2.0)
  * `cls-orz` *(optional Rust)*: [richox/orz](https://github.com/richox/orz) (v1.6.1, `29414c6`, stable Rust port, MIT OR Apache-2.0)
  * `cls-hatanaka`: RNXCMP ver.4.1.0 by Yuki Hatanaka, GSI Japan (via [valgur/hatanaka](https://github.com/valgur/hatanaka) `1a20699`, GSI Terms; ref. *Hatanaka 2008, Bull. GSI 55, 21–30*)
  * `cls-mcm`: [mathieuchartier/mcm](https://github.com/mathieuchartier/mcm) (v0.84, `1c44c95`, adapted C++17 in-memory CM engine, GPL-3.0; `MCM1` v1 format)
  * `cls-lz6`: [YadeWira/lz6](https://github.com/YadeWira/lz6) (v2.5.0, `fff97bf`, `lib/` only: MIT + BSD-2-Clause, no GPL `programs/`; `LZ61` v1 format)
  * `cls-zxc`: [hellobertrand/zxc](https://github.com/hellobertrand/zxc) (v1.1.0, `bc4df80`, library only: BSD-3-Clause + rapidhash MIT; `ZXC1` v1 format)
  * `cls-misa77`: [welcome-to-the-sunny-side/misa77](https://github.com/welcome-to-the-sunny-side/misa77) (v0.9.1, `5769bd9b`, MIT; ultra-fast decode WORM codec inside pinned `M771` v1 format)
  * `cls-wlz4`: [icodywu/WZIP](https://github.com/icodywu/WZIP) (`WLZ4` v1.3.0, `51865d5`, BSD-2-Clause; multi-window byte-aligned LZ4-class fast-decode codec inside hardened `WLZ1` v1 format)
  * `cls-decalpha`: Clean-room C99 DEC Alpha `BR`/`BSR` 21-bit branch-displacement filter (`ALP1` v1, GPL-2.0)
  * `cls-dispack`: Pure-C99 port of [YadeWira/PArc](https://github.com/YadeWira/PArc)'s clean-room x86/x86-64 `dispack` filter (`9f160f23`, MIT; hardened `DSP1` v1 format)
  * *Full credit & license table:* see [**`CLS_64BITS.md#5-third-party-credits--licenses-cls`**](CLS_64BITS.md#5-third-party-credits--licenses-cls).
* **Licensing**: The core FreeArc-c engine (`arc`, `unarc`, `arc.sfx`, `libunarc`) is licensed under **GPL-2.0**. Bundled `cls-*.so` / `cls-*.dll` plugins are optional, independently compiled dynamic libraries loaded via the CLS v0.10/v0.11 ABI (`ClsMain`), each remaining under its upstream codec license above.

### Disclaimer & Author's Note

> **Disclaimer:** I am not the author of FreeArc. That distinction matters to me, and I have no intention of taking credit for work that is not mine. FreeArc was created by **Bulat Ziganshin**, whose work I have come to deeply admire through the process of studying the software and reimplementing it in C. He, along with several other remarkable minds from the compression scene of that era, explored ideas and developed techniques that were, in many respects, well ahead of their time.
>
> I genuinely consider Bulat one of the most talented minds in this field. FreeArc is not simply an old archiver that happened to achieve very good compression ratios: behind it lies a remarkably thoughtful architecture, a collection of sophisticated algorithms, and a design philosophy that I believe still holds considerable value today.
>
> I originally started FreeArc-C for a much more modest reason: I wanted native FreeArc support in a small Linux application of mine. I needed a modern, maintainable implementation, so I began working on an independent C reimplementation of the original FreeArc 0.67. I did not anticipate where that work would lead.
>
> Reimplementing the original Haskell code in C, studying its internal mechanisms, and experimenting with its algorithms gave me a much deeper appreciation of what had been accomplished at the time. It also revealed something unexpected: even within the constraints of the original format and its legacy decoder, there was still room for improvement. The result is not only a faithful reimplementation, but also a renewed interest in the possibilities offered by FreeArc's underlying architecture.


