# fpm-ignore

Zero-dependency FreeArc Plugin Module (FPM) for **`.arcignore` / `.gitignore`** pattern filtering and size-based **`PRE_ADD`** exclusion (with `dry_run=1` preview).

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_PRE_ADD`.
- **No host edits**: uses existing `FPM_ACTION_SKIP` / `FPM_ACTION_STOP` support in `arc`.
- **Rule engine**: comments (`#`), negation (`!pattern`, last match wins), directory rules (`dir/`), anchoring (`/`), globs (`*`, `**`, `?`, `[abc]`, `[a-z]`, `[!x]`).
- **Auto-discovery**: reads `.arcignore` and `.gitignore` from scanned parent directories (cached once per directory; disable with `auto=0`).

## Usage

```bash
# Preview what the dev+cache preset and .gitignore would skip (creates no archive)
arc a --fpm=ignore:preset=all,dry_run=1,out=skipped.jsonl preview.arc ./my_repo

# Archive with explicit rules file + 50 MiB limit + empty-file skip
arc a --fpm=ignore:file=.arcignore;max_size=50m;skip_empty=1 backup.arc ./work
```

## Options

| Option | Default | Description |
|---|---|---|
| `file=<path>` / `rules=<path>` | *(none)* | Explicit ignore rules file (repeatable with `;`). |
| `auto=0\|1` | `1` | Auto-load `.arcignore` / `.gitignore` from scanned directories. |
| `arcignore=0\|1`, `gitignore=0\|1` | `1` | Toggle each auto-discovered filename. |
| `preset=none\|dev\|cache\|all` | `none` | Built-in presets (`dev`: `.git/`, `node_modules/`, `target/`, `dist/`, `__pycache__/`, `.venv/`, `*.pyc`, `*.o`, `*.obj`; `cache`: `*.tmp`, `*.bak`, `*.swp`, `Thumbs.db`, `.DS_Store`, `.cache/`). |
| `max_size=<sz>`, `min_size=<sz>` | `0` *(off)* | Size bounds for regular files (`b`, `k`, `m`, `g`, `t`). |
| `skip_empty=0\|1` | `0` | Exclude 0-byte regular files. |
| `dry_run=0\|1` | `0` | Preview exclusions without writing an archive. |
| `out=<path>` | *(none)* | Write JSONL report of excluded entries + summary. |
| `verbose=0\|1` | `0` | Log each excluded entry (on by default in `dry_run=1`, capped at 200 lines). |
| `stem=0\|1`, `soft=0\|1` | *(inherit)* / `0` | Override `--checksum-stem` / warn instead of aborting on I/O errors. |

## Build

```bash
make -C fpm ignore win64 riscv64
```

