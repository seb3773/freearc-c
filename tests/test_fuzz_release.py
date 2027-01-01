#!/usr/bin/env python3
"""Seeded, reproducible codec-option and archive-mutation fuzzer for FreeArc-c.

Modes:
  --mode fast     (~10-15s) : targeted edge cases + small seeded sample (for test-fast / CI)
  --mode release  (~1-3m)   : broad codec grammar + targeted/random archive flips & truncations

Asserts: return codes are strictly in {0, 2} (never crash signal or timeout).
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile


CODECS = [
    "lzma", "tor", "grzip", "mm", "tta", "rep", "delta",
    "ppmd", "dict", "lzp", "srep", "bcj", "storing",
    "aes-256", "twofish-256", "serpent-256", "blowfish-256",
]

DETERMINISTIC_METHODS = [
    # LZMA edge cases
    "lzma:0", "lzma:d0", "lzma:d0b", "lzma:d4g", "lzma:d8g", "lzma:mc0", "lzma:mc50000",
    "lzma:mc-1", "lzma:mf=xyz", "lzma:a9", "lzma:lc9", "lzma:lp9", "lzma:pb9",
    "lzma:fb0", "lzma:fb1", "lzma:fb4", "lzma:fb274", "lzma:fb999", "lzma:h0", "lzma:h4g",
    # Tornado
    "tor:0", "tor:u0", "tor:7:l256:h1kb", "tor:7:l256:h2kb", "tor:b0", "tor:b0b",
    "tor:b4g", "tor:c99", "tor:m0", "tor:t0",
    # GRZip
    "grzip:0", "grzip:0b", "grzip:4g", "grzip:4096m", "grzip:8g", "grzip:32^",
    "grzip:8m:l32767", "grzip:8m:l0", "grzip:8m:h0", "grzip:8m:h99", "grzip:8k",
    # MM / TTA
    "mm:0", "mm:1000*100", "mm:d0", "mm:c0", "mm:r99", "mm:1*0", "mm:0*1",
    "tta:0", "tta:99", "tta:b0", "tta:r99",
    # REP / Delta / Dict / LZP / PPMD / SREP
    "rep:0", "rep:b0", "rep:b0b", "rep:b9", "rep:l0", "rep:s0", "rep:4g", "rep:c99", "rep:h99",
    "delta:0", "delta:4g", "delta:d0",
    "dict:0", "dict:0b", "dict:4g", "dict:b2g", "dict:p" + "9" * 120,
    "lzp:0", "lzp:0b", "lzp:4g", "lzp:b2g", "lzp:h99", "lzp:" + "9" * 120 + "%",
    "ppmd:0", "ppmd:99", "ppmd:10:0b", "ppmd:10:4g",
    "srep:bogus", "srep:m0", "srep:m99", "srep:mem0b", "srep:l0",
    # 4x4 & chain syntax
    "4x4:lzma:0", "4x4:t0:lzma:1m", "4x4:t9999:lzma:1m", "4x4:b0:lzma:1m",
    "4x4:b0b:lzma:1m", "4x4:b9:lzma:1m", "4x4:", "4x4:4x4:lzma:1m",
    "/", "//", "lzma:1m+", "+lzma:1m", "a++b", "lzma:" + "x" * 200,
    "lzma:1m:d1m:fb32:mc32", "", "   ",
]

PARAM_ATOMS = [
    "0", "1", "-1", "2", "4", "5", "8", "32", "274", "999999",
    "0b", "1b", "512b", "1k", "4g", "8g", "32^", "64^",
    "d0", "d4g", "b0", "b4g", "l0", "l32767", "h0", "h99", "c0", "c99",
    "t0", "t9999", "mc0", "mc50000", "fb1", "fb999", "lc9", "lp9", "pb9",
    "m0", "m99", "u0", "s0", "r0", "1000*100", "0%", "1000%", "bogus",
]


def run_cmd(cmd, timeout=5):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return r.returncode, (r.stdout + r.stderr).strip()[:180]
    except subprocess.TimeoutExpired:
        return "TIMEOUT", ""


def gen_random_methods(rng, count):
    out = []
    for _ in range(count):
        n_stages = rng.choice((1, 1, 1, 2))
        stages = []
        for _ in range(n_stages):
            c = rng.choice(CODECS)
            n_p = rng.randint(1, 3)
            toks = [rng.choice(PARAM_ATOMS) for _ in range(n_p)]
            s = c + ":" + ":".join(toks)
            if rng.random() < 0.2:
                s = f"4x4:{rng.choice(['', 't0:', 'b0:', 'b64k:', 't2:'])}{s}"
            stages.append(s)
        out.append("+".join(stages))
    return out


def fuzz_codec_parsers(arc, tmp, methods, timeout):
    inp = os.path.join(tmp, "fuzz_in.bin")
    with open(inp, "wb") as f:
        f.write(b"FreeArc-c parser fuzz sample!\n" * 1024 + os.urandom(4096))
    bad = []
    for i, m in enumerate(methods):
        out_arc = os.path.join(tmp, f"cm_{i}.arc")
        rc, msg = run_cmd([arc, "a", "-cfg-", "-y", f"-m{m}", out_arc, inp], timeout=timeout)
        if os.path.exists(out_arc):
            os.remove(out_arc)
        if rc not in (0, 2):
            bad.append(("codec", m, rc, msg))
    return bad


def make_seed_archives(arc, tmp):
    src = os.path.join(tmp, "seed_src")
    os.makedirs(src, exist_ok=True)
    open(os.path.join(src, "t.txt"), "wb").write(b"Seed archive text payload!\n" * 400)
    open(os.path.join(src, "r.bin"), "wb").write(os.urandom(16384))
    specs = [
        ("m3", ["-m3"], []),
        ("m9", ["-m9"], []),
        ("p", ["-m3", "-p", "pw1"], ["-p", "pw1"]),
        ("hp", ["-m3", "-hp", "pw2"], ["-p", "pw2"]),
        ("rr", ["-m3", "-rr5%"], []),
        ("srep", ["-msrep:m3:l512+lzma:1m"], []),
    ]
    built = []
    for name, cflags, rflags in specs:
        p = os.path.join(tmp, f"seed_{name}.arc")
        rc, msg = run_cmd([arc, "a", "-cfg-", "-y"] + cflags + [p, f"-dp{src}", "-r", "."], timeout=15)
        if rc != 0:
            raise RuntimeError(f"Failed to build seed archive {name}: rc={rc} {msg}")
        built.append((name, open(p, "rb").read(), rflags))
    return built


def fuzz_archive_mutations(unarc, tmp, seeds, rng, n_flips_per_seed, n_trunc_per_seed, timeout):
    bad = []
    tested = 0
    mut_path = os.path.join(tmp, "mut.arc")
    ext_dir = os.path.join(tmp, "mut_ext")
    for name, raw, rflags in seeds:
        L = len(raw)
        # Header, middle, and footer-focused offsets + random offsets
        offsets = set([0, 1, 3, 4, 8, L - 1, L - 4, L - 8, max(0, L - 32), max(0, L - 64)])
        while len(offsets) < n_flips_per_seed:
            offsets.add(rng.randrange(0, L))
        for off in sorted(offsets):
            b = bytearray(raw)
            mode = rng.randrange(4)
            if mode == 0:
                b[off] ^= 0x01
            elif mode == 1:
                b[off] ^= 0xFF
            elif mode == 2:
                b[off] = 0xFF
            else:
                b[off] = 0x00
            with open(mut_path, "wb") as f:
                f.write(b)
            for cmd in ("t", "lt"):
                rc, msg = run_cmd([unarc, cmd, "-ld64m"] + rflags + [mut_path], timeout=timeout)
                tested += 1
                if rc not in (0, 2):
                    bad.append(("flip", f"{name}@{off}:m{mode}:{cmd}", rc, msg))

        # Truncations
        cuts = set([0, 1, 3, 4, 16, L // 2, L - 1, max(0, L - 5)])
        while len(cuts) < n_trunc_per_seed:
            cuts.add(rng.randrange(0, L))
        for cut in sorted(cuts):
            with open(mut_path, "wb") as f:
                f.write(raw[:cut])
            rc, msg = run_cmd([unarc, "x", "-ld64m", "-y"] + rflags + [f"-dp{ext_dir}", mut_path], timeout=timeout)
            tested += 1
            if rc not in (0, 2):
                bad.append(("trunc", f"{name}[:{cut}]", rc, msg))

        # Trailing garbage
        with open(mut_path, "wb") as f:
            f.write(raw + rng.randbytes(64))
        rc, msg = run_cmd([unarc, "t", "-ld64m"] + rflags + [mut_path], timeout=timeout)
        tested += 1
        if rc not in (0, 2):
            bad.append(("trail", name, rc, msg))
    return tested, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("fast", "release"), default="fast")
    ap.add_argument("--seed", type=int, default=20270101)
    ap.add_argument("--arc", default=os.path.join(os.path.dirname(__file__), "..", "build", "linux", "arc"))
    ap.add_argument("--unarc", default=os.path.join(os.path.dirname(__file__), "..", "build", "linux", "unarc"))
    args = ap.parse_args()

    rng = random.Random(args.seed)
    arc = os.path.abspath(args.arc)
    unarc = os.path.abspath(args.unarc)
    is_rel = args.mode == "release"

    methods = list(DETERMINISTIC_METHODS)
    methods += gen_random_methods(rng, 250 if is_rel else 30)
    flips_per_seed = 40 if is_rel else 10
    trunc_per_seed = 16 if is_rel else 6
    timeout = 6 if is_rel else 5

    print(f"[fuzz] mode={args.mode} seed={args.seed} methods={len(methods)} flips/seed={flips_per_seed} trunc/seed={trunc_per_seed}")
    with tempfile.TemporaryDirectory(prefix="freearc_fuzz_") as tmp:
        bad_c = fuzz_codec_parsers(arc, tmp, methods, timeout)
        print(f"  Codec parser fuzz: {len(methods)} cases, {len(bad_c)} unexpected")
        seeds = make_seed_archives(arc, tmp)
        n_mut, bad_m = fuzz_archive_mutations(unarc, tmp, seeds, rng, flips_per_seed, trunc_per_seed, timeout)
        print(f"  Archive mutation fuzz: {n_mut} cases across {len(seeds)} seeds, {len(bad_m)} unexpected")

    bad = bad_c + bad_m
    if bad:
        for kind, target, rc, msg in bad[:30]:
            print(f"  [FAIL] {kind} {target}: rc={rc} {msg}")
        sys.exit(1)
    print(f"[fuzz] ALL PASS ({len(methods)} codec + {n_mut} mutation cases, 0 crashes/hangs)")


if __name__ == "__main__":
    main()

