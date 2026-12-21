# cls-lz6 — CLS v0.11 plugin for FreeArc-c

Native C99 CLS 64-bit plugin wrapping the **library only** of
[YadeWira/lz6](https://github.com/YadeWira/lz6) v2.5.0
(commit `fff97bf8b48c59f82d95ea47ac6e4e59abfecf8d`).

The plugin ID is `lz6`. Compressed streams use the hardened **LZ61 v1**
container (little-endian, IEEE CRC-32). Empty input produces exactly 32 bytes.

## Build

```
make          # linux + win64 + linux-arm64
make linux
make win64
make arm64
make clean
./verify.sh   # full verification, exit 0 on success
```

Binaries:

| File | Size (bytes) |
|---|---|
| `build/linux/cls-lz6.so` | 632928 |
| `build/win64/cls-lz6.dll` | 635392 |
| `build/linux-arm64/cls-lz6.so` | 591920 |

`vendor/lz6/entropy/*.c` is compiled at **`-O2` on all three platforms**.
The seq codec miscompiles at `-O3` (rANS buffer writes). Core and hc2 sources
use `-O3`. No `-march=native`. `-DXXH_NAMESPACE=LZ6_`. Linked with `-lm`.

Linux `.so` files export only `ClsMain`, `GNU_STACK` is `RW`, `NEEDED` is
`libm.so.6` and `libc.so.6`. The Win64 DLL exports only `ClsMain` and imports
`KERNEL32.dll` and `msvcrt.dll` (static libgcc; no `libgcc_s_seh-1`,
`libwinpthread-1`, or `libstdc++-6`).

## Options

`key=val` pairs separated by `:`. Unknown keys, duplicates, empty tokens and
out-of-range values return `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Values | Default | Meaning |
|---|---|---|---|
| `mode=` | `seq`, `hc2`, `lz` | `seq` | Frame block codec |
| `l=` | seq: `-2`, `-1`, `1`..`15` ( `0` rejected ); hc2: `1`..`15`; lz: `0`..`15` | `13` | Compression level |
| `b=` | `64k`..`64m`, power of two or multiple of 64 KiB | `16m` | LZ61 chunk size |
| `bs=` | `64k`,`256k`,`1m`,`4m`,`16m`,`64m` | derived from `b=` | LZ6 frame `blockSizeID` |
| `cksum=` | `0`,`1` | `0` | Internal LZ6 frame content checksum |
| `maxout=` | `64k`..`512m` | `256m` | Per-record anti-bomb cap |
| `verify=` | `0`,`1` | `1` | If `1`, re-check `raw_crc` after decode. `pay_crc` is always checked **before** `LZ6F_decompress`. |

Default `l=13` is the ratio / ~1 GB/s decode compromise of the seq engine.
`mode=hc2` rejects `b>` or `bs>` `16m` (`LZ6HC2_MAXBLOCK`).

Canonical `CLS_SET_PARAMSTR` example:

```
mode=seq:l=13:b=16m:bs=16m:cksum=0:maxout=256m:verify=1
```

`arc.ini` aliases (the bare id `lz6` is **not** redefined):

```
lz6fast = lz6:mode=seq:l=-1
lz6med  = lz6:mode=seq:l=6
lz6high = lz6:mode=seq:l=13
lz6max  = lz6:mode=seq:l=15
lz6hc   = lz6:mode=hc2:l=9
lz6hcf  = lz6:mode=hc2:l=1
```

## Threading

`CLS_THREAD_SAFE = 1`. The plugin does **not** start internal worker threads.
FreeArc-c already parallelises with `-mt4 -m4x4:b...:lz6`. Adding codec threads
would oversubscribe the CPU. `LZ6_seq_init()` is run once under `pthread_once`
(POSIX) or `InitOnceExecuteOnce` (Win32) at `CLS_INIT` and before compress /
decompress.

`CLS_STREAM_MODE = 13` (`STREAMING | BLOCK_SAFE | DETERMINISTIC`).
`CLS_PROBE` returns `-2`: lz6 is a general-purpose compressor, not a format
precompressor.

## Memory advertised to the host

Conservative figures from lz6 CLI measurements (not copied from GPL `programs/`):

- seq 16 MiB blocks: ~152 MiB (`l=-2..6`), ~319 MiB (`7..11`), ~347 MiB (`12..13`), ~381 MiB (`14..15`)
- seq 64 MiB blocks: ~513 / ~847 / ~962 / ~982 MiB for the same bands
- hc2 16 MiB: ~42 MiB (`1..7`), ~70 (`8`), ~78 (`9..12`), ~174 (`13`), ~182 (`14..15`)
- lz: `min(b*2 + 16 MiB, INT_MAX)`
- decompression: `min(b*2 + 16 MiB, INT_MAX)`

## LZ61 v1

Stream header (12 B): magic `LZ61`, version `1`, flags `0`, CRC-32 of bytes `[0..7]`.

Record header (20 B): `kind` (`1=RAW`, `2=LZ6`, `255=END`), codec flags, reserved `0`,
`raw_len`, `pay_len`, `raw_crc`, `pay_crc`.

If the LZ6 frame is not strictly smaller than the raw chunk, the record is stored
as `REC_RAW`. Payload CRC is verified before any decoder call. Reads and writes
loop over trickle I/O. Negative callback codes, including `-9`, are propagated
unchanged.

## Ratios (FreeArc-c `-cfg-`, archive size in bytes)

Fixtures are deterministic: English-like source text (~1.2 MiB), structured
binary (~625 KiB), mixed text+binary+random (~714 KiB).

| fixture | raw | `-m9` | seq l=1 | seq l=13 | seq l=15 | hc2 l=9 | lz l=0 |
|---|---:|---:|---:|---:|---:|---:|---:|
| text | 1228871 | 248679 | 307459 | 251151 | 248196 | 391143 | 496489 |
| struct | 640000 | 3675 | 89302 | 89294 | 21683 | 297494 | 411006 |
| mixed | 731072 | 218723 | 307623 | 277406 | 243159 | 353810 | 423994 |

On the realistic text and mixed corpora, `seq l=15` is strictly smaller than
`seq l=1` and `hc2 l=9`. Against FreeArc `-m9`: seq l=15 is slightly smaller on
this text fixture, larger on mixed, and much larger on the highly repetitive
struct table (`-m9` wins easily there). These are honest measurements of the
generated fixtures, not tuned samples.

CLI wall-clock on this machine for the 1.2 MiB text fixture (includes FreeArc-c
overhead, so these are not peak codec rates): `seq l=1` ~22 MB/s encode and
~40 MB/s decode; `seq l=13` ~0.7 MB/s encode and ~64 MB/s decode; `seq l=15`
~1.2 MB/s encode and ~38 MB/s decode; `hc2 l=9` ~13 MB/s encode and ~62 MB/s
decode; `lz l=0` ~41 MB/s encode and ~52 MB/s decode.

## Licenses

- Plugin wrapper: MIT (see `LICENSE`)
- `vendor/lz6/entropy` and `vendor/lz6/hc2`: MIT, Copyright (c) 2026 Yade Bravo
- classic `lz6.c` / `lz6hc.c` / `lz6frame.c` / `xxhash.c`: BSD-2-Clause

No file from `upstream_lz6/programs/` (GPL-2.0+) is included.

## Tests

`tests/verify_harness.c` drives `ClsMain` through INIT/PREPARE/PROBE, trickle
I/O, corrupt LZ61 vectors, `-9` propagation, maxout, determinism and a 4-thread
stress test. `tests/win_unarc_host.c` is the MinGW host that loads `unarc.dll`
and calls `unarc_run` under Wine. `verify.sh` also builds all three targets,
checks binary hygiene, runs FreeArc-c round-trips (Linux, Wine Win64 including
`unarc.dll`, QEMU ARM64), cross-extracts archives, and re-runs the harness
under ASan+UBSan+LSan.

On a 128 KiB text prefix, LZ61 streams for `seq l=13`, `seq l=15` and `hc2 l=9`
were byte-identical across Linux x86_64, Win64 and Linux ARM64.
