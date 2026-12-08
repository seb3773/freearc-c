# Decoder benchmark & bit-exact harness

> Looking for the **Windows / Linux portable benchmark kits** (`win_bench_10gb`, `linux_bench.py`, custom corpora, `unarc.dll` / `libunarc.so` testing)? See **[BENCHMARK_HOWTO.md](BENCHMARK_HOWTO.md)**.

Every optimization of the decoder must (1) keep extraction bit-exact and
(2) show a real, reproducible speed-up. This directory provides both checks.

## Setup (once)

```sh
make                       # build ./build/linux/{arc,unarc}
bench/make_corpus.sh       # ~52 MB deterministic mixed corpus -> bench/work/corpus
bench/make_archives.sh     # one archive per method/profile   -> bench/work/archives
```

The corpus mixes real legacy data (game scripts/DLLs extracted from
`tests_files/samples_legacy/data2.arc`), C/C++ and Python source text, x86
executables, random data, a 16-bit stereo WAV and a 24-bit BMP.
Archives cover `-m1..-m5`, `-mx`, `-m4x`, `-m5x`, lzma (several lc/lp/pb and
match-finder variants), tor (levels 1/3/5/7), ppmd, grzip, tta, the
`-bcj/-delta/-dict/-lzp/-rep/-mm` filters, `-m0`, AES and `4x4:` multithreaded
variants. Archives are created by this repo's encoder, which is bit-exact
with legacy FreeArc 0.67 (`tests/test_bitexact.sh --verify`).

## Bit-exact verification

```sh
python3 bench/bench.py verify build/linux/unarc
```

Extracts every archive in `bench/work/archives`, every `tests/reference/*.arc`
and the legacy `tests_files/samples_legacy/*.arc` (golden SHA-256 in
`golden_legacy.sha256`), and compares SHA-256 of every extracted file with the
originals. Exit code != 0 on any mismatch or extraction error.

## A/B timing

```sh
cp build/linux/unarc bench/bin/unarc.base     # keep a reference binary
# ... change code, rebuild ...
python3 bench/bench.py run bench/bin/unarc.base build/linux/unarc -n 5 [-f ppmd,lzma]
```

Runs are interleaved (ABBA order) and extraction goes to tmpfs (`/dev/shm`) to
minimize disk noise. Each candidate run is also verified bit-exact. Verdict per
archive: `GAIN` only when the gain on the minimum exceeds both 1% and the
baseline's run-to-run spread (median - min), and the median also improves;
anything else is reported as `noise` (or `LOSS`).

## PGO (optional)

`bench/pgo_build.sh` produces `build/linux/unarc.pgo` (profile-guided build).

## Encoder benchmark & A/B harness

For testing and benchmarking encoder changes:

```sh
# 1. Whole-archive bit-exact verification & benchmarks
bench/enc_bench.py refs build/linux/arc       # store reference hashes
bench/enc_bench.py verify build/linux/arc     # verify candidate bit-exactness

# 2. In-process A/B benchmark (eliminates CPU frequency & machine noise)
bench/ab_build.sh src /tmp/base.so            # build baseline shared library
bench/ab_build.sh src /tmp/cand.so            # build candidate shared library
g++ -O3 bench/abbench.cpp -o bench/abbench -ldl
bench/abbench /tmp/base.so /tmp/cand.so "tor:6" 8 bench/work/corpus/text/sources.txt
```

## Encoder differential fuzzing and cold-start A/B

```sh
g++ -O2 bench/abfuzz.cpp  -o bench/abfuzz  -ldl
g++ -O2 bench/abfirst.cpp -o bench/abfirst -ldl
# byte-identical output on thousands of generated inputs (tiny/odd sizes, many data shapes)
bench/abfuzz  /tmp/base.so /tmp/cand.so 3000 exe lzp "lzp:80m:105:d1m:s32:h22:92%" "dict:64m:0%"
# timing of the first call in a fresh process (cold globals, as in a real arc run)
bench/abfirst /tmp/base.so /tmp/cand.so "dict:p:64m:80%" 30 bench/work/corpus/text/*.txt
```

