# fpm-filehash

FreeArc Plugin Module (FPM) that generates and verifies **per-file** **BLAKE3** (`.files.b3`) and/or **SHA-256** (`.files.sha256`) checksum lists in standard `b3sum` / `sha256sum` format (`<hex>  <rel_path>`).

- Complements [`fpm-hash`](../fpm-hash/) (which hashes `.arc` volumes in-flight): `fpm-filehash` hashes every individual file for release distribution, FitGirl-style post-extract integrity checks, and native verification with `b3sum -c` / `sha256sum -c` even without FreeArc.
- Reuses shared [`fpm/common/b3.h`](../common/b3.h) and standalone [`fpm/common/sha256.h`](../common/sha256.h) (zero external dependencies).
- Safe on `arc m` / `M` (hashes source files before `unlink()`).
- Respects `-n` / `FPM_STATUS_SKIPPED` during extraction verification.

## Usage

```bash
# Write backup.arc.files.b3 while archiving
arc a --fpm=filehash backup.arc ./data

# Write both BLAKE3 and SHA-256 lists (with --checksum-stem -> backup.files.*)
arc a --checksum-stem --fpm=filehash:alg=both backup.arc ./data

# Verify extracted files against backup.arc.files.b3
arc x --fpm=filehash backup.arc -dp./out

# Verify externally with standard tools from the extraction root
(cd ./out && b3sum -c ../backup.arc.files.b3)
(cd ./out && sha256sum -c ../backup.arc.files.sha256)
```

## Options

Options follow `--fpm=filehash:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `alg=blake3\|sha256\|both` | `blake3` | Algorithm(s) to generate or verify (`b3`, `sha` aliases accepted). |
| `out=<path>` | `<archive>.files.<ext>` | Explicit sidecar path (single algorithm). |
| `stem=1\|0` | follow `--checksum-stem` | Override whether trailing `.arc` is stripped from default sidecar name. |
| `on_mismatch=error\|warn\|abort` | `error` | Action when an extracted file fails verification. |
| `optional=1\|0` | `0` | Missing sidecar on extract logs info instead of warning. |
| `strict=1\|0` | `0` | Treat extracted files missing from the sidecar as mismatches. |

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-filehash.so` and `fpm/build/win64/fpm-filehash.dll`.

