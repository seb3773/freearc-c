# FreeArc-c Benchmark How-To

Practical guide for building and running the **Windows** and **Linux** portable benchmark kits, benchmarking **custom corpora**, and comparing **`unarc.dll` / `libunarc.so`** drop-in extraction performance against legacy FreeArc 0.67.

---

## 1. Quick Overview of the Kits

| Platform | Entry Point | Build Target | Output Folder | Legacy Support |
|---|---|---|---|---|
| **Windows** | `win_bench_10gb.bat` / `win_bench_10gb.ps1` | `make win-bench-kit` | `bench_portable/` | Native FreeArc 0.67 (`Arc.exe`, `unarc.exe`, 32-bit `unarc.dll`) |
| **Linux** | `run_bench.sh` / `linux_bench.py` | `make linux-bench-kit` | `bench_portable_linux/` | Optional via system `wine` (`--with-wine-legacy`) |

Both kits:
- Run interactively with a guided setup wizard when launched **without arguments**, or unattended via CLI flags.
- Support **Matt Mahoney's 10 GB corpus** (`10gb.zpaq`, auto-detected locally or downloaded automatically) **or any custom dataset directory**.
- Isolate reports and logs per corpus tag (`bench_results_<MachineID>[_<CorpusTag>].json`, `bench_report_<MachineID>[_<CorpusTag>].md`).
- Measure wall-clock time, user/kernel CPU seconds, average active cores, peak RSS RAM, compressed archive size/ratio, and verify every extracted tree (exact file count and byte count) after each step, deleting extracted trees and `.arc` files immediately afterward to save disk space.

---

## 2. Building the Portable Kits

From the repository root (on Linux):

```sh
# Windows portable USB/SSD kit -> ./bench_portable/
make win-bench-kit

# Linux portable kit -> ./bench_portable_linux/
make linux-bench-kit
```

> Note: Including legacy FreeArc 0.67 binaries in `legacy/` requires `research_bin/FreeArc/` to be present locally at build time; otherwise only the modern `FreeArc-c` binaries are packaged.

---

## 3. Windows Benchmark (`win_bench_10gb.bat` / `win_bench_10gb.ps1`)

