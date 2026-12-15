# PPMd encoder ABBA results (`perf/ppmd-enc`)

Encoder commits: `1857a75` (escape loop mask) and `9d3ffb6` (normalization
with `low`/`range` in locals). The test harness is fixed at `4311efd`.
Baseline: `main` at `d6bdd93`, binary `bench/bin/arc.base`.
Candidate: `perf/ppmd-enc` at `9d3ffb6`, binary identical to `/tmp/arc_vD`
(md5 `c54763ad2e835bb1b7cb254b411a618f`).
The two tables below use these prebuilt binaries. The per-commit split
further down uses fresh worktree builds of `main`, `1857a75` and `9d3ffb6`;
read the note there before comparing the two sets of numbers.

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

## Per-commit split against `main`

Separate ABBA measurements of each encoder commit against `main`, with the
same harness (6 rounds, 12 runs/arm), corpus `/dev/shm/pp/mixed.bin` and
profiles. All three binaries were built fresh in separate worktrees with
`make -C src -j4 all`, so they share one compiler flag set and object set:

- `main` `d6bdd93`: md5 `97732b7b4eb8e82dcb8d2da24fefe0c8`
- `1857a75` (escape loop mask): md5 `c72275e1e1aca47b4e581a5ad099d7fd`
- `9d3ffb6` (normalization locals, total branch): md5
  `7e8452705bbd62923b22583fc3e50627`

Before timing, both commits produced archives byte-identical to `main` on
`-m9 -nobitexact` and on 4x4 (33,835,373-byte input; archives 16,998,940
and 16,717,057 bytes).

These numbers are not directly interchangeable with the two tables above,
which used the prebuilt `bench/bin/arc.base` and `/tmp/arc_vD` binaries.
The fresh worktrees rebuild all objects with one flag set, whereas the main
checkout has heterogeneous objects (for example `src/enc/C_4x4.o` is
212,968 bytes against 118,368 bytes in a fresh build). On `-m9`, fresh
`main` runs 2-3% below `arc.base` in cycles (63.0-63.6 G vs 65.0 G); on 4x4
the cycle difference is within +/-0.3% (44.7-45.0 G vs 44.8 G). Instruction
counts differ by 0.14% on `-m9` and 0.07% on 4x4, while the instruction
deltas agree to about 0.1 point (-4.06% vs -3.96% on `-m9`).

### `-m9 -nobitexact`: `1857a75` vs `main`

| metric | main | 1857a75 | delta | per-round | faster |
|---|---:|---:|---:|---|---:|
| cycles:u | 63,582,811,346 | 63,331,367,164 | -0.3955% | 0.9840 / 0.9945 / 1.0019 | 5/6 |
| instructions:u | 67,041,099,003 | 64,400,773,164 | -3.9384% | 0.9606 / 0.9606 / 0.9606 | 6/6 |
| branches:u | 6,921,834,640 | 6,921,836,038 | +0.0000% | | |
| branch-misses:u | 215,757,944 | 215,595,080 | -0.0755% | | |
| cache-misses:u | 668,895,682 | 668,277,862 | -0.0924% | | |
| wall | 21 s | 20 s | -0.3998% | 0.9622 / 0.9905 / 1.0095 | 4/6 |

### `-m9 -nobitexact`: `9d3ffb6` vs `main`

| metric | main | 9d3ffb6 | delta | per-round | faster |
|---|---:|---:|---:|---|---:|
| cycles:u | 62,963,396,031 | 62,560,573,070 | -0.6398% | 0.9761 / 0.9950 / 1.0174 | 4/6 |
| instructions:u | 67,041,105,274 | 64,383,024,226 | -3.9649% | 0.9604 / 0.9604 / 0.9604 | 6/6 |
| branches:u | 6,921,832,123 | 6,858,474,863 | -0.9153% | | |
| branch-misses:u | 215,602,014 | 214,710,839 | -0.4133% | | |
| cache-misses:u | 675,174,170 | 674,117,445 | -0.1565% | | |
| wall | 20 s | 20 s | -0.8826% | 0.9601 / 0.9977 / 1.0411 | 3/6 |

### `4x4:ppmd` multi-worker: `1857a75` vs `main`

| metric | main | 1857a75 | delta | per-round | faster |
|---|---:|---:|---:|---|---:|
| cycles:u | 44,688,432,602 | 43,467,241,898 | -2.7327% | 0.9689 / 0.9767 / 1.0017 | 5/6 |
| instructions:u | 58,786,806,894 | 56,144,663,762 | -4.4944% | 0.9551 / 0.9551 / 0.9551 | 6/6 |
| branches:u | 5,658,586,918 | 5,658,586,018 | -0.0000% | | |
| branch-misses:u | 148,472,733 | 149,168,029 | +0.4683% | | |
| cache-misses:u | 286,504,396 | 284,477,274 | -0.7075% | | |
| wall | 7 s | 7 s | -0.3340% | 0.8889 / 1.0074 / 1.0398 | 3/6 |

### `4x4:ppmd` multi-worker: `9d3ffb6` vs `main`

| metric | main | 9d3ffb6 | delta | per-round | faster |
|---|---:|---:|---:|---|---:|
| cycles:u | 44,956,387,445 | 44,216,633,555 | -1.6455% | 0.9652 / 0.9877 / 0.9999 | 6/6 |
| instructions:u | 58,786,803,246 | 56,111,042,812 | -4.5516% | 0.9545 / 0.9545 / 0.9545 | 6/6 |
| branches:u | 5,658,581,788 | 5,594,596,409 | -1.1308% | | |
| branch-misses:u | 148,790,752 | 147,645,316 | -0.7698% | | |
| cache-misses:u | 287,080,724 | 296,008,782 | +3.1099% | | |
| wall | 7 s | 7 s | +1.8378% | 0.9416 / 0.9921 / 1.0297 | 4/6 |

### Share of each commit

- Instructions are deterministic and give the clean split. On `-m9`,
  `1857a75` gives -3.94% and the full branch -3.96%: `1857a75` accounts for
  99.3% of the instruction reduction and `9d3ffb6` adds 0.03 point. On
  4x4, `1857a75` gives -4.49% and the full branch -4.55%: `1857a75`
  accounts for 98.7% and `9d3ffb6` adds 0.06 point.
- Branches come almost entirely from `9d3ffb6`: `1857a75` leaves them
  essentially unchanged (+1,398 and -900 branches, 0.0000% in both
  profiles), while `9d3ffb6` cuts them by 0.92% on `-m9` and 1.13% on 4x4.
- Cycles cannot be split cleanly from separate sessions: the `main`
  baseline itself moved by about 1% between sessions (63.58 G vs 62.96 G
  on `-m9`, 44.69 G vs 44.96 G on 4x4). Each separate run shows `1857a75`
  already faster than `main` (5/6 rounds on `-m9` and 4x4), and `9d3ffb6`
  also faster than `main` (4/6 on `-m9`, 6/6 on 4x4). The 4x4 cycle figures
  put `1857a75` ahead of the total branch, which supports that the session
  drift is larger than the incremental cycle effect of `9d3ffb6`; take the
  cycle column as an indication only.
- Wall time is noisy as in the first tables (on 4x4, `9d3ffb6` shows four
  faster rounds out of six but a positive ratio of medians).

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
