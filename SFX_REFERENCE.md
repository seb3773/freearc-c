# FreeArc-c Self-Extracting Executables (SFX) Guide

Every **FreeArc-c** SFX stub is compiled directly from the modern C/C++ decoder engine ([`src/unarc.cpp`](src/unarc.cpp) with `-DFREEARC_SFX`), supporting multi-threaded `4x4`, built-in `SREP`, CLS v0.10/v0.11 dynamic plugins (`cls-*.so` / `cls-*.dll`), and cross-platform builds for **Linux x86_64**, **Windows x64**, **Linux ARM64**, and **Linux RISC-V 64**.

---

## 1. Available SFX Variants

Four variants are produced per platform by `make` into `build/<platform>/` (`build/` is generated and not tracked in Git; `arc-gui.sfx` on Linux uses X11 dev headers `libx11-dev` when present and otherwise falls back to built-in ABI declarations, while runtime loads `libX11.so.6` via `dlopen`; RISC-V 64 stubs require `make riscv64`):

| Variant | Alias | Linux x64 / ARM64 / RV64 | Windows x64 | Included Capabilities |
|---|---|---|---|---|
| **Standard CLI** | `default` (`-sfx`) | `arc.sfx` | `arc.sfx.exe` | Full built-in codecs (`lzma`, `ppmd`, `grzip`, `tornado`, `tta`, `srep`, `rep`, `delta`, `dict`, `lzp`, `mm`, `bcj`, `4x4`), `AES`/`Serpent`/`Blowfish`/`Twofish`, external `arc.ini`, CLS v0.10/v0.11 (external & `--embed-cls`), `--verify-checksum` |
| **Lightweight Mini** | `mini` | `arc-mini.sfx` | `arc-mini.sfx.exe` | Compact core decoders (`storing`, `lzma`, `bcj`, `rep`, `delta`, `srep`, `4x4`, CLS v0.10/v0.11 external & `--embed-cls`). Omits encryption, legacy extras (`ppmd`/`grzip`/`tornado`/`tta`/`mm`/`lzp`/`dict`), `External` CLI, and checksums for ~43–60% smaller footprint (snapshot values vary by platform/toolchain) |
| **Minimalist GUI** | `gui` | `arc-gui.sfx` | `arc-gui.sfx.exe` | Zip-SFX style extraction dialog (destination input, `Browse...`, overwrite toggle, password & overwrite prompts, progress bar). **Win64**: native Win32 (`-mwindows`, zero external DLLs). **Linux**: runtime `dlopen("libX11.so.6")` with zero link deps (`zenity`/`kdialog` browse if present); automatically falls back to CLI console when `$DISPLAY` is unset, a non-extraction command is used (`-l`/`-v`/`-lt`/`-lb`/`-t` or bare `-p`), or `-s`/`-s1`/`-s2`/`-q` is given |
| **Installer** | `inst` | `arc-inst.sfx` | `arc-inst.sfx.exe` | Extracts payload into a unique temporary directory, runs the configured setup script/binary (`Run=` comment directive or auto-detected installer), forwards child exit status, and recursively wipes the temp directory |

---

## 2. Creating & Cross-Creating SFX Packages

Both `arc a -sfx[=ALIAS|PATH]` (direct creation) and `arc s` (converting an existing `.arc`) work on any host OS, including generating Windows `.exe` or ARM64/RISC-V ELF executables from Linux x86_64 *(cross-OS aliases such as `-sfx=win64*`, `-sfx=arm64*`, and `-sfx=riscv64*` require the target stubs built first via `make win64` / `make arm64` / `make riscv64`, or a custom `-sfx=/path/to/stub`)*. Pass a basename **without** `.arc` (e.g. `Setup`, not `Setup.arc`) so the output receives `.sfx`/`.exe`; an explicit `.arc` suffix is kept and produces an executable file named `.arc`:

```bash
# 1. Native standard SFX (outputs app.sfx on Linux, app.exe on Windows)
arc a -sfx app app_files/

# 2. Native lightweight mini SFX (e.g. with SREP+LZMA or CLS plugins)
arc a -sfx=mini -msrep+lzma bundle.sfx payload/

# 3. Cross-create a Windows x64 GUI SFX directly from Linux (outputs Setup.exe automatically)
arc a -sfx=win64-gui Setup app_files/

# 4. Cross-create an ARM64 mini SFX from x86_64
arc a -sfx=arm64-mini deploy_arm64.sfx payload/

# 5. Convert an existing archive with checksum sidecar verification support
arc s --sha256 backup.arc backup.sfx

# 6. Single-file self-contained SFX with embedded CLS plugins (e.g. zstd, cross-Win64)
arc a -sfx=win64-gui --embed-cls -msrep+zstd Setup app_files/
```

