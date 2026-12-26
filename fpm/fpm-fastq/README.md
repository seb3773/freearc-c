# `fpm-fastq` — Streaming FASTQ / FASTQ.GZ Quality-Control Plugin

Constant-memory **FPM** plugin (`FPM_CAP_HOOK | FPM_CAP_PRE_ADD`) using the shared [`fpm/common/gzip_stream.h`](../common/gzip_stream.h) helper (statically linked vendored `cls/third_party/zlib` inflate, **concatenated gzip / BGZF aware**).

**Privacy guarantee**: no DNA sequence or quality string is ever stored or emitted to the sidecar.

**Scope**: handles `.fastq`, `.fq`, `.fastq.gz`, `.fq.gz`. BAM/CRAM are out of scope for v1. On `LIST` (`l`/`v`/`lt`/`lb`), emits only `path` and `size`.

## Measured Fields

- `reads`, `bases`, `len_min`, `len_max`, `len_avg`, `gc_pct`, `n_pct`, `alphabet`.
- `phred`:
  - `phred33` when `qual_min < 59` (Sanger / Illumina 1.8+)
  - `phred64` when `qual_max > 74` (Illumina 1.3–1.7 / Solexa)
  - `ambiguous` when all scores fall inside the overlapping ASCII `59..74` range
  - `conflict` when scores cross both `< 59` and `> 74`
  - `unknown` when no reads are present
- `malformed_records`, `truncated`, `parse_ok` (strict 4-line framing; never resyncs on `'@'` in quality lines).
- `gzip`, `gzip_members`, `sampled`, `hint` (`$dna (-nobitexact)` for plain FASTQ).

## Options

| Option | Default | Description |
|---|---|---|
| `out=<path>\|none\|-` | `<archive>.fastq.jsonl` | JSONL output path (honors `--checksum-stem`); `none`/`-` logs summary only |
| `max_reads=<N>` | `0` (full scan) | Cap reads scanned per file for fast sampling (`sampled: true`) |
| `dry_run=0\|1` | `0` | Analyze before archiving and stop cleanly (`rc=0`) |

## Usage

```bash
arc a --fpm=fastq:dry_run=1 reads.arc ./seq_data
arc a --fpm=fastq:max_reads=10000,out=qc.fastq.jsonl reads.arc ./seq_data
arc l --fpm=fastq reads.arc   # LIST mode: path and size only
```

