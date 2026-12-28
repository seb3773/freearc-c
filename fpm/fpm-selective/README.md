# fpm-selective

FreeArc Plugin Module (FPM) that classifies a game directory (or an existing `.arc` archive in `LIST` mode) into **required** vs **separable** content and emits UTF-8 `@listfile` lists ready for `arc`, plus a detailed JSONL report and per-category size summary.

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_PRE_ADD`
- **Stages**: `PRE_ADD` (supports `dry_run=1` before writing any archive), `ADD` (on `m`/`M`, emitted before `unlink`), and `LIST` (replays classification purely from stored archive paths).
- **Shared language detector**: reuses [`../common/lang_detect.h`](../common/lang_detect.h) with [`fpm-repack`](../fpm-repack/) (ISO 639-1 lowercase codes, e.g. `ja`, preserving `zh-hans`, `zh-hant`, `pt-br`, and context-guarding 2-letter codes to avoid false positives such as `de_dust2`).
- **Scope**: strictly path/name/extension + user `rules=` in v1 (no file header reads, so behavior is fast and identical across `PRE_ADD`, `ADD`, and `LIST`). Only **files** (never directories) are written into `@listfile` outputs so `arc a @...` never pulls unintended directory trees.

## Usage

```bash
# Plan selective packs without creating any archive (rc=0)
arc a --fpm=selective:dry_run=1,out=./lists,keep_lang=en plan.arc ./MyGame

# Apply a game-specific rules file and emit only FR/DE dedicated language lists
arc a --fpm=selective:dry_run=1,rules=mygame.rules,lang=fr+de,keep_lang=en,minconf=0.7 plan.arc ./MyGame

# Semicolon-delimited syntax also accepts commas inside lang= / keep_lang=
arc a --fpm=selective:'dry_run=1;lang=fr,de;minconf=0.7' plan.arc ./MyGame

# Replay classification on an existing archive (no source directory required)
arc l --fpm=selective:out=./lists MyGame.arc

# Use generated @listfile outputs with arc
arc a -nobitexact -m5 -dp./MyGame fg-01.arc @./lists/plan.arc.selective.required
arc a -nobitexact -m5 -dp./MyGame fg-optional-fr.arc @./lists/plan.arc.selective.lang-fr
```

## Options

| Option | Default | Description |
|---|---|---|
| `rules=<path>` | *(none)* | User rules file (UTF-8, one `<category> <glob>` per line). Fails on missing or malformed rules. |
| `lang=<spec>` | *(all)* | Restrict which dedicated `.selective.lang-<code>` lists are emitted (`+`, `\|`, `:`, or `,` when options are `;`-separated). All detected languages are still reported in JSONL/summary and `optional`. |
| `keep_lang=<spec>` | *(none)* | Keep matching language(s) in `required` (unless another separable tag `>= minconf` applies or `rules=` overrides). |
| `minconf=<0..1>` | `0.6` | Heuristic confidence threshold for accepting separable tags. |
| `out=<dir>` | *(archive dir)* | Output directory for generated `.selective.*` files. |
| `prefix=<name>` | *(archive path)* | Custom basename/prefix for generated `.selective.*` files. |
| `stem=1\|0` | *(`--checksum-stem`)* | Strip `.arc`/`.sfx`/`.run`/`.exe`/`.bin` from the output basename. |
| `dry_run=1\|0` | `0` | Stop cleanly (`FPM_ACTION_STOP`, `rc=0`) in `PRE_ADD` without writing an archive. |
| `jsonl=1\|0` | `1` | Write `<base>.selective.jsonl` (one record per file plus a `summary` line). |
| `lists=1\|0` | `1` | Write `<base>.selective.{required,optional}` and non-empty `<base>.selective.<cat>` lists. |
| `soft=1\|0` | `0` | Warn (`FPM_ERROR_SOFT`) instead of failing on output I/O error. |

## Rules File Format (`rules=`)

One rule per line, UTF-8, `#` comments and blank lines ignored, `/` separators normalized, ASCII case-insensitive globs (`**`, `*`, `?`):

```text
# Lock UI textures into required even if they contain "4k"
required **/ui/*4k*.dds

# Suppress heuristic 4k tag without locking out other tags (e.g. dlc)
-4k **/skybox_4k.dds

# Explicit multi-label tags (always accepted with score 1.0)
lang-fr data/vo_french/**
4k data/optional_hires/**
dlc data/ep2/**
bonus extras/**
soundtrack ost/**
artbook art/**
tools mod_sdk/**
```

Valid categories: `required`, `optional`, `4k`, `dlc`, `bonus`, `soundtrack`, `artbook`, `tools`, `lang-<code>` (negation `-<cat>` suppresses heuristic tagging for that category; `-lang` suppresses all heuristic language tags).

## Outputs

All outputs are written atomically (same-directory temp + `fsync`/`_commit` + `rename`/`MoveFileExW`):

- `<base>.selective.jsonl` — `path`, `size`, `categories`, `scores`, `score`, `role` (`required`/`optional`), `source` (`rule`/`heuristic`/`both`/`default`), plus final `{"record":"summary",...}`.
- `<base>.selective.required` — files only (strict complement of `optional`, plus rule-forced `required` and `keep_lang` files).
- `<base>.selective.optional` — files only (union of separable categories `>= minconf`).
- `<base>.selective.<cat>` — non-empty category lists (`lang-fr`, `4k`, `dlc`, `bonus`, `soundtrack`, `artbook`, `tools`).

> **Note (`arc @listfile` compatibility):** `arc`'s `read_listfile()` skips lines starting with `#` and trims leading/trailing whitespace. If any source filename hits those cases, `fpm-selective` logs a warning.

## Build

```bash
make -C fpm selective win64
```

Outputs: `fpm/build/linux/fpm-selective.so` and `fpm/build/win64/fpm-selective.dll`.

