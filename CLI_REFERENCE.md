# FreeArc-c CLI Reference (`arc`, `unarc`, `arc.sfx`)

Complete command-line reference for **FreeArc-c** (`arc`, `unarc`, and `arc.sfx`), covering practical compression profiles, Bit-Exact vs `-nobitexact` behavior, all commands, compression methods, CLI switches, and option interactions/precedence.

See also: [README.md](README.md) (overview, benchmarks, `arc.ini`, C library API) · [FORMAT.md](FORMAT.md) (`.arc` binary container layout).

---

## Table of Contents

1. [Quick Decision Guide](#quick-decision-guide)
2. [Bit-Exact vs `-nobitexact` (Important!)](#bit-exact-vs--nobitexact-important)
3. [Command Syntax & Commands](#command-syntax--commands)
4. [Compression Methods (`-m`), Chains (`+`) & Group Routing (`/`)](#compression-methods--m-chains---group-routing-)
5. [All CLI Options by Category](#all-cli-options-by-category)
6. [Option Precedence, Combinations & Compatibility Matrix](#option-precedence-combinations--compatibility-matrix)

---

## Quick Decision Guide

> [!TIP]
> **Always pass `-m<level>` (or configure a default in `arc.ini`).**
> When `-m` and standalone filter flags (`-bcj`, `-rep`, etc.) are omitted and no `arc.ini` `[Default options]` rule sets `-m`, `arc` defaults to `storing` (uncompressed). Passing a standalone filter flag without `-m` defaults the base codec to `lzma:8m`.

| Goal / Use Case | Recommended Command | Why Choose It |
| :--- | :--- | :--- |
| **Fastest packaging (no compression)** | `arc a -m0 out.arc files/` | Uncompressed `storing` mode (`0`). Minimal CPU, I/O-bound speed. |
| **Fast everyday backup** | `arc a -nobitexact -m1 out.arc files/`<br>or `arc a -nobitexact -m3 out.arc files/` | `-m1`/`-m2` use Tornado + `rep`; `-m3` switches to fast parallel `4x4:lzma:96m` (`fast` / `normal`). |
| **Balanced speed & strong ratio** *(sweet spot)* | `arc a -nobitexact -m5 out.arc files/` | Strong general-purpose profile: `rep:192m`, `dict+lzp+4x4:b32mb:ppmd:8:96mb:r`, `4x4:lzma:96mb` (`normal:bt4:48:mc32`), `tta`, `mm+grzip`, smart sorting & MDL probing. |
| **High compression, good speed** | `arc a -nobitexact -m6 out.arc files/`<br>or `-m7` / `-m8` | High-ratio tier (`-m6`..`-m9`) with deeper `rep` windows (`384m`–`1024m`), `dict+ppmd:9..12`, code tuning, and MDL probes. |
| **Maximum compression ratio** | `arc a -nobitexact -mx out.arc files/` | Equivalent to `-nobitexact -m9` (`rep:2040m`, deep LZMA `max` + `mc128`, `ppmd:12`, MDL probes, SimHash + content sorting). |
| **Fast decompression priority** | `arc a -nobitexact -m4x out.arc files/`<br>or `-m6x` .. `-m9x` | `x` profiles emphasize fast unpacking (fewer pre-filters on non-x86 / text paths, tuned LZMA settings). |
| **Target low-RAM extraction machine** | `arc a -nobitexact -m5 -ld256m out.arc files/` | Clamps block dictionaries/memories at creation time so `unarc` needs `<= 256 MiB` to unpack. |
| **Legacy FreeArc 0.67 byte-for-byte parity** | `arc a -m5 out.arc files/` *(omit `-nobitexact`)* | Reproduces historical FreeArc `0.67` (`Arc.exe`) binary `DATA` & `DIR` output for reproducibility/verification. |
| **Encrypted private archive (hidden headers)** | `arc a -nobitexact -m5 -hp "Secret" priv.arc dir/` | Encrypts both directory headers and data blocks (`aes-256/ctr` by default; filename list stays hidden without password). |
| **Split into fixed-size volumes** | `arc a -nobitexact -m5 -v1g out.arc bigdir/` | Splits output across sequential volumes (`.arc.001`, `.arc.002`, ...; minimum volume size `10240` bytes). |
| **Standalone SFX self-extractor (`arc.sfx` / `.exe`)** | `arc a -nobitexact -m5 -sfx setup app/` | Embeds `arc.sfx` stub; produces `setup.sfx` on Linux (`./setup.sfx -d/target`) or `setup.exe` on Windows (`setup.exe -dC:\target`). |
| **Damage-resilient archive (`-rr`)** | `arc a -nobitexact -m5 -rr5% out.arc dir/` | Embeds a Reed–Solomon `RECOVERY_BLOCK` (100% compatible with legacy `unarc 0.6x`); repair later with `arc r out.arc` (writes `fixed.out.arc`; pass an explicit output path as the second positional argument — the source archive is never modified). |

---

## Bit-Exact vs `-nobitexact` (Important!)

Choosing whether to pass **`-nobitexact`** (alias: **`--max-ratio`**) is the single most important decision when creating archives with FreeArc-c:

* **Recommended for practical archiving — use `-nobitexact`:**
  * Archives created with `-nobitexact` are **100% `.arc` format-compatible** and decodable by **both** the modern `FreeArc-c` unpacker (`unarc` / 64-bit `unarc.dll`) and the legacy FreeArc `0.67` CLI unpacker (`unarc.exe`). *(Note: third-party 32-bit hosts loading the legacy 32-bit `unarc.dll 0.67` without `LARGEADDRESSAWARE` are capped at 2 GiB VA and can run out of address space on `-nobitexact -m7..-m9`, as well as un-clamped Bit-Exact `-m9`; use modern 64-bit `unarc.dll`, `unarc.exe`, or `-m5`/`-m6` for those hosts.)*
  * `-nobitexact` introduces **no proprietary codecs or format extensions** — it relies strictly on standard 0.67 algorithms (`rep`, `dict`, `lzp`, `delta`, `exe`, `mm`, `lzma`, `ppmd`, `tor`, `grzip`, `tta`, `4x4`).
  * Because it removes legacy 32-bit/0.67 encoder caps and heuristics, **`-nobitexact` consistently beats the equivalent Bit-Exact profiles** in real-world usage:
    * **Better compression ratios** across `-m5`..`-m9` / `-mx` (content-aware `file_sort_smart` + SimHash clustering, specialized `$code` / `$compressed_img` / `$dna` / `$tar` routing, PE/ELF binary verification, deeper `rep` windows, LZMA SDK 25 match finders & `mc`/`fb` tuning, and fast 4 MiB MDL probes that drop counterproductive filters or route incompressible blocks to Tornado).
    * **Full multi-core `4x4` scaling** even at `-m6`..`-m9` (whereas Bit-Exact `-m6`..`-m9` must stay single-stream continuous LZMA/PPMd to match legacy `0.67`, `-nobitexact` uses RAM-budgeted `4x4` parallelism unless `--solid` / `-s+` is forced).
    * **Faster decompression at high levels** (`-m6`..`-m9`), thanks to parallel `4x4` decoding and streamlined `$text` pipelines (`dict+ppmd` instead of heavy `$text` LZP chains on `-m6`..`-m9`).
* **When to keep default Bit-Exact mode (omit `-nobitexact`):**
  * Choose Bit-Exact only when you specifically need **byte-for-byte parity with legacy FreeArc `0.67` (`Arc.exe`)** — for example, deterministic regression testing, format verification, or side-by-side encoder comparisons against legacy `0.67`.
  * Legacy `.067` `arc.ini` scripts or defaults can cancel an inherited `-nobitexact` cleanly using **`-nobitexact-`** (`--nobitexact-`).

---

## Command Syntax & Commands

### Usage Syntax

```text
arc   <command> [options] archive[.arc] [filespecs | @listfile ...]
unarc <command> [options] archive[.arc] [filenames | @listfile ...]
arc.sfx         [options]               [filenames | @listfile ...]
```

* **A `<command>` is required for any operation:** running `arc` with no arguments prints the usage text (exit `0`); a first positional token that is not a command fails with `ERROR: unknown command '<arg>'` (exit `2`). Note that bare `-d...` is an extraction option in `unarc`, whereas `d` as first positional word in `arc` is the `delete` command.
* `.arc` is automatically appended to `archive` by `arc` write/manage commands unless the name already ends in `.arc`, `.sfx`, or `.run`, or `--noarcext` is passed. `unarc` (and `arc`'s delegated `l`/`lb`/`v`/`lt`/`t`/`e`/`x`/`p` commands) also auto-append `.arc` when the exact file does not exist and `--noarcext` is not passed. With `-sfx`, a basename without extension receives `.sfx` (Unix) or `.exe` (Windows); `.exe` names are kept as-is; an explicit `.arc` name is kept and produces an executable file named `.arc`.
* Use `--` to stop option parsing so filenames or archive names starting with `-` are treated as literal paths.
* Use `@listfile` among file arguments (or inside `-x@file` / `-i@file`) to read patterns/paths one per line.

### Commands Reference

| Command | Aliases | Handled By | Description |
| :--- | :--- | :--- | :--- |
| `a` | `add`, `create` | `arc` | Add files to an archive (`create` is currently an alias for `a`: creates archive if absent, appends/updates blocks if existing). |
| `c` | *(none)* | `arc` | Add or update archive comment on an existing archive (`arc c archive.arc -z <TEXT\|FILE>`; without `-z` the archive is repacked with its existing comment unchanged; positional text after the archive is ignored). |
| `cw` | *(none)* | `arc` | Write archive comment to a file (`arc cw archive.arc [OUTFILE]`) or to `stdout` when no output file is given. |
| `ch` | `modify` | `arc` | Modify an existing archive (options, comment, lock, recompress). Repackages **all** existing entries: positional filenames and `-x`/`-i` do not filter entries (use `arc d` first); `modify` is an alias of `ch` (no 0.67 `+/-/*` action syntax). |
| `k` | *(none)* | `arc` | Lock archive against further modifications. |
| `j` | *(none)* | `arc` | Join archives into a destination archive. |
| `u` | `update` | `arc` | Update files newer than those in the archive and add new files. |
| `f` | `freshen` | `arc` | Update existing archived files that are newer on disk; does **not** add new files. |
| `d` | `delete` | `arc` | Remove matching files/patterns from an existing archive. |
| `m` | `move` | `arc` | Archive files and empty directories, removing sources from disk once archiving succeeds. |
| `mf` | *(none)* | `arc` | Move files only to archive (keeps directories on disk). |
| `s` | *(none)* | `arc` | Convert an existing `.arc` archive into a standalone SFX executable (`arc s in.arc [out.sfx]`). |
| `r` | `repair` | `arc` | Repair a damaged archive (single, SFX, `-hp` encrypted, or multi-volume) using its Reed–Solomon recovery record, writing `fixed.<archive>` (or optional `[out.arc]`) without modifying the original. |
| `rr[spec]` | *(none)* | `arc` | Add or replace a Reed–Solomon recovery record on an existing archive without recompressing data blocks (the spec attaches to the command word, e.g., `arc rr5% archive.arc`; a separate argument is ignored). Remove with the `-rr-` option (e.g., `arc rr archive.arc -rr-`); `rr-` is not a command. |
| `l` | `list` | `unarc` *(delegated by `arc`)* | Compact listing of archive entries (names, sizes, packed info). |
| `lb` | *(none)* | `unarc` *(delegated by `arc`)* | Bare list of filenames (one per line, suitable for scripting). |
| `v` | `view` | `unarc` *(delegated by `arc`)* | Verbose listing including Unix mode bits/permissions, symlinks, compressed size, CRC32, block details. |
| `lt` | *(none)* | `unarc` *(delegated by `arc`)* | Technical listing: per-file table (full paths, sizes, CRC32, solid block index, method) and per-block table (exact pipeline, raw/packed sizes, ratio %, file count, encryption). |
| `t` | `test` | `unarc` *(delegated by `arc`)* | Decompress every entry in memory and verify CRC32 integrity without writing files. |
| `x` | `extract` | `unarc` *(delegated by `arc`)* | Extract files preserving their stored directory hierarchy. |
| `e` | *(none)* | `unarc` *(delegated by `arc`)* | Extract files flat into the destination path (stripping stored directory paths). |
| `p` | *(none)* | `unarc` *(delegated by `arc`)* | Decompress matching files directly to standard output (`stdout`). |

> [!NOTE]
> **`arc` -> `unarc` Delegation:** Running `arc l`, `arc lb`, `arc v`, `arc lt`, `arc t`, `arc e`, `arc x`, `arc p`, or passing `-so` to `arc` directly `exec`s/`spawn`s the sibling `unarc` binary before expanding `arc` `[Default options]` (and `unarc` parses its own `[Default options]` from `arc.ini`). Legacy `-l`, `-v`, `-e`, `-x`, `-t`, `-p` option-style command flags are accepted by `arc.sfx` / `arc.sfx.exe` (autonomous SFX stubs, not `unarc`).

---

## Compression Methods (`-m`), Chains (`+`) & Group Routing (`/`)

### Built-in Auto Presets

Auto presets classify input files by extension and content (using built-in `arc.groups` rules or `--groups`, plus content heuristics) and route each class to a tuned solid pipeline:

* **Standard levels (`-m0` .. `-m9`, `-mx`):**
  * `-m0`: Store uncompressed (`storing`, alias `copy`).
  * `-m1` .. `-m9`: Progressive compression levels.
  * `-mx` (aliases: `-m max`, `-m ultra`, `-m x`): Alias for `-m9`.
* **Fast-decompression (`-m1x` .. `-m9x`, `-mx1` .. `-mx9`):**
  * Emphasize faster unpacking by reducing heavy preprocessors (e.g., `tta:m1`, lighter text/media paths).
  * Under **`-nobitexact`**: `-m1x`..`-m4x` match `-m1x`..`-m4x` with upgraded `-m3`/`-m4` LZMA settings (`-m4` uses `4x4:lzma` when `threads >= 3` and `--solid` is not active), `-m5x` maps to `-m5`, and `-m6x`..`-m9x` tune `$dna` to LZMA instead of PPMd on `-m6`/`-m7`.
* **Legacy 0.67 `4x4` / `rep` presets (`-mex1`..`-mex9` / `-m1ex`..`-m9ex` and `-m1d`..`-m9d`):**
  * Reproduce FreeArc `0.67`'s `ex#` (`4x4:i0:lzma` / `4x4:b7mb:ppmd`) and `d` (`rep+xb`) auto templates in Bit-Exact mode.
  * **Under `-nobitexact`:** when multithreading is active and `--solid` (`-s+`) is not forced, `-mex2`..`-mex9` and `-m3d`..`-m9d` upgrade to RAM-budgeted `4x4:lzma` / `4x4:tor` / `4x4:ppmd` pipelines (`-mex5+` also upgrades `$text` and `$compressed`, and `-mex4+` adds `$dna`).

#### How Standard Presets Differ (`Bit-Exact` vs `-nobitexact`)

| Level | Bit-Exact (0.67 Compatible Output) | `-nobitexact` (Recommended — Format-Compatible, Higher Speed/Ratio) |
| :--- | :--- | :--- |
| **`-m1` / `-m2`** | `rep:96m` + `4x4:tor:3:8mb` / `tor:4` (`-m1`), or `4x4:tor:5` / `tor:6` & `grzip:m4` on `$text` (`-m2`). | Same base codecs on `-m1`/`-m2`, combined with smart sorting & content routing. |
| **`-m3`** | `rep:96m+exe+delta+4x4:lzma:96mb:fast:32:mc4` (`grzip:m2` on `$text`). | Keeps `lzma:fast:32:mc4`, using RAM-budgeted `4x4:lzma` multi-dict (`96m`/`64m`/`32m`) when `threads >= 2` and `--solid` is off, plus smart sorting. |
| **`-m4`** | `rep:96m+exe+delta+4x4:lzma:96mb:normal:16:mc8` (when `threads >= 3`), `grzip:m1` on `$text`, `4x4:tor:c3` on `$compressed`. | Upgrades `lzma` to `normal:32:mc16` (`mc`/`fb` overridable), `4x4` RAM-budgeted multi-dict LZMA (`96m`/`64m`/`32m` when `threads >= 3` and `--solid` is off), plus `$dna` `rep:96m:l128:s64+lzma:...:lc3:lp0:pb0`. |
| **`-m5`** | `rep:96m+exe+delta+4x4:lzma:96mb:normal:32:mc32` (`threads >= 3`); `$text`: `dict+lzp+4x4:b7mb:ppmd:8:96m`. | `rep:192m`; `$text`: `rep:192m+dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+4x4:b32mb:ppmd:8:96mb:r`; `$code`: `lzma:...:lc4:lp0:pb0`; `$precomp`/`$bmp`/`$dna`; RAM-budgeted `4x4:lzma` (`normal:bt4`, default `fb48:mc32`, dicts `96m`/`64m`/`32m`); MDL 4 MiB probing + SimHash LSH. |
| **`-m6` .. `-m9` (`-mx`)** | **Continuous single-stream only** (no `4x4`): `rep:256m..2040m` + `lzma:32m..254m:max`; `$text`: `dict+lzp+ppmd:16:384m`. | Scales across `rep` (`384m`–`2040m`), multi-core RAM-budgeted `4x4:lzma` (`64m`–`128m` dicts; `normal:bt4` on `6..7`, `max` on `8..9`, or continuous `192m`/`254m` if `1` thread or `--solid`), `$text` `dict+4x4:b32m:ppmd:9..12:256m..384m`, `$code`, `$tar`, `$compressed_img`, `$precomp`, `$dna`, MDL probes, SimHash LSH. |

### Raw Codecs, Preprocessors & Family Aliases

Any codec or filter can be passed directly with `-m`, chained with `+`, and appended with `:param` overrides (preserving `:tail` parameters on family aliases):

| Method / Alias | Expansion / Meaning |
| :--- | :--- |
| `0`, `storing`, `copy` | Uncompressed storage. |
| `1`, `2`, `3` | Raw codec shortcuts: `tor:4` (`1`), `tor:6` (`2`), `lzma:96m:fast:32:mc4` (Bit-Exact `3`) or `lzma:96m:normal:32:mc16` (`-nobitexact` `3`). |
| `lzma` | Default `lzma:8m` (Bit-Exact), or `lzma:96m:max:<fb>:mc<mc>` under `-nobitexact` (default `fb=64`, `mc=256`). |
| `tor`, `tornado` | Fast LZ77 family (`tor:3` by default; `tor:1`..`tor:10` / custom dict/hash options supported). |
| `ppmd` | PPMd statistical compressor (`ppmd:8:1m` in Bit-Exact; `ppmd:16:256m` under `-nobitexact`). |
| `grzip` | Burrows-Wheeler Transform compressor (`grzip:m1..m4:...`). |
| `tta`, `wav`, `wavfast` | Lossless audio (`tta`, `wav` -> `tta`, `wavfast` -> `tta:m1`). |
| `bmp`, `bmpfast`, `bmpfastest` | Bitmap presets (`mm+grzip:m1:l2048:a`, `mm+grzip:m4:l:a`, `mm:d1+<1binary>:t0`). |
| `bcj`, `exe` | x86/x64 branch target preprocessor (`exe`). |
| `rep` | Long-range repetition filter (`rep:64m` bare; `1rep`..`9rep` scale from `96m:256:c256` up to `2040m`). |
| `srep` | Built-in huge-dictionary SREP `v1`–`v4` deduplication preprocessor (`-msrep:m0..m5[o\|f]`, `srep:mx[o\|f]`, `srep:f`, `-l`, `-c`, `-a`, `-b`, `-d*`, `-hash=md5`/`sha1`/`siphash`/`-hash-`). Standalone filter flags `-srep` / `-srep:OPTS` also available. |
| `delta` | Multi-byte differential filter. |
| `dict` | Text dictionary preprocessor. |
| `lzp` | Lempel-Ziv + Prediction filter. |
| `mm` | Multimedia channel-interleaved preprocessor (`mm`, `mm:d1`, `mm:3*8`, etc.). |
| `4x4:...` | Intra-stream parallel block wrapper (e.g. `4x4:t4:b64m:lzma:64m:normal`, `4x4:b7mb:ppmd:8:96m`, `4x4:i0:...`). |
| `xlzma`, `xtor`, `xppmd` | Explicit `4x4` wrappers: `4x4:lzma`, `4x4:tor`, `4x4:b7mb:ppmd` (`+ :tail`). |
| `elzma`, `etor`, `eppmd` | Multi-core aware wrappers (`4x4:...` if `threads >= 2`, single-stream otherwise). |
| `1binary`..`9binary`, `1b`..`9b`, `1xb`..`9xb` | Level `1..9` binary pipelines (`4x4`/`tor`/`lzma` matching `-m1`..`-m9`, optionally with `delta+` (`xb`) or `rep+delta+` (`b`)). |
| `1t`..`9t`, `1xt`..`9xt` | Level `1..9` text pipelines (`grzip`, `dict+lzp+ppmd`, or `dict+tor`/`dict+binary`). |
| `ex1binary`..`ex9binary`, `ex1b`..`ex9b`, `ex1t`..`ex9t` | Legacy `0.67` `ex#` (`4x4:i0:lzma` / `4x4:b7mb:ppmd`) component pipelines. |

### Chaining (`+`) and File-Type Group Routing (`/`)

* **Filter + Compressor Chain (`+`):**
  ```bash
  arc a -m rep:256m+exe+delta+lzma:64m:max out.arc app/
  ```
* **Standalone Filter Flags (`-bcj`, `-rep`, `-srep`, etc.):**
  Each flag prepends itself in order (`filters[i] + '+' + ... + base_method`):
  ```bash
  arc a -bcj -delta -m lzma:32m out.arc bin/   # expands to delta+exe+lzma:32m
  ```
  When used with an auto preset (`-m4`..`-m9`), extra filter flags wrap each group's pipeline in `-nobitexact` or Bit-Exact mode.
* **Slash Group Routing (`/`):**
  Route specific `$group` file classes to dedicated chains using `$group=method / ... / fallback`:
  ```bash
  arc a -m '$text=dict+ppmd:12:128m/$wav=tta/$compressed=storing/rep:128m+4x4:lzma' out.arc data/
  ```
  * Built-in `arc.groups` file classes (Bit-Exact): `$wav`, `$bmp`, `$obj`, `$text`, `$compressed`, `$exe`, `$iso`, `$precomp`.
  * Additional groups recognized under `-nobitexact`: `$code` (C/C++/Python/Rust/JS/Go/Shell/Makefiles/etc.), `$compressed_img` (JPEG/PNG/GIF/WebP/etc. at `-m6`..`-m9`), `$dna` (`fa`/`fasta`/`fastq`/`sam`/`vcf`/`gff`/`gtf`), `$tar` (in auto `-m6`..`-m9`), plus `.pdf`/`.swf` isolated as `$precomp`.
  * **Custom `arc.groups` / `--groups` precedence under `-nobitexact`**: Explicit `$group` routes (`-m$group=.../`, case-insensitive) and non-`$default` rules from an external `arc.groups` / `--groups=<FILE>` are tagged before `-nobitexact` content probing and preserved without small-group folding, while unmatched files still go through `-nobitexact` auto-detection. File syntax is **one token per line**: `$group` header on its own line, followed by one glob pattern per line (see [`arc.groups.example`](arc.groups.example)).

---

## All CLI Options by Category

> Many options accept attached (`-optVAL`), equals (`-opt=VAL`, `--opt=VAL`), or space-separated (`-opt VAL`, `--opt VAL`) forms. Details match the parser in [src/arc.cpp](src/arc.cpp) and [src/ArcCommand.h](src/ArcCommand.h).

### A. Compression Mode, Threading, Memory & LZMA Tuning

| Option & Syntax | Binary | Default | Description |
| :--- | :--- | :--- | :--- |
| `-nobitexact`, `-nobitexact+`, `--nobitexact`, `--max-ratio`, `-max-ratio` | `arc` | Off *(Bit-Exact)* | Enable modern format-compatible ratio & multi-core speed optimizations (output remains 100% compatible with legacy `unarc 0.67`). |
| `-nobitexact-`, `--nobitexact-` | `arc` | *(toggles off)* | Disable `-nobitexact` (useful to override `[Default options]` in `arc.ini`). |
| `-m<METHOD>`, `-m <METHOD>` | `arc` | `storing` *(or `lzma:8m` if filters set)* | Set preset (`-m0`..`-m9`, `-mx`/`-max`, `-m1x`..`-m9x`, `-mex1`..`-mex9`, `-m1d`..`-m9d`), raw codec/chain (`+`), or slash group rule (`/`). |
| `-ms`, `-ms-` | `arc` | Off | Store already-compressed files without recompression (`-ms`), or disable (`-ms-` / `--storecompressed-`). |
| `-md<SIZE>`, `--dictionary[=]<SIZE>` | `arc` | Preset-dependent | Override dictionary size (e.g. `-md64m`, `-mda`..`-mdp` = 64 KiB..2 GiB). Applied in Bit-Exact mode and in `-nobitexact` (both auto presets and explicit chains, clamped to `-ld`/`-lc`). |
| `-mc-ALGO`, `-mcd-` | `arc` | *(none)* | Disable (or `+ALGO`, `A/B` replace) a compression stage/filter. |
| `-dm<METHOD>` | `arc` | Auto | Set compression method for the archive directory block. |
| `-bcj`, `--bcj`, `-exe`, `--exe` | `arc` | Off | Prepend x86/x64 `exe` branch filter. |
| `-rep`, `--rep` | `arc` | Off | Prepend `rep:64m` repetition filter. |
| `-srep[:OPTS]`, `--srep[:OPTS]`, `--srep=OPTS` | `arc` | Off | Prepend built-in SREP deduplication filter (`srep` or `srep:OPTS`, e.g. `-srep:m3f:l512`). |
| `-delta`, `--delta` | `arc` | Off | Prepend `delta` differential filter. |
| `-dict`, `--dict` | `arc` | Off | Prepend `dict` text dictionary filter. |
| `-lzp`, `--lzp` | `arc` | Off | Prepend `lzp` filter. |
| `-mm`, `--mm` | `arc` | Off | Prepend `mm` multimedia channel filter. |
| `-tta`, `--tta` | `arc` | Off | Prepend `tta` lossless audio codec/filter (accepted by `arc`, omitted from `--help`). |
| `-mt<N>`, `-mt=<N>`, `--multithreaded[=]<N>` | `arc`, `unarc` | Auto *(hardware cores)* | Set compression/decompression worker thread count (`N > 0`). |
| `-ld<MEM>`, `-ld=<MEM>`, `--limitdecompmem[=]<MEM>` | `arc`, `unarc` | Unlimited | Units: `k`/`m`/`g`/`b` (bare number `<= 65536` means MiB). In `arc`: clamps dictionaries/filters to fit target extraction RAM. In `unarc`: refuses to unpack blocks exceeding `<MEM>`. |
| `-lc<MEM>`, `-lc=<MEM>`, `--limitcompmem[=]<MEM>` | `arc` *(parsed in `unarc`)* | Auto RAM budget | Limit maximum compression memory (`k`/`m`/`g`/`b`; bare `<= 65536` = MiB). Constrains `rep`, `lzma`, `ppmd`, and `4x4` worker count. |
| `-mc<N>`, `-mc <N>`, `-mc=<N>`, `--mc[=]<N>` | `arc` | Preset-dependent | Override LZMA match-finder search cycles (`1..10000` accepted; `16..1000` recommended). Applied in both Bit-Exact and `-nobitexact` modes (auto presets and explicit LZMA chains). |
| `-fb<N>`, `-fb <N>`, `-fb=<N>`, `--fb[=]<N>` | `arc` | Preset-dependent | Override LZMA fast-bytes / nice-match length (`32..273` advertised; accepts `0..INT_MAX`, `0` = preset default). Effective in `-nobitexact` auto presets (`-m4`..`-m9`) and the bare `lzma` alias; ignored in Bit-Exact mode and for explicit non-auto chains. |

### B. Solid Grouping, File Sorting & Type Detection

| Option & Syntax | Binary | Default | Description |
| :--- | :--- | :--- | :--- |
| `-s` | `arc` | On *(default)* | Solid compression (files grouped into continuous solid blocks per type). |
| `--solid`, `-solid`, `-s+` | `arc` | Off | Solid compression **plus continuous-stream lock** (`g_opt_solid_continuous = true`): disables `4x4` chunk splitting in `-nobitexact` auto LZMA/PPMd pipelines for strict continuous-stream solidarity. |
| `-s-`, `-s0`, `-s1f`, `-szip`, `-sarj` | `arc` | Off | Non-solid mode: 1 file per data block (allows fast random-access extraction at lower ratio). **Storing exception:** with `-m0`/`storing`, all files are packed into a single data block and `-s-`/`-s<SIZE>`/`-s<N>f` are ignored. |
| `-s7z`, `-scab` | `arc` | *(solid all)* | Equivalent to `-s` solid-all grouping per type group. |
| `-s<SIZE>[k\|m\|g\|t][b]` | `arc` | Unlimited | **Attached form only** (no space!): split solid blocks when uncompressed size reaches `<SIZE>` (e.g., `-s64m`, `-s512k`, `-s2g`). Passing `-s 64m` treats `64m` as the archive name (`64m.arc`). Ignored with `-m0`/`storing`. |
| `-s<N>f` *(or `-s<N>`)* | `arc` | Unlimited | **Attached form only**: split solid blocks every `<N>` files (e.g., `-s100f`). Ignored with `-m0`/`storing`. |
| `-se` | `arc` | Off | Split solid blocks whenever the file extension changes (takes no argument). |
| `-sl<SIZE>`, `-sl <SIZE>`, `--sizeless=<SIZE>`, `--sizeless <SIZE>` | `arc` | Unlimited | Select files strictly smaller than `<SIZE>`. |
| `-sm<SIZE>`, `-sm <SIZE>`, `--sizemore=<SIZE>`, `--sizemore <SIZE>` | `arc` | Unlimited | Select files strictly larger than `<SIZE>`. |
| `-k`, `--lock` | `arc` | Off | Lock archive against further modifications. |
| `-tk`, `--keeptime` | `arc` | Off | Preserve original archive timestamp on modify. |
| `--sync` | `arc` | Off | Synchronize archive with disk contents. |
| `--recompress` | `arc` | Off | Recompress existing archive blocks. |
| `-s[dir;]<combined>` | `arc` | *(none)* | Combined data block criteria processed sequentially, e.g., `-s100m1000fe` (split at `100 MiB`, `1000` files, or extension change). Optional `dir;` prefix is stripped. |
| `-ds-`, `--sort=-` | `arc` | Auto sort on | Disable file sorting before archiving (keep filesystem traversal order). |
| `-ds[+][SPEC]`, `-ds=<SPEC>`, `--sort[=][+]<SPEC>` | `arc` | `gerpn` *(Bit-Exact)* / `smart` (`-nobitexact`) | Set sort order keys (`g`=type group, `e`=extension, `r`=same-size file clustering across dirs, `p`=dir path, `n`=filename, `c`=size tier >=128 KiB ascending, `s`=file size ascending). Passing bare `-ds` / `-ds+` forces explicit `gerpn` even on fast/`-s-` modes. |
| `-ma[+\|-\|--\|0..9]`, `-ma=<VAL>`, `--autodetect=<VAL>` | `arc` | Auto (`-1`) | Content-based datatype detection level (attached/`=` only; a space-separated value becomes the archive name). `-ma0` or `-ma-`: extension-only detection (disable disk content sniffing). `-ma1..9`: explicit detection aggressiveness. `-ma`, `-ma+`, `-ma--`: auto-derive from `-m` level. |
| `--groups <FILE>`, `--groups=<FILE>` | `arc` | Built-in rules | Load a custom FreeArc `arc.groups` file for file-type classification. |
| `--groups-` | `arc` | *(uses built-in)* | Disable external `arc.groups` loading. |

### C. Paths, Traversal, Filters & Overwrite Control

| Option & Syntax | Binary | Default | Description |
| :--- | :--- | :--- | :--- |
| `-dp<DIR>`, `-dp <DIR>`, `-dp=<DIR>`, `--diskpath[=]<DIR>` | `arc`, `unarc` | Current dir | Base directory on disk (inputs in `arc`, extraction destination in `unarc`). Supports `{brace}`-wrapped paths. |
| `-d<DIR>`, `-d <DIR>` | `unarc`, `arc.sfx` | Current dir | Alias for `-dp<DIR>` when extracting (Note: `d` as first positional word in `arc` is the `delete` command!). |
| `-ap<PATH>` | `arc`, `unarc` | Empty | Prefix prepended to stored paths (`arc`) or used to filter matching entries under that prefix (`unarc`). **`unarc` accepts attached `-apPATH` only** (`-ap d` is parsed as empty prefix plus archive `d` and fails). The prefix is kept in extracted paths. |
| `-w<DIR>` (`arc`, `unarc`, `arc.sfx`); `-w DIR` / `--workdir[=]<DIR>` (`arc` only) | `arc`, `unarc`, `arc.sfx` | System temp | Set temporary working directory used during archiving/extraction. **`unarc` and `arc.sfx` accept attached `-wDIR` only** (`-w /tmp` fails and `--workdir` is ignored there). |
| `-r` / `-r-` | `arc` | `-r` (On) | Recurse into subdirectories (`-r`) or match top-level entries only (`-r-`). |
| `--dirs`, `-ed-` | `arc` | `--dirs` (On) | Store directory entries (including empty directories) in the archive. |
| `-ed`, `-ed+`, `--nodirs` | `arc` | Off | Omit directory entries (don't store empty dirs; non-empty parent dirs are still created implicitly on extract). |
| `-ep`, `-ep0` | `arc` | Off (`ep=0`) | Store file basenames only (strips all directory paths). |
| `-ep1` | `arc` | Off (`ep=0`) | Strip the first/topmost path component from stored paths (`ep=2` internally). |
| `-ep2`, `-ep3` | `arc` | Off | Expand to full path (leading root stripped safely). |
| `-x<PAT>`, `-x <PAT>` | `arc`, `unarc`, `arc.sfx` | *(none)* | Exclude matching files/wildcards (repeatable; `-x@listfile` loads patterns from file). |
| `-i<PAT>`, `-i <PAT>` | `arc`, `unarc`, `arc.sfx` | *(all)* | Include only matching files/wildcards (repeatable; `-i@listfile` loads patterns from file). |
| `@LIST` | `arc`, `unarc`, `arc.sfx` | *(none)* | Positional listfile: reads target file paths/patterns one per line. |
| `--noarcext` | `arc`, `unarc` | Off | Do not automatically append `.arc` to the archive filename. |
| `-o+`, `-y` | `unarc` *(also `-y` in `arc.sfx`; no-op in `arc`)* | Prompt | Always overwrite existing files without prompting. |
| `-o-`, `-n` | `unarc` *(also `-n` in `arc.sfx`; no-op in `arc`)* | Prompt | Never overwrite existing files (skip silently). |

### D. Encryption, Volumes, SFX & Comments

| Option & Syntax | Binary | Default | Description |
| :--- | :--- | :--- | :--- |
| `-p<PASS>`, `-p <PASS>` *(space form in `arc.sfx` only if the password does not start with `-`)* | `arc`, `unarc`, `arc.sfx` | *(none)* | Encrypt `DATA_BLOCK`s (`arc`) or supply password for decryption (`unarc`/`arc.sfx`). File directory remains readable when creating with `-p` alone. |
| `-hp<PASS>`, `-hp <PASS>` | `arc` | *(none)* | Encrypt **both headers/directory (`DIR_BLOCK`) and data blocks** (hides filenames and metadata without password). |
| `-kf<FILE>`, `-kf <FILE>`, `--keyfile=<FILE>` | `arc`, `unarc` | *(none)* | Encrypt or decrypt using a binary keyfile (combined with password if `-p`/`-hp` is also supplied). |
| `-op<PASS>`, `-op <PASS>`, `-okf<FILE>`, `--oldkeyfile=<FILE>` | `arc` | *(none)* | Supply the old password or keyfile when reading existing archives during update/modify/recompress. |
| `-ae <ALG>`, `-ae=<ALG>`, `-ae<ALG>` | `arc` | `aes` (`aes-256/ctr`) | Cipher algorithm when `-p` or `-hp` is active: legacy CTR/CFB (`aes` = `aes-256`, `aes-192`, `aes-128`, `blowfish`, `twofish`, `serpent` with PBKDF2-HMAC-SHA512) or modern authenticated AEAD (`aes-256-gcm` / `aes-gcm`, `aes-192-gcm`, `aes-128-gcm`, 64 KiB chunked STREAM AES-GCM with 16-byte tags and Argon2id v1.3 KDF defaulting to `m=64 MiB, t=3, p=1`). Optional KDF suffixes after `:` are supported (e.g. `-ae aes-256-gcm:m32m:t2`, `-ae aes-256-gcm:pbkdf2`, `-ae aes-256:argon2`). |
| `-v<SIZE>[,<REST>]`, `-v <SIZE>[,<REST>]` | `arc` | Single file | Split archive into `.001`, `.002`, ... volumes (`k`/`kb`/`m`/`mb`/`g`/`gb`/`b`; minimum `10240` bytes). Passing `-v<FIRST>,<REST>` sets a distinct size for volume 1 (e.g., `-v4200m,4480m` to reserve space for `setup.exe` on disc 1). Supersedes legacy `cls-diskspan` with native streaming extraction (`unarc`, `unarc.dll`, `libunarc.so`). |
| `-sfx[=STUB]` | `arc` | Off (`arc.sfx` / `arc.sfx.exe`) | Create standalone self-extracting executable (`.sfx`/`.run` on Unix, `.exe` on Windows). Optional `=STUB` path selects a custom SFX stub binary instead of searching default locations (`arc.sfx.exe` on Windows, `arc.sfx` on Unix). |
| `--embed-cls[=LIST]`, `-ec[=LIST]`, `--embed-cls-` | `arc` | Off | When creating (`a`) or converting (`s`) an SFX, compress and embed the target-platform CLS plugins used by the archive (`cls-<name>.dll`/`.so`) inside the SFX executable (`ACLS` container), making it 100% single-file standalone. Optional comma-separated `LIST` adds extra CLS plugins or satellite files (e.g. `xtool.ini`, `oo2core_8_win64.dll`). Negate with `--embed-cls-` / `-ec-`. |
| `-z <TEXT\|FILE>`, `-z<TEXT\|FILE>` | `arc` | *(none)* | Embed archive comment. If `<arg>` opens as a readable file on disk, its contents are used (trailing CR/LF trimmed); otherwise used as literal comment text. |
| `-rr[spec]`, `-rr-` | `arc` | Off *(bare `-rr` = `3%`)* | Embed an interleaved $\text{GF}(2^8)$ Reed–Solomon recovery record inside a standard `RECOVERY_BLOCK` before `FOOTER_BLOCK` (100% transparent to legacy `unarc 0.6x`). Spec forms: `<N>%` (e.g. `-rr5%`, `-rr0.5%`), `<N>[b\|k\|m\|g]` (byte budget), `<N>[s]` (sectors), `<amount>;<sector>` (custom sector size `512..64m`, e.g. `-rr5%;4k`), `<count>*<sector>` (`0*4k` = checks-only). `-rr-` disables/strips recovery records. Automatically preserved across `a`/`u`/`f`/`d`/`m` updates unless `-rr-` is passed. |

### E. Configuration, Logging, Output & Help

| Option & Syntax | Binary | Default | Description |
| :--- | :--- | :--- | :--- |
| `-cfg<FILE>`, `--config[=]<FILE>`, `--config <FILE>` | `arc`, `unarc`, `arc.sfx` | Auto-discovered `arc.ini` | Explicitly load an `arc.ini` config file (overrides `./arc.ini` / `/etc/arc.ini`). |
| `-cfg-`, `--no-config` | `arc`, `unarc`, `arc.sfx` | *(loads `arc.ini`)* | Disable reading any `arc.ini` configuration file. |
| `--print-config` | `arc`, `unarc` | Off | Print the built-in `[Compression methods]` reference table (plus any custom `[Compression methods]` aliases from `arc.ini` and the count of loaded `[External compressor:*]` sections), then exit. Does not print `[Default options]`. |
| `--external-srep` | `arc`, `unarc` | Off (built-in SREP) | Use `[External compressor:srep]` from `arc.ini` instead of the built-in SREP encoder/decoder during compression, extraction, and testing (without `arc.ini`, fails instead of falling back). |
| `--auto-cls`, `--auto-cls-` | `arc` | Off | Opt-in content-based routing via CLS v0.11 `CLS_PROBE` + `GetClsStreamMode()` across all 18 installed precompressor plugins (`cso`, `minecraftw`, `hatanaka`, `pco`, `ecm`, `pcap`, `dds`, `ktx2`, `mesh`, `wwise`, `wavpack`, `brunsli`, `ppa`, `paia`, `raw16`, `packpnm`, `precomp2`, `nest`). Prepends `<plugin>+` ahead of the backend method (including `4x4` or an explicit `-m<backend>` such as `-mlzma:max`) whenever enabled and backend != `storing`, logging only the routed groups (file count, full chain, library name, and stream mode). Omit `--auto-cls` or pass `--auto-cls-` / `--no-auto-cls` to skip probing. *(See also `arc.groups.example` for explicit extension-based routing.)* |
| `--copy-cls`, `--auto-cls-copy` | `arc` | Off | Opt-in: copy only the CLS plugin libraries actually used (works with both `--auto-cls` and manual `-m<plugin>+...`, plus `arc s`) into the output archive/SFX directory. Automatically skipped when `--embed-cls` is active, when source and destination are the same file, or when an identical copy already exists. Negate with `--copy-cls-` / `--no-copy-cls` / `--auto-cls-copy-`. |
| `--list-cls` | `arc` | — | Scan configured CLS search directories (`--cls-dir`, `<exe_dir>`, `-cfg=` directory, and Linux system dirs), print a table of all detected CLS plugins (`Name`, `Library`, `ID`, `Version`, `TS`, `Probe`, `Mode`, `Description`, `Path`), and exit without compressing. |
| `--cls-dir=<dir>` / `--cls-dir <dir>` | `arc`, `unarc` | *(none)* | Explicit search directory for CLS plugins (prioritized for `--list-cls`, `--cls-info`, `--auto-cls`, compression, and extraction). |
| `--cls-info <name>` / `--cls-info=<name>` | `arc` | — | Show full metadata and concise `CLS_HELP` usage/options text for a detected CLS plugin (accepts `lz4` or `cls-lz4`) and exit. |
| `--fpm=<name\|path>[:opts]`, `--fpm <name\|path>[:opts]` | `arc` (`unarc` accepts/ignores) | Off | Load an FPM ABI v1 extension plugin (repeatable; resolved from trusted dirs only: `--fpm-dir`, `<exe_dir>/fpm/`, `<exe_dir>/`; never CWD). |
| `--fpm-dir=<dir>`, `--fpm-dir <dir>` | `arc`, `unarc` | *(none)* | Explicit search directory for FPM plugins. |
| `--no-fpm`, `--fpm-` | `arc` (`unarc` accepts/ignores) | Off | Disable FPM plugins configured in trusted `arc.ini` / `[Default options]`. |
| `--list-fpm` | `arc` | — | Scan trusted FPM directories only (`--fpm-dir`, `<exe_dir>/fpm/`, `<exe_dir>/`; **never** CWD), print a table of detected FPM plugins (`Name`, `Version`, `Caps`, `Description`), and exit. |
| `--fpm-info <name\|path>` / `--fpm-info=<name\|path>` | `arc` | — | Show full metadata (`ID`, `Version`, `Caps`, `Path`, `Description`) and concise `FPM_CB_SET_HELP` usage/options text for an FPM plugin and exit. |
| `--sha256`, `--md5` | `arc` | Off | Opt-in generation of standard `sha256sum`/`md5sum` sidecar file (`<archive>.sha256` / `<archive>.md5`, or per-volume entries when `-v` is used) after archive creation or modification (`a`, `u`, `f`, `d`, `m`, `s`). Negate with `--sha256-` / `--md5-`. |
| `--checksum=<ALG>` | `arc` | Off (`none`) | Sidecar checksum selection: `sha256`, `md5`, `both`/`all`, or `none`/`-` (also accepts `--checksum <ALG>` and `--checksum-`). |
| `--checksum-stem` | `arc` | Off | Write `<stem>.sha256` / `<stem>.md5` (without trailing `.arc`/`.sfx`/`.run`/`.exe` extension) instead of `<archive>.sha256` / `<archive>.md5` (`--checksum-stem-` reverts). |
| `--verify-checksum` | `unarc`, `libunarc`, `unarc.dll` *(and `arc t`/`x`/`e`/`p`)* | Off | Opt-in pre-decompression integrity check: verifies `.sha256` (`.md5` fallback; both if present) sidecar (`<archive>.*` or `<stem>.*`, including `-v` volumes) before unpacking or testing (`t`, `x`, `e`, `p`). Fails explicitly (non-zero CLI exit; C API returns `UNARC_ERR_READ` `-6` if no matching sidecar exists, or `UNARC_ERR_BAD_COMPRESSED_DATA` `-7` on mismatch). Aliases: `--verify-hash`, `--check-sidecar`. Negate with `--verify-checksum-` / `--no-verify-checksum`. |
| `--verify-sha256`, `--verify-md5` | `unarc`, `libunarc`, `unarc.dll` *(and `arc t`/`x`/`e`/`p`)* | Off | Same strict pre-decompression check, requiring a `.sha256` or `.md5` sidecar specifically. |
| `--crc-poly=<HEX\|default>` | `unarc`, `libunarc`, `unarc.dll` *(and `arc l`/`v`/`lt`/`lb`/`t`/`e`/`x`/`p`)* | `0xEDB88320` *(IEEE CRC-32)* | Opt-in custom reflected CRC-32 polynomial (`init=0xffffffff`, `xorout=0xffffffff`) for reading non-standard FreeArc-derived archives without disabling CRC checks (e.g. `--crc-poly=0x0895171b` for FitGirl `.bin` archives built with `FA_Protect` — discovered via issue #14, reported by `@fobsthedev`, `FA_Protect` origin clarified by `@Masquerade64`). Other `FA_Protect` builds may use a different polynomial. Also accepts `--crc-poly <HEX>` and `ieee`/`default`. Default path keeps hardware PCLMUL/ARMv8 CRC-32; rejected by `arc` on write/modify/repair/SFX commands (`a`/`u`/`f`/`d`/`m`/`c`/`cw`/`ch`/`k`/`j`/`r`/`rr`/`s`). |
| `--logfile=<FILE>`, `--logfile <FILE>`, `-lo<FILE>` | `arc`, `unarc` | Off | Mirror all console output, banners, progress, and errors to `<FILE>` (appends; still logs when `-q` is set). |
| `-q` | `arc`, `unarc` | Off | Quiet output (suppresses console progress/banners). |
| `-s0`, `-s1` (`-s`), `-s2` | `unarc`, `arc.sfx` | `0` *(both `unarc` and `arc.sfx`)* | Verbosity level: `-s0` normal output; `-s` / `-s1` / `-s2` / `-q` all suppress header/progress/console output (currently equivalent; `-s2` is accepted for legacy compatibility). Note: in `arc` creation commands, `-s` means **solid**, NOT silent! |
| `-so` | `arc`, `unarc` | Off | Write extracted output to `stdout`. Requires an extraction command: use `unarc x -so archive [file]` / `arc x -so ...` (or `unarc -so x ...`), or the `p` command. Passing `-so` alone before the archive name makes `unarc` treat the archive as a command and print usage (exit 2). |
| `--` | `arc`, `unarc`, `arc.sfx` | Off | Stop option parsing; all remaining arguments are treated as archive/file paths or patterns. |
| `-h`, `--help`, `--about`, `--version`, `-?`, `/?`, `/h`, `/help`, `help`, `about` | `arc`, `unarc`, `arc.sfx` | — | Display command-line usage summary (`--version` prints `version: <ver> - codename: "<name>"` on stdout) and exit (`unarc` prints help on no args / `-h` / `--help` / `/?` / `/help`). |

### F. Standalone `arc.sfx` / `arc.sfx.exe` Options

When executing an SFX installer directly (`./setup.run [options] [filenames...]` or `setup.exe [options] [filenames...]`), `arc.sfx` / `arc.sfx.exe` acts as an autonomous extractor defaulting to `x` (extract with paths):

* **Actions:** `-x` *(default)*, `-e` (flat extract), `-l` / `-v` / `-lt` / `-lb` (list / verbose / technical / bare list), `-t` (test), `-p` / `-so` (stdout pipe).
* **Options:** `-d<Path>` / `-dp<Path>` (output folder), `-p<Pass>` / `-p <Pass>` (password), `-hp<Pass>`, `-kf<File>` / `--keyfile=`, `-op` / `-okf`, `-w<Path>` (temp dir), `-y` / `-n`, `-o+` / `-o-`, `-s` / `-s0` / `-s1` / `-s2` / `-q`, `-mt<N>`, `-ld<Size>`, `-lc<Size>`, `-x<Pat>` / `-i<Pat>` (`@listfile` supported), `--logfile=<File>` / `-lo<File>`, `--verify-checksum` / `--verify-sha256` / `--verify-md5`, `--external-srep`, `-cfg<File>`, `--no-config`, `--`; installer variants add `--run={Cmd}`, `--temp`, `--keep-temp`, `-- [args...]`. See [`SFX_REFERENCE.md`](SFX_REFERENCE.md) §3 (mini omits decryption, checksum verification and external compressors).

### G. Legacy Compatibility Flags Accepted as No-Ops

For drop-in compatibility with legacy FreeArc `0.67` scripts and `arc.ini` presets:

* **Accepted and ignored by `arc` (creation/update):** `-o+`, `-o-`, `-y`, `-n`, `-di*`, `-kb`, `-ka`, `-kc`, `--nodir`, `--no-pause`, `--display*`, `--language*`.
* **Accepted and ignored by `unarc`:** `-nobitexact*`, `--nobitexact*`, `--max-ratio`, `-max-ratio`, `-mc*`, `--mc*`, `-fb*`, `--fb*`, `-di*`, `-ds*`, `-ed*`, `--dirs`, `--nodirs`, `--nodir`, `--no-pause`, `-kb`, `-ka`, `-kc`, `--display*`, `--language*`.
* **Unknown option handling:** Unlike `arc` (which prints `WARNING: unrecognized legacy option '...' ignored`), `unarc` **silently ignores** unknown options; an unknown option followed by a value token (e.g. `-ae aes-256`) shifts the value into the archive-name slot.

---

## Option Precedence, Combinations & Compatibility Matrix

### Precedence Rules (`arc.ini` + CLI Order)

1. **`arc.ini` discovery order:** `-cfg<FILE>` -> `<exe_dir>/arc.ini` -> `./arc.ini` -> `/etc/arc.ini` (Unix). Skipped entirely if `-cfg-` / `--no-config` is passed. A missing `-cfg` file silently falls back to defaults. CWD `./arc.ini` is skipped by SFX stubs and `libunarc`/`unarc.dll`. **Security:** `[External compressor:*]` sections and `--fpm*` defaults from an auto-discovered CWD `./arc.ini` are ignored with a warning; pass `-cfg ./arc.ini` to trust them.
2. **CLI overrides `arc.ini` `[Default options]`:** `arc` prepends matching `[Default options]` entries **before** your command-line arguments, then scans left-to-right. Whatever appears **later** wins:
   * Put `arc = -nobitexact -m5` in `arc.ini`, then run `arc a -nobitexact- -m9 out.arc src/` -> `-nobitexact-` cancels `-nobitexact` and `-m9` overrides `-m5`.
   * Repeated toggles follow **last-wins** semantics: `-s` then `-s-` -> non-solid; `-r-` then `-r` -> recursive; `-o+` then `-o-` (`unarc`) -> skip existing; `-nobitexact` then `-nobitexact-` -> Bit-Exact.
3. **Method alias resolution:** Named aliases in `arc.ini` `[Compression methods]` are resolved before `map_method()`, filter prepending, and `-ld`/`-lc` memory clamping.
4. **External tool binary lookup (`[External compressor:NAME]`):** Relative command names in `packcmd` / `unpackcmd` (e.g. `lolz_x64`, `xtool`) resolve `<active arc.ini dir>` -> `<arc/unarc/unarc.dll module dir>` -> `<temp working dir>` -> `PATH` (`System32`/`CWD` on Windows; no forced `./` on Unix). Note: legacy **32-bit** `cls-*.dll` CLS plugins cannot be loaded in-process by 64-bit `unarc.dll` (use native 64-bit `cls-*.dll` / `cls-*.so` plugins or standalone `.exe` helpers via `[External compressor:NAME]` in `arc.ini` — see [CLS_64BITS.md](CLS_64BITS.md)).

### Important Option Interactions, Incompatibilities & Gotchas

| Option Combination | Actual Behavior / Interaction |
| :--- | :--- |
| **`-s` vs `--solid` / `-solid` / `-s+`** | Both enable solid mode (`solid = 1`), **but `--solid` / `-solid` / `-s+` also sets `g_opt_solid_continuous = true`**, which **disables `4x4` block splitting in `-nobitexact` auto LZMA/PPMd** (forcing single-stream continuous compression, using more RAM on single large streams and losing multi-core chunk parallelism inside that stream). Use normal `-s` (the default) when you want `-nobitexact`'s RAM-bounded multi-core `4x4` throughput. |
| **`-mc=N` / `-fb=N` WITHOUT `-nobitexact`** | `-fb=N` is ignored in Bit-Exact mode so presets lock to `0.67` output; under `-nobitexact` it applies to auto presets (`-m4`..`-m9`) and the bare `lzma` alias only. `-mc=N` (`1..10000`) and `-md`/`-mc±ALGO` apply to explicit chains in both Bit-Exact and `-nobitexact` modes (as well as `-nobitexact` auto presets). Neither `-mc` nor `-fb` applies to Tornado, PPMd, GRZip, or TTA. |
| **`-nobitexact` + `-mex1..9` or `-m1d..9d`** | When multithreading is enabled and `--solid` (`-s+`) is off, `-nobitexact` upgrades `-mex2`..`-mex9` (`AUTO_EX`) and `-m3d`..`-m9d` (`AUTO_D`) to RAM-budgeted `4x4` pipelines (`-mex5+` also upgrades `$text`/`$compressed`, `-mex4+` adds `$dna`). With `--solid` or `1` thread, they stay on single-stream templates. |
| **`-ae <ALG>` WITHOUT `-p` or `-hp`** | **No effect.** Encryption is only wrapped into the method chain when a password is supplied via `-p` or `-hp`. |
| **`-hp` + `-p` together** | **`-hp` supersedes `-p` when `-p` is omitted** (encrypting headers/directory and data blocks with the same password). If both `-p PASS1` and `-hp PASS2` are given with **different** strings, `DIR_BLOCK`/`FOOTER_BLOCK` use `PASS2` while `DATA_BLOCK`s use `PASS1` (not recommended, as `unarc` expects one password). |
| **`-bcj` / `-rep` / `-delta` / ... + custom `-m`** | Each filter flag prepends to the chain (`apply_extra_filters`): `-bcj -m lzma` -> `exe+lzma`. Passing `-rep -bcj` reverses wrap order (`exe+rep+...`). Do not pass duplicate `-bcj` when using `-m4`..`-m9` unless you intentionally want a second outer stage (auto presets already apply `exe` to executables). |
| **`-s-` / `-s<size>` + `-ds` (sorting)** | Under Bit-Exact: without explicit `-ds`, sorting is automatically skipped for `storing`, `-s-` (non-solid), and very fast methods (`tor:1..4`); passing `-ds` / `-ds+` explicitly forces `gerpn` sorting anyway. Under `-nobitexact`: `file_sort_smart` runs whenever `-ds-` is not set (unless explicit `-ds<spec>` overrides it). |
| **`--groups-` vs `-ma0` / `-ma-`** | `--groups-` skips loading external `arc.groups` (built-in extension rules still remain); `-ma0` / `-ma-` keeps extension rules active while disabling content-sniffing I/O; `--groups <file>` loads custom rules (and custom `-m $group=.../...` bypasses preset tables). |
| **`-ld<MEM>` in `arc` vs `unarc`** | `-ld` at **compression** (`arc`) actively shrinks block dictionaries/buffers to respect `<MEM>`; `-ld` at **extraction** (`unarc`) only checks whether the already-compressed archive fits within `<MEM>` and aborts safely if it exceeds it. For built-in **SREP** decompression, `-ld` caps active decoder RAM (`limit_decomp_mem`), spilling decoded history to a temporary file automatically unless an individual block header itself exceeds the cap. |
| **Built-in `srep` vs `arc.ini`** | `arc` (`-msrep:...`, `-srep[:OPTS]`) and `unarc` / `unarc.dll` / `libunarc` / `arc.sfx` encode and decode `srep` (`v1`–`v4`) natively without `arc.ini` or an external `srep` binary, taking precedence over `[External compressor:srep]` unless `--external-srep` is explicitly passed. During compression, `[Compression methods]` aliases (e.g. `maxsrep`) and any `[External compressor:srep]` `default` / fixed `packcmd` switches from active `arc.ini` are automatically inherited. Standard `0x01`-framed streams are emitted and `-lc` is honored via OS-cleaned temporary spooling when exceeding RAM budget. |
| **`-s` in `arc` vs `unarc`** | Context-dependent! In `arc` (`a`/`u`/`f`/`m`), `-s` means **solid blocks**. In `unarc` / `arc.sfx` (and `arc l`/`v`/`lt`/`t`/`e`/`x`/`p` delegated to `unarc`), `-s` / `-s1` means **silent mode**! Always use **`-q`** for quiet logging across both `arc` and `unarc`. |
| **`-d<DIR>` in `arc` vs `unarc`** | In `unarc` / `arc.sfx`, `-d<DIR>` sets output destination (alias for `-dp<DIR>`). In `arc`, **`d`** (without dash) is the `delete` command; always use **`-dp<DIR>`** (`--diskpath=DIR`) for `arc`. |
| **`-o+`/`-o-`/`-y`/`-n` in `arc` vs `unarc`** | Active overwrite policy in `unarc` (`-y`/`-o+` and `-n`/`-o-`) and `arc.sfx` (`-y`/`-n`). Parsed as **compatibility no-ops** in `arc` (`a`/`u`/`f`/`d`/`m`). |
| **`-so` / `p` with `--logfile`** | Writing extracted file payloads to `stdout` (`-so` or `p`) suppresses normal interactive console chatter on `stdout`; keep log diagnostics out of `stdout` pipelines by omitting `-so` or routing `--logfile` carefully. |

### Legacy FreeArc 0.67 Script Migration Notes

When migrating existing `.bat`/`.sh` scripts from FreeArc `0.67` to FreeArc-c:

* **Always pass a command explicitly** for any operation (`arc` with no arguments prints usage and exits `0`; an unknown first positional token fails with `ERROR: unknown command`).
* **Use `r` / `repair`**, not `recover` (unknown command). Command `y` is not implemented.
* **Use attached values for `-s<SIZE>` and `unarc -w<DIR>` (`-se` takes no argument):** `-s 64m` creates `64m.arc`, and `unarc -w /tmp` fails with `this is not FreeArc archive or this archive is corrupt`; use `-s64m`, `-se`, and `-w/tmp`.
* **Non-interactive `unarc x`:** Always pass `-o+` (overwrite) or `-o-` (skip). On stdin EOF without either flag, `unarc` aborts with exit code `2` on the first filename collision.
* **Include/exclude collisions (`-n<mask>`, `-nocompat`, `-i<num>`, `-ioff`, `-mm<MODE>`, `-f`, `-u`):** `-n<mask>` is supported as an include filter in `arc` (matching legacy FreeArc 0.67 and `-i<mask>`, including `@listfile`; bare `-n` remains an overwrite compatibility no-op in `arc` and the active never-overwrite policy in `unarc`/SFX). **Warning:** any legacy token starting with `-n` (such as `-nocompat` or `-nodata`) is parsed as an include mask (`ocompat`, `odata`) rather than ignored — drop `-nocompat` from scripts. Note that `-i0`/`-i1`/`-i2` and `-ioff` are filename include patterns (with explicit file args they fail with `ERROR: no files to archive`), **not** legacy progress/shutdown switches. Legacy `-mm<MODE>` (e.g. `-mm4`) is rejected with an explicit error (`rc=2`) — plain `-mm` is the multimedia filter. Replace `-f`/`-u` switches with the `arc f` / `arc u` commands.
* **Fatal attached forms (`-sfxMODULE`, `-scCHARSETS`):** Because `arc` parses `-s...` as solid-mode flags, attached `-sfxMODULE` and `-scCHARSETS` fail with `ERROR: invalid -s solid specification`; use `-sfx=STUB` for SFX creation.
* **0.67 long options:** Security-sensitive long options (`--password[=]`, `--HeadersPassword[=]`, `--encryption[=]`, `--OldPassword[=]`) **fail closed** in `arc` (`rc=2`) so a script can never silently create an unencrypted archive; use `-p`/`-hp`/`-ae`/`-op` (`unarc` also accepts `--password=`/`--headerspassword=`). Supported aliases include `--include=`, `--exclude=`, `--method=`, `--volume=`, `--archive-comment=`, and `--arccmt=`. Other unknown long options emit a warning in `arc` (silently ignored in `unarc`). Replace remaining legacy switches: `--recovery=` → `-rr`; `--solid=` → `-s`/`-s-`; `--overwrite=` → `-o+`/`-o-`; `--arcpath=` → `-ap`; `--Time*`/`-ta*`/`-tb*`/`-tn*`/`-to*` → unsupported; `-f`/`--freshen` → `arc f`; `-u`/`--update` → `arc u`; `--test`/`-t` → `arc t`.
* **Unsupported legacy switches:** Unrecognized flags such as `-df`, `-t`, `-tp`, `-tl`, `--crconly`, `--nodata`, `-tb*`, `-ta*`, `-tn*`, `-to*`, `-ac`, `-ao`, `-ad`, `-ba`, `-env`, `--bitexact`, `--append`, `--archive-comment`, and `--create-in-workdir` emit `WARNING: unrecognized legacy option '...' ignored` and do **not** fail the command. Use `arc m` / `arc mf` instead of `-df`, `-nobitexact-` instead of `--bitexact`, and `-z` for comments.
* **RISC-V 64 SFX stubs:** `-sfx=riscv64` requires building the stubs first with `make riscv64` (nothing under `build/` is tracked in Git; run `make lib-riscv64` for the cross-compiled decoder libraries `libunarc.{so,a}` + `unarc.h`).
