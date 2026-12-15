#!/usr/bin/env python3
"""ABBA benchmark for the PPMd encoder: perf stat counters + wall time.

Runs A B B A per round, so slow drift (CPU frequency, background load) hits
both binaries equally. Reports median cycles / instructions / wall time and
the A->B ratio, plus a sign test on the per-round ratios.
"""
import argparse, os, statistics, subprocess, sys, time, json

EVENTS = ["cycles:u", "instructions:u", "branches:u", "branch-misses:u",
          "cache-misses:u"]


def run_once(binary, args, cwd, cpu=None):
    cmd = ["perf", "stat", "-x,", "-e", ",".join(EVENTS), "--", binary] + args
    if cpu is not None:
        cmd = ["taskset", "-c", str(cpu)] + cmd
    t0 = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    wall = time.perf_counter() - t0
    if p.returncode != 0:
        sys.stderr.write(p.stdout.decode(errors="replace") + p.stderr.decode(errors="replace"))
        raise SystemExit("run failed: %s" % " ".join(cmd))
    vals = {}
    for line in p.stderr.decode(errors="replace").splitlines():
        f = line.split(",")
        if len(f) >= 3 and f[2] in EVENTS:
            try:
                vals[f[2]] = int(f[0].replace(" ", ""))
            except ValueError:
                pass
    vals["wall"] = wall
    return vals


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("cand")
    ap.add_argument("--cwd", default="/dev/shm/pp")
    ap.add_argument("--args", default="-mt1 -mppmd:10:48m")
    ap.add_argument("--input", default="mixed.bin")
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--cpu", type=int, default=None)
    ap.add_argument("--label", default="")
    a = ap.parse_args()

    os.makedirs(a.cwd, exist_ok=True)
    out = os.path.join(a.cwd, "abba_out.arc")
    flags = a.args.split()

    def one(binary):
        if os.path.exists(out):
            os.remove(out)
        return run_once(binary, flags + [out, a.input], a.cwd, a.cpu)

    # warm-up (page cache, CPU frequency ramp)
    one(a.base); one(a.cand)

    A, B = [], []
    for r in range(a.rounds):
        for tag, binary in (("A", a.base), ("B", a.cand), ("B", a.cand), ("A", a.base)):
            v = one(binary)
            (A if tag == "A" else B).append(v)

    def med(seq, k):
        return statistics.median(x[k] for x in seq)

    print("=== ABBA %s  (%s)  rounds=%d  runs/arm=%d ===" % (a.label, a.args, a.rounds, len(A)))
    print("%-22s %16s %16s %10s" % ("metric", "base(A)", "cand(B)", "B/A"))
    for k in ["cycles:u", "instructions:u", "branches:u", "branch-misses:u",
              "cache-misses:u", "wall"]:
        if k not in A[0]: continue
        ma, mb = med(A, k), med(B, k)
        print("%-22s %16.0f %16.0f %9.4f%%" % (k, ma, mb, (mb / ma - 1.0) * 100.0))

    # per-round paired ratios (A and B are interleaved inside each round)
    for k in ["cycles:u", "instructions:u", "wall"]:
        ratios = []
        for r in range(a.rounds):
            ra = statistics.median(x[k] for x in A[2 * r:2 * r + 2])
            rb = statistics.median(x[k] for x in B[2 * r:2 * r + 2])
            ratios.append(rb / ra)
        wins = sum(1 for x in ratios if x < 1.0)
        print("  %-18s per-round ratio min=%.4f med=%.4f max=%.4f  B faster in %d/%d rounds"
              % (k, min(ratios), statistics.median(ratios), max(ratios), wins, len(ratios)))
    if os.path.exists(out):
        os.remove(out)


if __name__ == "__main__":
    main()