### Supported `-sfx=...` Aliases

| Platform prefix | Output extension | Common valid aliases (parser also accepts `win`/`windows`/`win32`, `linux64`/`x64`/`amd64`, `aarch64`, `rv64`, `std`/`default`/`full`/`cli`, `tiny`, and `_` separators) |
|---|---|---|
| Host OS default | `.sfx` (Unix) / `.exe` (Win) | `-sfx`, `-sfx=std`, `-sfx=mini`, `-sfx=gui`, `-sfx=inst` (`installer`) |
| Windows x64 | `.exe` | `-sfx=win64`, `-sfx=win64-mini`, `-sfx=win64-gui`, `-sfx=win64-inst` |
| Linux x86_64 | `.sfx` | `-sfx=linux`, `-sfx=linux-mini`, `-sfx=linux-gui`, `-sfx=linux-inst` |
| Linux ARM64 | `.sfx` | `-sfx=arm64`, `-sfx=arm64-mini`, `-sfx=arm64-gui`, `-sfx=arm64-inst` |
| Linux RISC-V 64 *(build with `make riscv64`)* | `.sfx` | `-sfx=riscv64`, `-sfx=riscv64-mini`, `-sfx=riscv64-gui`, `-sfx=riscv64-inst` |
| Custom file | Explicit path | `-sfx=/path/to/custom.sfx` |

> **Legacy 0.67 note:** Attached `-sfx<MODULE>` (without `=`) is rejected as an invalid solid `-s` specification. Rewrite it as `-sfx=<MODULE>` or `-sfx=/path/to/stub`. Likewise, legacy `-sc<CHARSETS>` flags are not SFX options.

You can also prepend any stub manually:

```bash
# Linux
cat build/linux/arc.sfx my_archive.arc > my_pkg.run && chmod +x my_pkg.run

# Windows
copy /b arc-gui.sfx.exe + my_archive.arc setup.exe
```

---

## 3. Runtime Switches Supported by SFX Executables

Running an SFX executable with no arguments defaults to `-x` (extract with paths — or opens the dialog in `gui`, or extracts to temp & runs setup in `inst`). All variants accept standard FreeArc-c extraction switches (syntax); **`arc-mini.sfx` omits decryption, checksum verification, external compressors and `--external-srep`** — those flags are accepted but cannot be honoured there:

```text
Usage: <sfx_binary> [options] [filenames...]
  -l / -v / -lt / -lb      list / verbose / technical / bare archive listing
  -x / -e                  extract with / without pathnames (default: -x)
  -t / -p / -so            test integrity / extract to stdout (bare -p only; use -so unambiguously)
  -dp{Path} / -d{Path}     set destination directory
  -w{Path}                 set temporary working directory
  -p{Pass} / -p {Pass}     archive password (space form requires Pass not starting with '-')
  -hp{Pass} / -kf{File}    header password / keyfile (--keyfile=, -okf, --oldkeyfile=)
  -y / -n                  overwrite All / skip All existing files
  -s / -s0 / -s1 / -s2 / -q  verbosity / silent (suppress interactive GUI & stdout)
  -mt{N} / -ld{Size}       thread count / max decompression memory
  -x{Pat} / -i{Pat}        exclude / include pattern (@listfile supported)
  --logfile={File}         write extraction log to file
  --verify-checksum        verify .sha256 / .md5 sidecar (standard/gui/inst)
  --verify-sha256 / --verify-md5   require specific sidecar algorithm
  --external-srep          force external SREP binary (standard/gui/inst)
  -cfg{File} / --no-config use or disable arc.ini configuration
```

Additional switches specific to **`arc-inst.sfx` / `arc-inst.sfx.exe`**:

- `--run={Cmd}`: override post-extraction command line at launch.
- `--temp` / `--keep-temp`: force extraction in a temporary folder / preserve temporary folder after execution.
- `-- [args...]`: forward all remaining arguments directly to the extracted installer command.

