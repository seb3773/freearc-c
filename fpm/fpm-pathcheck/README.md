# fpm-pathcheck

FreeArc Plugin Module (FPM) that validates archive paths for cross-platform portability and safety:

- **Invalid UTF-8** byte sequences (strict RFC 3629)
- **Windows forbidden characters** (`< > : " | ? *` and control chars `0x01..0x1F`)
- **Windows reserved DOS device names** (`CON`, `PRN`, `AUX`, `NUL`, `COM1`..`9`, `LPT1`..`9`, `CONIN$`, `CONOUT$`)
- **Trailing dot or space** in any path segment (silently stripped by Windows)
- **Case-insensitive collisions** (e.g. `src/Main.c` vs `src/main.c`)
- **Path / segment length limits** (default `max_path=260` on Windows, `4096` on POSIX; `max_seg=255`)
- **Absolute paths, `..` traversal, and escaping symlink targets**

On `arc` creation (`a`/`m`/`M`), `fpm-pathcheck` opts into **`FPM_CAP_PRE_ADD`** so it can warn, skip offending entries (`action=skip`), or abort **before writing a single archive byte** (`action=abort`). On `unarc` (`l`/`t`/`x`), it runs in audit mode.

## Usage

```bash
# Warn on Windows-incompatible paths before compressing
arc a --fpm=pathcheck backup.arc ./data

# Abort before writing any bytes if an incompatible path is found
arc a --fpm=pathcheck:action=abort backup.arc ./data

# Skip offending entries and archive the rest
arc a --fpm=pathcheck:action=skip backup.arc ./data

# Audit an existing archive
arc l --fpm=pathcheck backup.arc
```

## Options

Options follow `--fpm=pathcheck:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `target=win\|posix\|both` | `win` | Ruleset to enforce. |
| `max_path=N` | `260` (`win`/`both`) / `4096` (`posix`) | Maximum total path length in bytes. |
| `max_seg=N` | `255` | Maximum single path segment length in bytes. |
| `action=warn\|skip\|abort` | `warn` | Action on offending entries (`skip`/`abort` act in `FPM_STAGE_PRE_ADD`). |
| `strict=1\|0` | `0` | Alias for `action=abort`. |

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-pathcheck.so` and `fpm/build/win64/fpm-pathcheck.dll`.