### Interactive Setup
1. Copy `bench_portable/` to a USB drive or local folder.
2. Double-click `win_bench_10gb.bat` (requests Administrator elevation for `High` process priority and optional Windows Defender exclusion).
3. Follow prompts **1..12**:
   - **Step 1**: Choose a short local SSD path such as `C:\arc_bench` for temp/extract/reports (do not run heavy I/O on a USB flash drive; legacy 32-bit tools also hit the 260-char `MAX_PATH` limit if paths are deep).
   - **Step 2**: Press `Enter` to use Matt Mahoney 10 GB (`mm_10gb\`, `10gb\`, `corpus\`, or auto-download `10gb.zpaq` ~3.45 GiB), or select/paste any custom folder (and choose its report tag).
   - **Steps 3–4**: Auto-detects `modern\` and `legacy\` next to the script.
   - **Steps 5–11**: Select preset (`Full`, `Core`, `Quick`, or `Custom` for arbitrary single/multi-flag command lines such as `-m5 -dsgerpn` or `-msrep+lzma`), execution order (`ByProfile` or `ByEngine`), `-mtN` threads, checkpoint mode if resuming, Defender exclusion, and cleanup options.
   - **Step 12 (`unarc.dll` benchmark)**: Choose whether to also benchmark DLL extraction alongside `unarc.exe`:
     - `[1]` No (`unarc.exe` only)
     - `[2]` Legacy 0.67 `unarc.dll` (32-bit via `unarc_dll_bench32.exe`)
     - `[3]` Modern FreeArc-c `unarc.dll` (`FreeArcExtract` drop-in API via `unarc_dll_bench.exe`)
     - `[4]` Both (`Legacy 0.67` -> `Modern FreeArc-c`)

### CLI Examples (Windows PowerShell)

```powershell
# Quick core matrix comparing unarc.exe + Legacy 0.67 DLL vs Modern DLL
.\win_bench_10gb.ps1 -WorkDir C:\arc_bench -Preset Quick -TestDll Both -ExcludeDefender

# Reuse frozen FreeArc 0.67 legacy results from checkpoint and retest modern + DLLs only
.\win_bench_10gb.ps1 -WorkDir C:\arc_bench -Preset Core -ReuseLegacy -TestDll Both -ExcludeDefender

# Benchmark a custom folder with isolated reports & logs
.\win_bench_10gb.ps1 -WorkDir C:\arc_bench -CorpusDir D:\MyDataset -CorpusName MyDataset -Preset Core -TestDll Both

# Single custom CLI test comparing legacy vs bitexact (writes isolated *_custom.{json,md})
.\win_bench_10gb.ps1 -WorkDir C:\arc_bench -CorpusDir D:\MyDataset -CorpusName MyDataset -CustomArgs "-m5 -dsgerpn" -Engines legacy,bitexact
```

---

## 4. Linux Benchmark (`run_bench.sh` / `linux_bench.py`)

### Prerequisites
- `python3` (standard library only; no third-party Python packages required).
- `zpaq` (`sudo apt install zpaq`) if you want automatic extraction of Matt Mahoney's downloaded `10gb.zpaq` (not needed when providing a local extracted folder or custom `--corpus-dir`).
- Optional: `wine` if you want to run `--with-wine-legacy` against FreeArc 0.67 Windows binaries in an isolated `<WorkDir>/wineprefix`.

### Interactive Setup

```sh
./bench_portable_linux/run_bench.sh
```

The wizard prompts for working directory, corpus (10 GB or custom folder + tag), modern binary directory, optional `libunarc.so` extraction mode (`FreeArcExtract` legacy ABI and/or `unarc_run` modern API), optional Wine legacy comparison (only offered if `wine` and `legacy/` are present), preset, thread limit, and checkpoint resume mode.

### CLI Examples (Linux)

```sh
# Custom corpus with Quick preset and libunarc.so FreeArcExtract + modern API tests
./bench_portable_linux/run_bench.sh \
  --work-dir /tmp/arc_bench \
  --corpus-dir /path/to/my_corpus \
  --corpus-name MyCorpus \
  --preset Quick \
  --test-lib Both \
  --non-interactive

# Resume an interrupted Core run on Matt Mahoney 10 GB
./bench_portable_linux/run_bench.sh \
  --work-dir ~/arc_bench_10gb \
  --preset Core \
  --test-lib FreeArcExtract \
  --resume \
  --non-interactive

# Optional Wine legacy 0.67 comparison on a custom corpus
./bench_portable_linux/run_bench.sh \
  --work-dir /tmp/arc_bench_wine \
  --corpus-dir /path/to/my_corpus \
  --corpus-name WineTest \
  --profiles m1,m3,m5 \
  --engines legacy,bitexact,nobitexact \
  --with-wine-legacy \
  --test-lib FreeArcExtract \
# Single custom CLI benchmark (writes isolated *_custom.{json,md} reports)
./bench_portable_linux/run_bench.sh \
  --work-dir /tmp/arc_bench \
  --corpus-dir /path/to/my_corpus \
  --corpus-name MyCorpus \
  --custom-args "-msrep:m3f+lzma:16m" \
  --engines bitexact,nobitexact \
  --non-interactive
```

> **Note on Wine timings**: Running FreeArc 0.67 via Wine creates an isolated `WINEPREFIX` under `<WorkDir>/wineprefix`, which avoids host configuration. However, heavy small-file extraction under Wine incurs POSIX-to-Win32 syscall overhead, so treat Wine legacy timings as indicative rather than native bare-metal baselines.

---

## 5. Custom Corpora & Checkpoint Isolation

To test multiple datasets without mixing results or overwriting Matt Mahoney 10 GB checkpoints:
- Pass **`-CorpusDir <path> -CorpusName <tag>`** (Windows) or **`--corpus-dir <path> --corpus-name <tag>`** (Linux), or place a custom folder in `corpus/` next to the script in interactive mode.
- Default **10 GB** runs write:
  - `<WorkDir>/reports/bench_results_<MachineID>.json`
- Runs using `-CustomArgs` / `-Preset Custom` (or `--custom-args` / `--preset Custom`) append `_custom` (`bench_results_<MachineID>[_<CorpusTag>]_custom.json` / `.md`) so quick custom experiments never overwrite your main matrix reports.
  - `<WorkDir>/reports/bench_report_<MachineID>.md`
  - `<WorkDir>/logs/`
- **Tagged custom** runs write:
  - `<WorkDir>/reports/bench_results_<MachineID>_<CorpusTag>.json`
  - `<WorkDir>/reports/bench_report_<MachineID>_<CorpusTag>.md`
  - `<WorkDir>/logs/<CorpusTag>/`

---

## 6. Standalone Library / DLL Host Tools

You can also invoke the minimal C wrappers directly for ad-hoc extraction checks:

- **Windows (`bench/unarc_dll_bench.c`)**:
  ```powershell
  .\modern\unarc_dll_bench.exe --dll .\modern\unarc.dll --api legacy x -o+ -dpD:\out -- D:\archive.arc
  .\legacy\unarc_dll_bench32.exe --dll .\legacy\unarc.dll --api legacy x -o+ -dpD:\out -- D:\archive.arc
  ```
  > Note on `unarc_dll_bench32.exe`: it is linked with `-Wl,--large-address-aware` (matching `unarc.exe 0.67`'s 4 GiB 32-bit address space on Win64). Without LAA (2 GiB limit, as in stock 32-bit installers), legacy `unarc.dll` 0.67 handles Bit-Exact `-m1..-m8` and `-nobitexact -m1..-m6`, but can fail on `-nobitexact -m7..-m9` (`rep:512m..2040m` + multi-worker `4x4`) and un-clamped 64-bit Bit-Exact `-m9`, whereas modern 64-bit `unarc.dll` has no 32-bit VA ceiling.
- **Linux (`bench/unarc_lib_bench.c`)**:
  ```sh
  ./modern/unarc_lib_bench --lib ./modern/libunarc.so --api legacy x -o+ -dp/tmp/out -- /tmp/archive.arc
  ./modern/unarc_lib_bench --lib ./modern/libunarc.so --api modern x -o+ -dp/tmp/out -- /tmp/archive.arc
  ```

---

## 7. Internal Developer Micro-Benchmarks

For quick iterative codec/decoder A/B checks (`ABBA` interleaved timing in `/dev/shm` and SHA-256 bit-exact verification), see [bench/README.md](README.md).