---

## 4. Installer SFX Metadata Directives (`-z`)

For `arc-inst.sfx` / `arc-inst.sfx.exe`, embed configuration directives in the archive comment via `-z<file>` (`src/SfxInstaller.h`):

```ini
;!@FreeArc-Installer@!
Title=My Application Setup 1.0
RunWin=setup.exe /S
RunUnix=./install.sh --accept-license
Temp=1
KeepTemp=0
Silent=1
```

Available keys (case-insensitive):

| Key | Values | Default | Behavior |
|---|---|---|---|
| `Title` | text | empty | Banner title displayed on CLI start (`Silent=0`) |
| `Run` | command | auto-detect | Generic fallback command executed inside the extracted directory |
| `RunWin` / `RunWindows` | command | `Run` | Windows-only command override (supports `.exe`, `.bat`, `.cmd`) |
| `RunLinux` / `RunUnix` | command | `Run` | POSIX/Linux override (automatically sets `+x` / runs via `sh` if needed) |
| `Temp` | `0` \| `1` | `1` | Extract into a unique temporary directory (`0` extracts to `-dp`/`.`) |
| `KeepTemp` | `0` \| `1` | `0` | Keep temporary directory after the child process exits |
| `Silent` | `0` \| `1` \| `2` | `0` | Default verbosity level during payload extraction |

If no `Run*` directive or `--run=` flag is given, `arc-inst.sfx` automatically looks in the extracted directory for `setup.exe`, `install.exe`, `install.bat`, `install.cmd` on Windows, or `install.sh`, `setup.sh`, `setup`, `install` on Linux. Any non-zero exit code from the launched installer is returned to the caller, and temporary files are still removed unless `--keep-temp` / `KeepTemp=1` is active. Note that `;!@FreeArc-Installer@!` is a human-readable marker only and is not required by the parser (`;` and `#` lines are ignored).

---

## 5. Bundling & Embedding 64-Bit CLS Plugins in SFX

Archives compressed with external CLS codecs (`-mzstd`, `-mlz4`, `-mdds`, `-mbalrogg`, etc.) work with any SFX variant (including `arc-mini.sfx`) in two ways:

1. **Side-by-side distribution:** place the matching 64-bit `cls-<name>.so` (Linux) or `cls-<name>.dll` (Windows x64) next to the SFX executable.
2. **True single-file embedding (`--embed-cls` / `-ec`):** bundle the required CLS plugins directly inside the SFX executable:

```bash
# Auto-detect CLS plugins used in data blocks (including cross-platform win64 / arm64)
arc a -sfx=mini --embed-cls -mzstd bundle.sfx payload/
arc a -sfx=win64-gui -ec -msrep+zstd:15 Setup app_files/

# Convert an existing .arc file into a self-contained SFX
arc s -sfx=mini --embed-cls existing.arc standalone.sfx

# Also embed extra satellite files needed by plugins (e.g. xtool .ini or oo2core DLL)
arc a -sfx=win64 --embed-cls=xtool.ini,oo2core_8_win64.dll -mxtool:mpreflate+lzma pkg game/
```

How `--embed-cls` works:
* **Target-aware resolution:** automatically detects the target stub architecture (PE `win64`, ELF `linux` / `arm64` / `riscv64`) and embeds that platform's `cls-<name>.dll`/`.so` — e.g. generating a standalone Windows `Setup.exe` with `cls-zstd.dll` directly from Linux.
* **Compact `ACLS` container:** packs all plugins + optional satellites as a solid `bcj+lzma:max` (x64/win64) or `lzma:max` (arm64/riscv64) payload right before the `.arc` stream (`SFXSize`), leaving the `.arc` structure 100% intact for external `arc l`/`t`/`unarc`.
* **Runtime priority & safety:**
  * Lazily extracted only on `x` / `e` / `t` / `p` (never on `-l` / `-v` / `-lt` listing).
  * Unpacked with dual CRC-32 checks and flat basename sanitization into an isolated private temporary directory (`0700` on POSIX).
  * Embedded plugins take **strict priority** over any external `cls-*` sitting in the current or executable directory.
  * Automatically unloaded (`FreeLibrary` / `dlclose`) and wiped upon exit, completion, or error.

See [`CLS_64BITS.md`](CLS_64BITS.md) for the complete plugin reference.

