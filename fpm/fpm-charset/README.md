# fpm-charset

> Русская документация: [`README.ru.md`](README.ru.md)

Zero-dependency FreeArc Plugin Module (FPM) for **UTF-8 path validation**, **Cyrillic NFC / case-collision detection**, and **legacy Cyrillic text encoding diagnostics** (`CP1251`, `CP866`, `KOI8-R`, `ISO-8859-5`) — built for reliable archive exchange between Linux UTF-8 and legacy Russian Windows environments.

Diagnostic only: never rewrites archive names and never transcodes files. Shares strict RFC 3629 UTF-8 validation and Cyrillic NFC/case-folding helpers via [`../common/utf8.h`](../common/utf8.h) with [`fpm-pathcheck`](../fpm-pathcheck/).

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_PRE_ADD`
- **Stages**:
  - `PRE_ADD` (supports `dry_run=1` and `fail=names|any` abort **before** writing an archive)
  - `ADD` (deduped after `PRE_ADD`; on `m`/`M`, host emits FPM before `unlink`)
  - `LIST` (`disk_path` empty -> validates stored `rel_path` UTF-8/NFC/collisions only, `content: null`)

## What It Checks

1. **Archive entry paths (`rel_path`)**
   - Strict RFC 3629 UTF-8 (rejects overlongs such as `C0 80`, UTF-16 surrogates, `> U+10FFFF`, isolated bytes). Invalid bytes are sanitized to `\uFFFD` in `path` and preserved verbatim in `raw_path_hex` so JSONL always stays valid UTF-8.
   - Control characters (`< 0x20`, `0x7F`).
   - Cyrillic NFC vs NFD (`й`/`ё`/`Й`/`Ё` and combining marks `U+0300..U+036F` after Cyrillic letters) plus post-NFC + Cyrillic/ASCII case-fold collisions (`А..Я`/`Ё`).
2. **Text file contents** (bounded `maxread=64k`, never loads whole files)
   - BOM detection (`UTF-8 BOM`, `UTF-16 LE/BE`, `UTF-32 LE/BE`), BOM-less `UTF-16` (NUL parity), `binary`, `ascii`, strict `utf8` (allowing a truncated trailing multi-byte sequence at `maxread`).
   - Legacy 8-bit Cyrillic scoring (`cp1251`, `cp866`, `koi8r`, `iso8859-5`) combining Russian letter frequencies, common bigrams, intra-word lower→UPPER case-transition penalties (separates `CP1251` vs `KOI8-R`), a box-drawing guard for Western `CP437` `.nfo` files, and a confidence margin threshold (returns `unknown` when ambiguous).
3. **Control-file directory (`scan=<dir>`)**
   - Audits a bounded directory (max `4096` files, depth `8`, no symlinks) of `@listfile`s, `arc.ini`, `arc.groups`, `.bat`, `.cmd`, `.lst`, `.diz`, etc., recorded with `"origin":"scan"`.

## Usage

```bash
# Warn on invalid UTF-8 names or legacy Cyrillic text files
arc a -m5 --fpm=charset docs.arc ./docs

# Abort before writing if any archive name is invalid UTF-8 / control char
arc a -m5 --fpm=charset:fail=names,all=0 docs.arc ./docs

# Also audit a folder of @listfiles/scripts (supports '+' or ';' delimiters)
arc a --fpm=charset:'dry_run=1;text=txt,ini,lst;scan=./scripts;fail=any' plan.arc ./docs

# LIST mode (validates stored rel_path without source disk)
arc l --fpm=charset docs.arc
```

## Outputs

Atomic writes (same-dir temp + `fsync`/`_commit` + `rename`/`MoveFileExW`):

- `<base>.charset.jsonl` — one JSON object per flagged entry (or all entries with `all=1`) plus a trailing `{"record":"summary",...}` line.
- `<base>.charset.badnames` — raw paths with invalid UTF-8 or control chars (when non-empty and `lists=1`).
- `<base>.charset.cp1251` — text files detected as Windows-1251.
- `<base>.charset.legacy` — text files detected as CP866, KOI8-R, or ISO-8859-5.

## Options

| Option | Default | Description |
|---|---|---|
| `out=<path>\|none\|-` | `<archive>.charset.jsonl` | Explicit JSONL path (honors `--checksum-stem`), or `none`/`-` for log summary only. |
| `stem=1\|0` | *(`--checksum-stem`)* | Strip `.arc`/`.sfx`/`.run`/`.exe`/`.bin` from default output basename. |
| `maxread=<size>` | `64k` | Maximum bytes read per text file (`1k..4m`). |
| `text=<spec>` | `txt+ini+csv+xml+html+htm+srt+nfo+bat+cmd+lst+diz+groups` | Text extensions (`+`/`\|`/`:`, or `,` when options are `;`-separated). `arc.ini`, `arc.groups`, and `filelist*` are always included. |
| `all=0\|1` | `0` | Emit clean ASCII/UTF-8 entries too. |
| `nfc=1\|0` | `1` | Flag non-NFC Cyrillic paths and NFC/case collisions. |
| `lists=1\|0` | `1` | Write `.charset.badnames`, `.charset.cp1251`, `.charset.legacy`. |
| `fail=off\|names\|any` | `off` | Abort in `PRE_ADD` on invalid names (`names`) or also legacy text encodings (`any`). |
| `scan=<dir>` | *(empty)* | Extra directory of listfiles/scripts to inspect (bounded, no symlinks). |
| `dry_run=0\|1` | `0` | Stop cleanly (`rc=0`) in `PRE_ADD` without writing any archive. |
| `soft=1\|0` | `1` | Warn instead of failing on sidecar I/O errors. |

## Build

```bash
make -C fpm charset win64
```

Outputs: `fpm/build/linux/fpm-charset.so` and `fpm/build/win64/fpm-charset.dll`.

