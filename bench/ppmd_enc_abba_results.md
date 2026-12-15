# PPMd encoder ABBA results (`perf/ppmd-enc`)

Encoder commits: `1857a75` (escape loop mask) and `9d3ffb6` (normalization
with `low`/`range` in locals). The test harness is fixed at `4311efd`.
Baseline: `main` at `d6bdd93`, binary `bench/bin/arc.base`.
Candidate: `perf/ppmd-enc` at `9d3ffb6`, binary identical to `/tmp/arc_vD`
(md5 `c54763ad2e835bb1b7cb254b411a618f`).

Harness: `bench/abba.py`, order A B B A in each round,
`perf stat -e cycles:u,instructions:u,branches:u,branch-misses:u,cache-misses:u`.
Corpus: `/dev/shm/pp/mixed.bin` (33,835,373 bytes).
Each arm: 6 rounds, 12 runs. Delta is candidate / baseline; negative is faster.
The per-round column is min / median / max of the per-round ratio (median of
the two candidate runs divided by the median of the two baseline runs); the
last column counts the rounds where the candidate is faster.

## `-m9 -nobitexact`

Command: `arc a -m9 -nobitexact out.arc mixed.bin`

| metric | main | branch | delta | per-round | faster |
|---|---:|---:|---:|---|---:|
| cycles:u | 65,009,069,880 | 63,963,450,680 | -1.6084% | 0.9769 / 0.9860 / 0.9884 | 6/6 |
| instructions:u | 67,137,984,048 | 64,413,039,812 | -4.0587% | 0.9594 / 0.9594 / 0.9594 | 6/6 |
| branches:u | 6,913,242,374 | 6,858,546,620 | -0.7912% | | |
| branch-misses:u | 215,248,282 | 215,034,616 | -0.0993% | | |
| cache-misses:u | 665,138,110 | 665,392,533 | +0.0383% | | |
| wall | 21 s | 21 s | -2.2328% | 0.9613 / 0.9839 / 0.9925 | 6/6 |

## `4x4:ppmd` multi-worker

Command: `arc a -mt4 -m4x4:b8m:ppmd:10:48m out.arc mixed.bin`
(4 workers, 5 chunks of 8 MB, 33.8 MB input; 14.9 s user / 7.0 s wall).

| metric | main | branch | delta | per-round | faster |
|---|---:|---:|---:|---|---:|
| cycles:u | 44,821,564,303 | 43,806,334,877 | -2.2650% | 0.9585 / 0.9692 / 1.0043 | 5/6 |
| instructions:u | 58,748,526,418 | 56,111,061,026 | -4.4894% | 0.9551 / 0.9551 / 0.9551 | 6/6 |
| branches:u | 5,649,011,006 | 5,594,606,967 | -0.9631% | | |
| branch-misses:u | 148,501,065 | 147,900,804 | -0.4042% | | |
| cache-misses:u | 295,182,794 | 293,125,897 | -0.6968% | | |
| wall | 7 s | 7 s | -0.3589% | 0.9678 / 1.0008 / 1.0176 | 3/6 |

The multi-threaded wall time is noisy; cycles and instructions are stable.
The single-thread direct profile `-mt1 -mppmd:10:48m` and the text profile
are recorded in the commit messages of `1857a75` and `9d3ffb6`.

## Rejected tracks

Measured this turn, then reverted:

- `low`/`range`/`SubRange` as `EncodeFile` locals (the `ariEncode*Local`
  helpers, `encNormalizeLocal` with locals, `ctx_encode*` taking a
  `SUBRANGE&`). Direct `-mt1 -mppmd:10:48m` vs `9d3ffb6`: cycles -0.77%
  (4/6), instructions -0.22% (6/6), wall -0.18% (4/6). 4x4 vs `9d3ffb6`:
  cycles +0.50% (1/6), instructions -0.23% (6/6), wall +2.30% (2/6).
  The instruction count drops, but cycles and wall are neutral or slower;
  rejected.
- 8 KB reciprocal table for the range divide (`ppmd_div_u32_tiny`,
  `scale < 1024`, fallback to `div`). Direct profile vs the locals build:
  cycles +0.31%, instructions +0.39% (0/6), branches +0.69%,
  branch-misses +2.09%; rejected. The hardware `div` is faster, as with
  the 512 KB table.

Earlier rejected tracks (recorded in the commit messages): `__builtin_clz`
normalization with bulk writes, the 512 KB reciprocal table, extra
prefetches, `__builtin_expect`, 2x unrolled escape loop, conditional-move
mask (+26% cycles), and hand-written inline asm (instructions +0.92%,
cycles -0.33%, wall +0.33%).

## Parity and decoder checks

- `./tests/test_bitexact.sh --verify`: 20 ok, 0 fail.
- `./tests/test_parity_067.sh`: 56 passed, 0 failed (includes both `tor`
  cases).
- `unarc` (Linux x86-64): 410,296 bytes, byte-identical to `main`.
- `libunarc.so` (Linux x86-64): 466,240 bytes, byte-identical to `main`.
- arm64 `unarc` / `libunarc.so`: 597,512 / 658,768 bytes, byte-identical.
- win64 `unarc.exe` / `unarc.dll`: same sizes as `main` (1,392,640 /
  872,960); the `.text` code sections are identical; the differences are
  the PE header timestamp/checksum (6 bytes in the exe) and, in the DLL,
  `.pdata` unwind metadata (5,981 bytes) and the `.edata` export
  timestamp (3 bytes).
- `dec/C_PPMD.o`: no encoder symbols.