Note: shared-library builds (`ab_build.sh`, `-fPIC`) can distort codecs that use many global
variables in hot loops (DICT). Confirm such results with the production objects:
`bench/kbench_build.sh` on two built trees, run alternately in fresh processes.
The `f_*` cases of `enc_bench.py` time the preprocessors alone (no back-end compressor).

## Windows 10 GB Full Matrix (`win_bench_10gb.ps1` / `win_bench_10gb.bat`)

Runs the full 10 GB Matt Mahoney corpus matrix (`-m1..-m9`, `-mex1..-mex9`) across
**FreeArc 0.67 legacy**, **FreeArc-c Bit-Exact**, and **FreeArc-c `-nobitexact`**,
verifying each archive by full extraction with both `unarc.exe` (0.67) and modern
`unarc.exe`, and optionally head-to-head via `unarc.dll` (`FreeArcExtract` drop-in
mode: 32-bit FreeArc 0.67 DLL via `unarc_dll_bench32.exe` vs 64-bit FreeArc-c DLL
via `unarc_dll_bench.exe`, compiled from `bench/unarc_dll_bench.c`), cleaning
extracted trees and archives after every step to avoid filling disk.

- **Build portable kit**: run `make win-bench-kit` (executes `bench/make_win_bench_kit.sh`, assembling `bench_portable/` with `modern\arc.exe`, `unarc.exe`, `unarc.dll`, `unarc_dll_bench.exe`, `legacy\unarc_dll_bench32.exe` + FreeArc 0.67 binaries from `research_bin\FreeArc\` if present, `win_bench_10gb.{bat,ps1}`, and `LISEZMOI.txt`).
- **Auto / USB portable kit**: place `mm_10gb\` (or `10gb\` or `10gb.zpaq`), optional
  `modern\` (`arc.exe`, `unarc.exe`, `unarc.dll`, `unarc_dll_bench.exe`), and `legacy\` (`Arc.exe`, `unarc.exe`, `unarc.dll`, `unarc_dll_bench32.exe`, `arc.ini`,
  `arc.groups`) next to `win_bench_10gb.ps1`, or let the script download `10gb.zpaq` +
  `zpaq715.zip` automatically.
- **Run (double-click or elevated cmd)**: `bench\win_bench_10gb.bat` (launches an interactive setup wizard for paths/options when run with no arguments, or accepts CLI flags such as `-WorkDir C:\arc_bench -Preset Quick -TestDll Both -CorpusDir D:\MySet -CorpusName MySet -Resume -ReuseLegacy -ExcludeDefender`, plus `-NonInteractive` for unattended defaults).
- **Outputs**: incremental `reports\bench_results_<MachineId>[_<CorpusTag>].json` (per-machine and per-corpus checkpoint + hardware/binary SHA-256/block telemetry, backward-compatible with `bench_results.json`)
  and `reports\bench_report_<MachineId>[_<CorpusTag>].md` (including Section 3 `unarc.dll` comparison when `-TestDll` is enabled).

## Linux Benchmark Kit (`linux_bench.py` / `make linux-bench-kit`)

Portable native Linux counterpart to `win_bench_10gb.ps1`:

- **Build portable kit**: run `make linux-bench-kit` (executes `bench/make_linux_bench_kit.sh`, assembling `bench_portable_linux/` with `modern/{arc,unarc,libunarc.so,unarc_lib_bench}`, optional `legacy/` Wine binaries if `research_bin/FreeArc/` exists, `linux_bench.py`, and `run_bench.sh`).
- **Run**: `./bench_portable_linux/run_bench.sh` (interactive wizard) or `python3 bench/linux_bench.py --corpus-dir <path> --corpus-name <tag> --preset Quick --test-lib FreeArcExtract [--with-wine-legacy]`.
- **Measures**: wall time, user/sys CPU, average cores, peak RSS (`wait4`/`/proc`), file/byte verification across `unarc` CLI and `libunarc.so` (`FreeArcExtract` / `unarc_run`), incremental JSON + Markdown reports.
