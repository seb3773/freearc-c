# cls-balz — FreeArc-c CLS v0.11 Plugin for BALZ v1.20 (ROLZ)

Native 64-bit C++17 CLS v0.11 plugin (`ClsMain` export only) wrapping
**Ilya Muravyov's BALZ v1.20** (Public Domain, ROLZ + CM + E8E9).

## Improvements over original `balz.cpp`

- **Zero global mutable state (`CLS_THREAD_SAFE = 1`)**: all buffers and probability
  tables live inside a per-call `BalzState` object allocated on the heap (and `cnt[]`
  is explicitly zeroed on every call).
- **100% strict-aliasing & alignment safe**: replaces all `reinterpret_cast<int&>` /
  `ushort&` accesses with `memcpy`-backed LE helpers for clean `-O3` & ARM64 parity.
- **Hardened decoder**: strict bounds checks on match offset (`0 <= s < p`), match
  length (`p + 3 + len <= buf_len`), EOF detection during range decoding, and
  `BLZ1` v1 dual CRC-32 framing verified *before* decoding.
- **In-memory streaming**: zero `stdio`/`stderr`/`exit()`, `256 KiB` bounded reads,
  automatic `REC_RAW` fallback on incompressible data, exact `-9` propagation.

## Options

| Option | Default | Description |
|---|---|---|
| `x` / `cx` / `max` / `l=1` | off (`l=0`) | Maximum/exhaustive match evaluation (better ratio) |
| `c` / `normal` / `l=0` | on | Standard fast ROLZ evaluation |
| `e8e9=` | `1` | Enable classic BALZ x86 PE E8/E9 filter (`0\|1`) |
| `b=` | `32m` | Chunk size (`64k..32m`) |
| `maxout=` | `256m` | Maximum decoded chunk size (`1m..512m`) |
| `verify=` | `1` | Verify `raw_crc32` on decode (`0\|1`) |

## Usage

```bash
arc a -mbalz archive.arc data/
arc a -mbalz:x archive_max.arc data/
```

