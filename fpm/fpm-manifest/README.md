# fpm-manifest

FreeArc Plugin Module (FPM) that writes a sidecar inventory file in **JSONL** or **CSV** format during archive creation/update (`arc`) or listing/testing/extraction (`unarc`).

## Usage

```bash
# Default: <archive>.manifest.jsonl
arc a --fpm=manifest backup.arc ./data

# CSV with explicit output path
arc a --fpm=manifest:fmt=csv,out=inventory.csv backup.arc ./data

# Strip .arc extension before appending .manifest.jsonl
arc a --fpm=manifest:stem=1 backup.arc ./data

# Listing / testing / extracting via unarc
arc l --fpm=manifest backup.arc
arc t --fpm=manifest:fmt=csv backup.arc
arc x --fpm=manifest backup.arc -dp./out
```

## Options

Options follow `--fpm=manifest:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `fmt=jsonl\|csv` | `jsonl` | Output format (`jsonl` / `json` or `csv`). |
| `out=<path>` | `<archive>.manifest.<ext>` | Explicit output file path. |
| `stem=1\|0` | `0` | Strip trailing `.arc` extension for default output name. |
| `summary=1\|0` | `1` | Append final `summary` JSON object in `jsonl` mode. |

## Output Schema

- **JSONL**: one JSON object per line (`"record":"archive"`, `"record":"entry"`, and optional `"record":"summary"`).
- **CSV**: header row `stage,type,status,path,size,mtime,crc32,mode,block,compressor,symlink_target,block_compsize,uid,gid,first_volume` followed by one row per entry.

## Build

```bash
make -C fpm
```

Output: `fpm/build/linux/fpm-manifest.so`. Place it in `<exe_dir>/fpm/` (or pass `--fpm-dir=<dir>` / an explicit path). FreeArc-c never auto-loads FPM plugins from the current working directory.

