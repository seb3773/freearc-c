# FreeArc-c Self-Extracting Executables (SFX) Guide

Every **FreeArc-c** SFX stub is compiled directly from the modern C/C++ decoder engine ([`src/unarc.cpp`](src/unarc.cpp) with `-DFREEARC_SFX`), supporting multi-threaded `4x4`, built-in `SREP`, CLS v0.10 dynamic plugins (`cls-*.so` / `cls-*.dll`), and cross-platform builds for **Linux x86_64**, **Windows x64**, **Linux ARM64**, and **Linux RISC-V 64**.

---

## 1. Available SFX Variants

Four variants are built per platform into `build/<platform>/`:

| Variant | Alias | Linux x64 / ARM64 / RV64 | Windows x64 | Included Capabilities |
|---|---|---|---|---|
| **Standard CLI** | `default` (`-sfx`) | `arc.sfx` (461 / 648 / 436 KiB) | `arc.sfx.exe` (772 KiB) | Full built-in codecs (`lzma`, `ppmd`, `grzip`, `tornado`, `tta`, `srep`, `rep`, `delta`, `dict`, `lzp`, `mm`, `bcj`, `4x4`), `AES`/`Serpent`/`Blowfish`/`Twofish`, external `arc.ini`, CLS v0.10, `--verify-checksum` |
| **Lightweight Mini** | `mini` | `arc-mini.sfx` (216 / 323 / 179 KiB) | `arc-mini.sfx.exe` (447 KiB) | Compact core decoders (`storing`, `lzma`, `bcj`, `rep`, `delta`, `srep`, `4x4`, CLS v0.10). Omits encryption, legacy extras (`ppmd`/`grzip`/`tornado`/`tta`/`mm`/`lzp`/`dict`), `External` CLI, and checksums for ~42–58% smaller footprint |
| **Minimalist GUI** | `gui` | `arc-gui.sfx` (489 / 648 / 456 KiB) | `arc-gui.sfx.exe` (788 KiB) | Zip-SFX style extraction dialog (destination input, `Browse...`, overwrite toggle, password & overwrite prompts, progress bar). **Win64**: native Win32 (`-mwindows`, zero external DLLs). **Linux**: runtime `dlopen("libX11.so.6")` with zero link deps (`zenity`/`kdialog` browse if present); automatically falls back to CLI console when `$DISPLAY` is unset or `-s`/`-l`/`-v`/`-lt`/`-t`/`-p` is given |
| **Installer** | `inst` | `arc-inst.sfx` (473 / 648 / 444 KiB) | `arc-inst.sfx.exe` (791 KiB) | Extracts payload into a unique temporary directory, runs the configured setup script/binary (`Run=` comment directive or auto-detected installer), forwards child exit status, and recursively wipes the temp directory |

---

## 2. Creating & Cross-Creating SFX Packages

Both `arc a -sfx[=ALIAS|PATH]` (direct creation) and `arc s` (converting an existing `.arc`) work on any host OS, including generating Windows `.exe` or ARM64/RISC-V ELF executables from Linux x86_64:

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
```

### Supported `-sfx=...` Aliases

| Platform prefix | Output extension | Valid aliases |
|---|---|---|
| Host OS default | `.sfx` (Unix) / `.exe` (Win) | `-sfx`, `-sfx=std`, `-sfx=mini`, `-sfx=gui`, `-sfx=inst` (`installer`) |
| Windows x64 | `.exe` | `-sfx=win64`, `-sfx=win64-mini`, `-sfx=win64-gui`, `-sfx=win64-inst` |
| Linux x86_64 | `.sfx` | `-sfx=linux`, `-sfx=linux-mini`, `-sfx=linux-gui`, `-sfx=linux-inst` |
| Linux ARM64 | `.sfx` | `-sfx=arm64`, `-sfx=arm64-mini`, `-sfx=arm64-gui`, `-sfx=arm64-inst` |
| Linux RISC-V 64 | `.sfx` | `-sfx=riscv64`, `-sfx=riscv64-mini`, `-sfx=riscv64-gui`, `-sfx=riscv64-inst` |
| Custom file | Explicit path | `-sfx=/path/to/custom.sfx` |

You can also prepend any stub manually:

```bash
# Linux
cat build/linux/arc.sfx my_archive.arc > my_pkg.run && chmod +x my_pkg.run

# Windows
copy /b arc-gui.sfx.exe + my_archive.arc setup.exe
```

---

## 3. Runtime Switches Supported by SFX Executables

Running an SFX executable with no arguments defaults to `-x` (extract with paths — or opens the dialog in `gui`, or extracts to temp & runs setup in `inst`). All variants accept standard FreeArc-c extraction switches:

```text
Usage: <sfx_binary> [options] [filenames...]
  -l / -v / -lt            list / verbose / technical archive listing
  -x / -e                  extract with / without pathnames (default: -x)
  -t / -p / -so            test integrity / extract to stdout
  -dp{Path} / -d{Path}     set destination directory
  -w{Path}                 set temporary working directory
  -p{Pass}                 archive password
  -y / -n                  overwrite All / skip All existing files
  -s / -s1 / -s2           silent / suppress interactive GUI & stdout
  -mt{N} / -ld{Size}       thread count / max decompression memory
  -x{Pat} / -i{Pat}        exclude / include pattern (@listfile supported)
  --logfile={File}         write extraction log to file
  --verify-checksum        verify .sha256 / .md5 sidecar (standard/gui/inst)
  --verify-sha256 / -md5   require specific sidecar algorithm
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

If no `Run*` directive or `--run=` flag is given, `arc-inst.sfx` automatically looks in the extracted directory for `setup.exe`, `install.exe`, `install.bat`, `install.cmd` on Windows, or `install.sh`, `setup.sh`, `setup`, `install` on Linux. Any non-zero exit code from the launched installer is returned to the caller, and temporary files are still removed unless `--keep-temp` / `KeepTemp=1` is active.

---

## 5. Bundling 64-Bit CLS Plugins Alongside SFX

Archives compressed with external CLS codecs (`-mzstd`, `-mlz4`, `-mdds`, `-mbalrogg`, etc.) extract autonomously from any SFX variant (including `arc-mini.sfx`) as long as the matching 64-bit `cls-<name>.so` (Linux) or `cls-<name>.dll` (Windows x64) is placed beside the SFX executable. See [`CLS_64BITS.md`](CLS_64BITS.md) for the complete plugin reference.

