#!/usr/bin/env python3
"""
Portable Linux Benchmark & Verification Runner for FreeArc-c.

Features:
  - Interactive setup wizard (when run with no arguments) and full CLI flags
  - Works with Matt Mahoney 10 GB corpus (auto-detected or downloaded via curl + zpaq)
    OR any custom directory (--corpus-dir / --corpus-name with isolated reports & logs)
  - Benchmarks FreeArc-c Bit-Exact and -nobitexact across Full / Core / Quick presets
  - Verifies extraction via `unarc` CLI and optionally `libunarc.so` (`FreeArcExtract`
    and/or `unarc_run` via `unarc_lib_bench`)
  - Optional Wine legacy comparison when `wine` is installed and `legacy/` is present
  - Records wall time, CPU user/sys, average cores, peak RSS, incremental JSON + Markdown
"""

import argparse
import hashlib
import json
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

SCRIPT_VERSION = "1.0.0"
CORPUS_ZPAQ_URL = "https://mattmahoney.net/dc/10gb.zpaq"
CORPUS_ZPAQ_EXPECTED_BYTES = 3701584921


def format_duration(seconds: float) -> str:
    if seconds < 0:
        return "00:00"
    total = int(round(seconds))
    h, rem = divmod(total, 3600)
    m, s = divmod(rem, 60)
    if h > 0:
        return f"{h:02d}h{m:02d}m{s:02d}s"
    return f"{m:02d}m{s:02d}s"


def format_bytes(num_bytes: int) -> str:
    if num_bytes >= 1024 ** 3:
        return f"{num_bytes / (1024 ** 3):.2f} GiB"
    if num_bytes >= 1024 ** 2:
        return f"{num_bytes / (1024 ** 2):.2f} MiB"
    if num_bytes >= 1024:
        return f"{num_bytes / 1024:.1f} KiB"
    return f"{num_bytes} B"


def sanitize_corpus_tag(raw: str) -> str:
    if not raw:
        return ""
    clean = re.sub(r"[^A-Za-z0-9_-]+", "-", raw.strip())
    clean = re.sub(r"-{2,}", "-", clean).strip("-_")
    if len(clean) > 40:
        clean = clean[:40].strip("-_")
    return clean or "custom"


def resolve_effective_corpus_tag(explicit_name: str, dir_path: str) -> str:
    if explicit_name and explicit_name.strip():
        t = sanitize_corpus_tag(explicit_name)
        if re.match(r"^(?:10gb|mm_?10gb|default)$", t, re.I):
            return ""
        return t
    if dir_path and dir_path.strip():
        leaf = os.path.basename(os.path.normpath(dir_path))
        if re.match(r"^(?:10gb|mm_?10gb)$", leaf, re.I):
            return ""
        return sanitize_corpus_tag(leaf)
    return ""


def compact_cpu_tag(cpu_name: str) -> str:
    s = re.sub(r"\(R\)|\(TM\)|\bCPU\b|\bProcessor\b", "", cpu_name or "")
    s = re.sub(r"(with\s+Radeon.*$|w/\s*Radeon.*$|@.*$)", "", s)
    s = re.sub(r"\s+", " ", s).strip()
    m = re.search(r"Core\s+Ultra\s+(\d)\s+([0-9A-Za-z-]+)", s, re.I)
    if m:
        return f"Ultra{m.group(1)}-{m.group(2)}"
    m = re.search(r"\b(i[3579]-\d{4,5}[A-Za-z0-9]*)\b", s, re.I)
    if m:
        return m.group(1)
    m = re.search(r"\bRyzen\s+(\d)\s+(?:PRO\s+)?([0-9A-Za-z]+)", s, re.I)
    if m:
        return f"R{m.group(1)}-{m.group(2)}"
    m = re.search(r"\bEPYC\s+([0-9A-Za-z]+)", s, re.I)
    if m:
        return f"EPYC-{m.group(1)}"
    clean = re.sub(r"[^A-Za-z0-9-]+", "-", s)
    clean = re.sub(r"-{2,}", "-", clean).strip("-")
    return (clean[:18].strip("-")) or "CPU"


def get_machine_info(work_dir: str) -> dict:
    cpu_model = platform.processor() or platform.machine()
    avx2 = False
    l3_kb = 0
    phys_cores = set()
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8", errors="replace") as f:
            txt = f.read()
        m = re.search(r"^model name\s*:\s*(.+)$", txt, re.M)
        if m:
            cpu_model = re.sub(r"\s+", " ", m.group(1)).strip()
        flags_m = re.search(r"^flags\s*:\s*(.+)$", txt, re.M)
        if flags_m and "avx2" in flags_m.group(1).split():
            avx2 = True
        cs_m = re.search(r"^cache size\s*:\s*(\d+)\s*KB", txt, re.M | re.I)
        if cs_m:
            l3_kb = int(cs_m.group(1))
        for blk in txt.strip().split("\n\n"):
            pm = re.search(r"^physical id\s*:\s*(\d+)", blk, re.M)
            cm = re.search(r"^core id\s*:\s*(\d+)", blk, re.M)
            if pm and cm:
                phys_cores.add((pm.group(1), cm.group(1)))
    except OSError:
        pass

    logical_threads = os.cpu_count() or 1
    physical_cores = len(phys_cores) if phys_cores else max(1, logical_threads // 2)

    ram_total_kb = 0
    ram_avail_kb = 0
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    ram_total_kb = int(line.split()[1])
                elif line.startswith("MemAvailable:"):
                    ram_avail_kb = int(line.split()[1])
    except OSError:
        pass

    ram_total_gib = round(ram_total_kb * 1024 / (1024 ** 3), 2)
    ram_avail_gib = round(ram_avail_kb * 1024 / (1024 ** 3), 2)
    ram_round_g = max(1, int(round(ram_total_kb * 1024 / (1024 ** 3))))

    cpu_tag = compact_cpu_tag(cpu_model)
    machine_id = re.sub(
        r"[^A-Za-z0-9_-]+", "-", f"{cpu_tag}-{physical_cores}C{logical_threads}T-{ram_round_g}G"
    )

    fs_type = "unknown"
    fs_free_gib = None
    try:
        st = os.statvfs(work_dir if os.path.exists(work_dir) else ".")
        fs_free_gib = round((st.f_bavail * st.f_frsize) / (1024 ** 3), 2)
        df_out = subprocess.check_output(
            ["df", "-T", work_dir if os.path.exists(work_dir) else "."],
            text=True,
            stderr=subprocess.DEVNULL,
        ).splitlines()
        if len(df_out) >= 2:
            fs_type = df_out[1].split()[1]
    except Exception:
        pass

    return {
        "machine_id": machine_id,
        "hostname": platform.node(),
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "script_version": SCRIPT_VERSION,
        "os_caption": platform.platform(),
        "cpu_arch": platform.machine(),
        "cpu_name": cpu_model,
        "cpu_physical_cores": physical_cores,
        "cpu_logical_threads": logical_threads,
        "cpu_l3_cache_kb": l3_kb,
        "avx2_supported": avx2,
        "ram_total_gib": ram_total_gib,
        "ram_free_start_gib": ram_avail_gib,
        "work_filesystem": fs_type,
        "work_free_start_gib": fs_free_gib,
    }


def get_binary_meta(path: str):
    if not path or not os.path.isfile(path):
        return None
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    digest = h.hexdigest().lower()
    return {
        "path": os.path.abspath(path),
        "bytes": os.path.getsize(path),
        "sha256": digest,
        "sha256_short": digest[:12],
    }


def find_existing_file(filename: str, dirs: list):
    for d in dirs:
        if not d:
            continue
        p = os.path.join(d, filename)
        if os.path.isfile(p):
            return os.path.abspath(p)
    return None


def find_binary_pair(explicit_dir: str, candidates: list, arc_name: str, unarc_name: str):
    dirs = []
    if explicit_dir and explicit_dir.strip():
        dirs.append(explicit_dir.strip())
    dirs.extend(candidates)
    for d in dirs:
        if not d or not os.path.isdir(d):
            continue
        a = os.path.join(d, arc_name)
        u = os.path.join(d, unarc_name)
        if os.path.isfile(a) and os.path.isfile(u):
            return {
                "dir": os.path.abspath(d),
                "arc": os.path.abspath(a),
                "unarc": os.path.abspath(u),
            }
    return None


def get_tree_stats(root_dir: str):
    if not os.path.isdir(root_dir):
        return 0, 0
    count = 0
    total = 0
    stack = [root_dir]
    while stack:
        cur = stack.pop()
        try:
            with os.scandir(cur) as it:
                for entry in it:
                    if entry.is_symlink():
                        continue
                    if entry.is_dir(follow_symlinks=False):
                        stack.append(entry.path)
                    elif entry.is_file(follow_symlinks=False):
                        count += 1
                        total += entry.stat(follow_symlinks=False).st_size
        except OSError as e:
            print(f"[WARN] Scanning {cur}: {e}", file=sys.stderr)
    return count, total


def clear_dir_contents(path: str):
    if os.path.exists(path):
        shutil.rmtree(path, ignore_errors=True)
    os.makedirs(path, exist_ok=True)


def read_proc_rss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            txt = f.read()
        for key in ("VmHWM:", "VmRSS:"):
            m = re.search(rf"^{key}\s+(\d+)\s+kB", txt, re.M)
            if m:
                return int(m.group(1))
    except OSError:
        pass
    return 0


def measure_process(
    cmd: list,
    cwd: str,
    stdout_log: str,
    stderr_log: str,
    label: str,
    logical_threads: int,
    env: dict = None,
) -> dict:
    os.makedirs(os.path.dirname(stdout_log), exist_ok=True)
    t0 = time.perf_counter()
    peak_kb = 0
    last_hb = t0

    with open(stdout_log, "wb") as fout, open(stderr_log, "wb") as ferr:
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            stdout=fout,
            stderr=ferr,
            env=env,
        )
        while True:
            wpid, status, rusage = os.wait4(proc.pid, os.WNOHANG)
            if wpid == proc.pid:
                break
            cur_kb = read_proc_rss_kb(proc.pid)
            if cur_kb > peak_kb:
                peak_kb = cur_kb
            now = time.perf_counter()
            if now - last_hb >= 10.0:
                print(
                    f"     [... {label}] {now - t0:6.1f}s | PeakRSS={peak_kb / 1024:.0f} MiB",
                    flush=True,
                )
                last_hb = now
            time.sleep(0.01 if (now - t0) < 0.5 else 0.10)

    wall_sec = max(0.001, time.perf_counter() - t0)
    if os.WIFEXITED(status):
        exit_code = os.WEXITSTATUS(status)
    elif os.WIFSIGNALED(status):
        exit_code = -os.WTERMSIG(status)
    else:
        exit_code = -999

    proc.returncode = exit_code
    user_cpu = float(rusage.ru_utime)
    kern_cpu = float(rusage.ru_stime)
    cpu_sec = user_cpu + kern_cpu
    max_rss_kb = max(peak_kb, int(rusage.ru_maxrss))
    avg_cores = cpu_sec / wall_sec
    avg_cpu_pct = 100.0 * avg_cores / max(1, logical_threads)

    err_tail = None
    if exit_code != 0:
        lines = []
        for lp in (stdout_log, stderr_log):
            try:
                with open(lp, "r", encoding="utf-8", errors="replace") as lf:
                    lines.extend([ln.strip() for ln in lf if ln.strip()])
            except OSError:
                pass
        if lines:
            err_tail = lines[-25:]

    return {
        "exit_code": int(exit_code),
        "wall_sec": round(wall_sec, 3),
        "cpu_sec": round(cpu_sec, 3),
        "user_cpu_sec": round(user_cpu, 3),
        "kernel_cpu_sec": round(kern_cpu, 3),
        "avg_cores": round(avg_cores, 3),
        "avg_cpu_pct": round(avg_cpu_pct, 1),
        "peak_rss_mib": round(max_rss_kb / 1024.0, 1),
        "command_args": " ".join(shlex.quote(x) for x in cmd),
        "error_tail": err_tail,
    }


def download_file(url: str, dest_path: str):
    curl = shutil.which("curl")
    if curl:
        print(f"[DL] Downloading {url} -> {dest_path} (curl)...")
        rc = subprocess.call([curl, "-fL", "--retry", "5", "--retry-delay", "5", "-C", "-", "-o", dest_path, url])
        if rc == 0 and os.path.isfile(dest_path):
            return
    import urllib.request

    print(f"[DL] Downloading {url} -> {dest_path} (urllib)...")
    urllib.request.urlretrieve(url, dest_path)


def to_wine_path(wine_bin: str, unix_path: str, env: dict) -> str:
    wp = shutil.which("winepath")
    if wp:
        try:
            out = subprocess.check_output([wp, "-w", unix_path], env=env, text=True, stderr=subprocess.DEVNULL).strip()
            if out:
                return out
        except Exception:
            pass
    return "Z:" + os.path.abspath(unix_path).replace("/", "\\")


def ensure_10gb_corpus(
    script_dir: Path,
    work_dir: Path,
    download_dir: Path,
    delete_zpaq: bool,
    free_gib,
) -> str:
    candidates = [
        script_dir / "mm_10gb",
        script_dir / "10gb",
        script_dir / "corpus",
        work_dir / "corpus",
    ]
    for c in candidates:
        if not c.is_dir():
            continue
        sub10 = c / "10gb"
        resolved = str(sub10 if sub10.is_dir() else c)
        fc, tb = get_tree_stats(resolved)
        if fc >= 79000 and tb >= 9_900_000_000:
            print(f"[CORPUS] Local 10 GB corpus detected: {fc:,} files, {tb:,} bytes ({resolved})")
            return resolved

    zpaq_bin = shutil.which("zpaq")
    if not zpaq_bin:
        raise RuntimeError(
            "10 GB corpus not found locally and `zpaq` is not installed. "
            "Install `zpaq` (`sudo apt install zpaq`) or pass `--corpus-dir <path>`."
        )
    if free_gib is not None and free_gib < 30:
        print(f"[WARN] Low free space ({free_gib} GiB). Recommended >= 30 GiB for 10gb.zpaq benchmark.")

    zpaq_local = script_dir / "10gb.zpaq"
    zpaq_arc = zpaq_local if zpaq_local.is_file() else (download_dir / "10gb.zpaq")
    need_dl = True
    if zpaq_arc.is_file() and zpaq_arc.stat().st_size == CORPUS_ZPAQ_EXPECTED_BYTES:
        print(f"[CORPUS] Local 10gb.zpaq verified ({zpaq_arc.stat().st_size:,} bytes).")
        need_dl = False
    if need_dl:
        download_file(CORPUS_ZPAQ_URL, str(zpaq_arc))

    corpus_raw = work_dir / "corpus"
    clear_dir_contents(str(corpus_raw))
    print(f"[CORPUS] Extracting {zpaq_arc} into {corpus_raw}...")
    t0 = time.perf_counter()
    rc = subprocess.call(
        [zpaq_bin, "x", str(zpaq_arc), f"-threads{max(1, os.cpu_count() or 1)}"],
        cwd=str(corpus_raw),
    )
    if rc != 0:
        raise RuntimeError(f"zpaq extraction failed with exit code {rc}")
    print(f"[CORPUS] Extracted in {format_duration(time.perf_counter() - t0)}.")

    if delete_zpaq and zpaq_arc != zpaq_local and zpaq_arc.is_file():
        zpaq_arc.unlink()
    sub10 = corpus_raw / "10gb"
    return str(sub10 if sub10.is_dir() else corpus_raw)


def parse_args():
    p = argparse.ArgumentParser(description="Portable Linux Benchmark Matrix for FreeArc-c")
    p.add_argument("--work-dir", default="", help="Working directory for logs/reports/extract/tmp")
    p.add_argument("--corpus-dir", default="", help="Custom corpus directory (default: Matt Mahoney 10 GB)")
    p.add_argument("--corpus-name", default="", help="Corpus tag used in report filenames and logs/")
    p.add_argument("--modern-dir", default="", help="Directory containing Linux arc and unarc")
    p.add_argument("--legacy-dir", default="", help="Directory containing Wine FreeArc 0.67 binaries")
    p.add_argument("--preset", choices=["Full", "Core", "Quick", "Custom"], default="Full")
    p.add_argument("--custom-args", default="", help="Custom arc compression flags (e.g. '-m5 -dsgerpn' or '-msrep+lzma')")
    p.add_argument("--profiles", default="", help="Comma-separated profiles or custom arg strings")
    p.add_argument("--engines", default="bitexact,nobitexact", help="Comma-separated: bitexact,nobitexact,legacy")
    p.add_argument("--order", choices=["ByProfile", "ByEngine"], default="ByProfile")
    p.add_argument("--threads", type=int, default=0, help="Thread limit (-mtN); 0 = auto")
    p.add_argument(
        "--test-lib",
        choices=["None", "FreeArcExtract", "Modern", "Both"],
        default="None",
        help="Also test libunarc.so extraction via unarc_lib_bench",
    )
    p.add_argument("--with-wine-legacy", action="store_true", help="Include FreeArc 0.67 via Wine (requires wine)")
    p.add_argument("--resume", action="store_true", help="Resume missing/failed runs from JSON checkpoint")
    p.add_argument("--reuse-legacy", action="store_true", help="Keep frozen legacy_* runs and retest modern")
    p.add_argument("--delete-zpaq", action="store_true", help="Delete downloaded 10gb.zpaq after extract")
    p.add_argument("--keep-failed-archives", action="store_true")
    p.add_argument("--non-interactive", action="store_true")
    # Preserve flag-like values starting with '-' (e.g. --custom-args "-msrep+lzma").
    raw_argv = list(sys.argv[1:])
    norm_argv = []
    i = 0
    while i < len(raw_argv):
        tok = raw_argv[i]
        if tok in ("--custom-args", "--profiles") and (i + 1) < len(raw_argv):
            norm_argv.append(f"{tok}={raw_argv[i + 1]}")
            i += 2
            continue
        norm_argv.append(tok)
        i += 1
    return p.parse_args(norm_argv)


def main() -> int:
    args = parse_args()
    script_dir = Path(__file__).resolve().parent
    repo_root = script_dir.parent

    modern_candidates = [
        str(script_dir / "modern"),
        str(repo_root / "build" / "linux"),
        str(script_dir),
    ]
    legacy_candidates = [
        str(script_dir / "legacy"),
        str(repo_root / "research_bin" / "FreeArc" / "bin"),
        str(repo_root / "research_bin" / "FreeArc" / "Addons" / "Unarc-DLL"),
        str(repo_root / "bench"),
        str(script_dir),
    ]

    machine_probe = get_machine_info(args.work_dir or str(script_dir))
    machine_id = machine_probe["machine_id"]

    work_dir = args.work_dir
    corpus_dir = args.corpus_dir
    corpus_name = args.corpus_name
    modern_dir = args.modern_dir
    legacy_dir = args.legacy_dir
    preset = args.preset
    custom_args = args.custom_args.strip()
    order = args.order
    threads = args.threads
    test_lib = args.test_lib
    with_wine_legacy = args.with_wine_legacy
    resume = args.resume
    reuse_legacy = args.reuse_legacy
    delete_zpaq = args.delete_zpaq
    keep_failed = args.keep_failed_archives
    backup_old = False

    engines = [e.strip() for e in args.engines.split(",") if e.strip()]
    profiles = [p.strip() for p in args.profiles.split(",") if p.strip()] if args.profiles else []

    wine_bin = shutil.which("wine")

    if len(sys.argv) == 1 and not args.non_interactive:
        print("=" * 88)
        print(f" FreeArc-c Linux Benchmark - Interactive Setup (v{SCRIPT_VERSION})")
        print("=" * 88)
        print(" Tip: Press [Enter] at any prompt to keep the default value shown in brackets.\n")

        def_work = str(script_dir / "linux_bench_work")
        in_work = input(f"1) Working directory [{def_work}]: ").strip()
        work_dir = in_work or def_work

        det_10g = None
        det_custom = None
        for c in (script_dir / "mm_10gb", script_dir / "10gb", script_dir / "corpus", Path(work_dir) / "corpus"):
            if not c.is_dir():
                continue
            sub10 = c / "10gb"
            probe = sub10 if sub10.is_dir() else c
            if re.match(r"^(?:mm_10gb|10gb)$", c.name, re.I) or sub10.is_dir():
                det_10g = str(probe)
                break
            fc = 0
            for _, _, files in os.walk(probe):
                fc += len(files)
                if fc >= 79000:
                    break
            if fc >= 79000:
                det_10g = str(probe)
                break
            if fc > 0 and det_custom is None:
                det_custom = str(probe)

        if det_custom and not det_10g:
            print(f"   Corpus choices: [1] Detected local folder ({det_custom})  [2] Matt Mahoney 10 GB  [3] Other folder")
            c_mode = input("2) Select corpus source [1]: ").strip()
            if c_mode == "2":
                corpus_dir = ""
            elif c_mode == "3":
                corpus_dir = input("   Enter custom corpus folder path: ").strip().strip('"')
            else:
                corpus_dir = det_custom
        else:
            c_hint = f"auto: Matt Mahoney 10 GB ({det_10g})" if det_10g else "auto: download 10gb.zpaq ~3.45 GiB"
            in_c = input(f"2) Corpus folder path (Enter={c_hint}, or custom folder): ").strip().strip('"')
            if in_c:
                corpus_dir = in_c

        wiz_tag = resolve_effective_corpus_tag(corpus_name, corpus_dir)
        if corpus_dir:
            def_tag = wiz_tag or "10gb"
            in_tag = input(f"   -> Corpus tag for reports/logs [{def_tag}]: ").strip()
            if in_tag:
                corpus_name = in_tag
                wiz_tag = resolve_effective_corpus_tag(corpus_name, corpus_dir)

        det_mod = find_binary_pair("", modern_candidates, "arc", "unarc")
        m_hint = det_mod["dir"] if det_mod else "NOT FOUND - enter folder with arc & unarc"
        in_mod = input(f"3) FreeArc-c Linux binaries folder [{m_hint}]: ").strip().strip('"')
        if in_mod:
            modern_dir = in_mod

        wiz_mod_dir = modern_dir or (det_mod["dir"] if det_mod else "")
        has_lib = (
            find_existing_file("libunarc.so", [wiz_mod_dir] + modern_candidates) is not None
            and find_existing_file("unarc_lib_bench", [wiz_mod_dir] + modern_candidates + [str(repo_root / "bench")]) is not None
        )
        if has_lib:
            print("   libunarc.so tests (on top of unarc CLI): [1] No  [2] FreeArcExtract (legacy ABI)  [3] unarc_run (modern API)  [4] Both")
            in_lib = input("4) Also benchmark extraction with libunarc.so? [1]: ").strip()
            test_lib = {"2": "FreeArcExtract", "3": "Modern", "4": "Both"}.get(in_lib, "None")

        det_leg = find_binary_pair("", legacy_candidates, "Arc.exe", "unarc.exe")
        if wine_bin and det_leg:
            in_w = input(f"5) `wine` & legacy 0.67 detected ({det_leg['dir']}). Include Wine legacy comparison? [y/N]: ").strip()
            if in_w.lower().startswith("y"):
                with_wine_legacy = True
                if "legacy" not in engines:
                    engines = ["legacy"] + engines

        print("   Presets: [1] Full (m1..m9 + mex1..mex9)  [2] Core (m1..m9)  [3] Quick (m1,m3,m5,m9,mex9)  [4] Custom (custom CLI flags)")
        in_pre = input("6) Select preset [1]: ").strip()
        if in_pre == "4":
            preset = "Custom"
            in_cust = input("   6b) Custom arc flags (e.g. -m5 -dsgerpn or -msrep+lzma) [-m5]: ").strip()
            custom_args = in_cust or "-m5"
            if with_wine_legacy:
                print("   Engines: [1] All (legacy, bitexact, nobitexact)  [2] legacy vs bitexact  [3] modern only  [4] bitexact only")
                in_eng = input("   6c) Select engines [1]: ").strip()
                if in_eng == "2":
                    engines = ["legacy", "bitexact"]
                elif in_eng == "3":
                    engines = ["bitexact", "nobitexact"]
                    with_wine_legacy = False
                elif in_eng == "4":
                    engines = ["bitexact"]
                    with_wine_legacy = False
            else:
                print("   Engines: [1] bitexact + nobitexact  [2] bitexact only  [3] nobitexact only")
                in_eng = input("   6c) Select engines [1]: ").strip()
                if in_eng == "2":
                    engines = ["bitexact"]
                elif in_eng == "3":
                    engines = ["nobitexact"]
        else:
            preset = {"2": "Core", "3": "Quick"}.get(in_pre, "Full")

        print("   Order:   [1] ByProfile  [2] ByEngine")
        in_ord = input("7) Select execution order [1]: ").strip()
        order = "ByEngine" if in_ord == "2" else "ByProfile"

        in_thr = input("8) Thread limit (-mtN) [Enter = auto all cores]: ").strip()
        if in_thr.isdigit():
            threads = int(in_thr)

        rep_tmp = Path(work_dir).resolve() / "reports"
        wiz_suffix = "_custom" if preset == "Custom" else ""
        chk = rep_tmp / (
            f"bench_results_{machine_id}_{wiz_tag}{wiz_suffix}.json"
            if wiz_tag
            else f"bench_results_{machine_id}{wiz_suffix}.json"
        )
        if chk.is_file():
            print(f"9) Existing checkpoint found: {chk}")
            print("   [1] Resume missing/failed  [2] Reuse legacy & retest modern only  [3] Fresh run (backup old JSON)")
            in_m = input("   Select checkpoint mode [1]: ").strip()
            if in_m == "2":
                reuse_legacy = True
            elif in_m == "3":
                backup_old = True
            else:
                resume = True

        if not corpus_dir and not det_10g:
            in_dz = input("10) Delete downloaded 10gb.zpaq after extraction? [y/N]: ").strip()
            delete_zpaq = in_dz.lower().startswith("y")

        in_kf = input("11) Keep .arc file ONLY when a test fails? [y/N]: ").strip()
        keep_failed = in_kf.lower().startswith("y")
        print("")
        input("Configuration ready. Press [Enter] to start benchmark (or Ctrl+C to abort)...")

    if not work_dir:
        work_dir = str(script_dir / "linux_bench_work")
    work_path = Path(work_dir).resolve()
    corpus_tag = resolve_effective_corpus_tag(corpus_name, corpus_dir)
    corpus_label = corpus_tag or "Matt Mahoney 10 GB"

    download_dir = work_path / "downloads"
    extract_dir = work_path / "extract"
    arc_tmp_dir = work_path / "tmp"
    archives_dir = work_path / "archives"
    logs_dir = work_path / "logs" / corpus_tag if corpus_tag else (work_path / "logs")
    reports_dir = work_path / "reports"
    wine_prefix_dir = work_path / "wineprefix"

    for d in (work_path, download_dir, extract_dir, arc_tmp_dir, archives_dir, logs_dir, reports_dir):
        d.mkdir(parents=True, exist_ok=True)

    report_suffix = "_custom" if (custom_args or preset == "Custom") else ""
    if corpus_tag:
        json_report_path = reports_dir / f"bench_results_{machine_id}_{corpus_tag}{report_suffix}.json"
        md_report_path = reports_dir / f"bench_report_{machine_id}_{corpus_tag}{report_suffix}.md"
    else:
        json_report_path = reports_dir / f"bench_results_{machine_id}{report_suffix}.json"
        md_report_path = reports_dir / f"bench_report_{machine_id}{report_suffix}.md"

    modern_bins = find_binary_pair(modern_dir, modern_candidates, "arc", "unarc")
    if not modern_bins:
        raise RuntimeError("Linux FreeArc-c binaries (arc, unarc) not found. Pass --modern-dir or run `make`.")

    lib_search_dirs = [modern_bins["dir"]] + modern_candidates + [str(repo_root / "bench")]
    modern_so_path = find_existing_file("libunarc.so", lib_search_dirs)
    modern_lib_bench = find_existing_file("unarc_lib_bench", lib_search_dirs)
    run_lib_legacy_abi = test_lib in ("FreeArcExtract", "Both")
    run_lib_modern_api = test_lib in ("Modern", "Both")
    if test_lib != "None" and (not modern_so_path or not modern_lib_bench):
        raise RuntimeError(f"libunarc.so or unarc_lib_bench not found for --test-lib {test_lib}.")

    legacy_bins = None
    legacy_dll_path = None
    legacy_dll_bench32 = None
    wine_env = None
    if with_wine_legacy or ("legacy" in engines):
        if not wine_bin:
            if with_wine_legacy:
                raise RuntimeError("--with-wine-legacy requested, but `wine` is not installed.")
            engines = [e for e in engines if e != "legacy"]
        else:
            legacy_bins = find_binary_pair(legacy_dir, legacy_candidates, "Arc.exe", "unarc.exe")
            if not legacy_bins:
                if with_wine_legacy:
                    raise RuntimeError("--with-wine-legacy requested, but FreeArc 0.67 Arc.exe/unarc.exe not found.")
                engines = [e for e in engines if e != "legacy"]
            else:
                wine_env = os.environ.copy()
                wine_env["WINEPREFIX"] = str(wine_prefix_dir)
                wine_env["WINEDEBUG"] = "-all"
                if not wine_prefix_dir.exists():
                    wine_prefix_dir.mkdir(parents=True, exist_ok=True)
                    print("[WINE] Initializing isolated Wine prefix...")
                    subprocess.run([wine_bin, "wineboot", "--init"], env=wine_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                leg_dll_dirs = [legacy_bins["dir"]] + legacy_candidates
                legacy_dll_path = find_existing_file("unarc.dll", leg_dll_dirs)
                legacy_dll_bench32 = find_existing_file("unarc_dll_bench32.exe", leg_dll_dirs)

    if not engines:
        raise RuntimeError("No engines selected.")

    machine = get_machine_info(str(work_path))
    binaries_meta = {
        "modern_dir": modern_bins["dir"],
        "legacy_dir": legacy_bins["dir"] if legacy_bins else None,
        "modern_arc": get_binary_meta(modern_bins["arc"]),
        "modern_unarc": get_binary_meta(modern_bins["unarc"]),
        "modern_libunarc_so": get_binary_meta(modern_so_path),
        "modern_lib_bench": get_binary_meta(modern_lib_bench),
        "legacy_arc": get_binary_meta(legacy_bins["arc"]) if legacy_bins else None,
        "legacy_unarc": get_binary_meta(legacy_bins["unarc"]) if legacy_bins else None,
        "legacy_unarc_dll": get_binary_meta(legacy_dll_path),
        "legacy_dll_bench32": get_binary_meta(legacy_dll_bench32),
    }

    print("=" * 88)
    print(f" FreeArc-c Linux Benchmark Matrix v{SCRIPT_VERSION}")
    print("=" * 88)
    print(f" Host        : {machine['hostname']} | ID={machine_id} | {machine['os_caption']}")
    print(f" Corpus      : {corpus_label} | Logs={logs_dir}")
    print(f" CPU         : {machine['cpu_name']} ({machine['cpu_physical_cores']}C / {machine['cpu_logical_threads']}T, AVX2={machine['avx2_supported']})")
    print(f" RAM         : {machine['ram_total_gib']} GiB total ({machine['ram_free_start_gib']} GiB avail)")
    print(f" Modern bins : {modern_bins['dir']} (arc sha={binaries_meta['modern_arc']['sha256_short']}, unarc sha={binaries_meta['modern_unarc']['sha256_short']})")
    if test_lib != "None":
        print(f" Lib bench   : Mode={test_lib} | so sha={binaries_meta['modern_libunarc_so']['sha256_short']}")
    print(f" Wine legacy : {legacy_bins['dir'] if legacy_bins else '<OFF>'}")
    print(f" JSON Report : {json_report_path}")

    if not corpus_dir:
        corpus_dir = ensure_10gb_corpus(script_dir, work_path, download_dir, delete_zpaq, machine["work_free_start_gib"])
    else:
        corpus_dir = os.path.abspath(corpus_dir)
        if not os.path.isdir(corpus_dir):
            raise RuntimeError(f"Specified corpus directory does not exist: {corpus_dir}")

    corpus_files, corpus_bytes = get_tree_stats(corpus_dir)
    if corpus_files == 0 or corpus_bytes == 0:
        raise RuntimeError(f"Corpus directory '{corpus_dir}' is empty!")
    print(f"[CORPUS] Active dataset ({corpus_label}): {corpus_dir} | {corpus_files:,} files | {corpus_bytes:,} bytes ({format_bytes(corpus_bytes)})")

    def parse_profile_spec(raw: str) -> dict:
        try:
            tokens = shlex.split(raw.strip())
        except ValueError:
            tokens = raw.strip().split()
        if not tokens:
            raise RuntimeError("Empty profile/custom command specification.")
        m = re.match(r"^-?([A-Za-z0-9]+)$", tokens[0]) if len(tokens) == 1 else None
        if m:
            clean_key = m.group(1)
            return {"key": clean_key, "display": f"-{clean_key}", "tokens": [f"-{clean_key}"]}
        if not tokens[0].startswith("-"):
            tokens[0] = "-" + tokens[0]
        display = " ".join(shlex.quote(t) if re.search(r"\s", t) else t for t in tokens)
        h6 = hashlib.sha256(display.encode("utf-8")).hexdigest()[:6]
        slug = re.sub(r"_+", "_", re.sub(r"[^A-Za-z0-9_-]+", "_", display.lstrip("-"))).strip("_")[:40].rstrip("_")
        key = f"custom_{slug}_{h6}" if slug else f"custom_{h6}"
        return {"key": key, "display": display, "tokens": tokens}

    if custom_args:
        preset = "Custom"
        profiles = [custom_args]

    if not profiles:
        if preset == "Full":
            profiles = [f"m{i}" for i in range(1, 10)] + [f"mex{i}" for i in range(1, 10)]
        elif preset == "Core":
            profiles = [f"m{i}" for i in range(1, 10)]
        elif preset == "Quick":
            profiles = ["m1", "m3", "m5", "m9", "mex9"]
        else:
            raise RuntimeError("Preset 'Custom' requires --custom-args '<flags>' or --profiles '<flags>'.")

    profile_specs = [parse_profile_spec(p) for p in profiles]

    tasks = []
    if order == "ByProfile":
        for spec in profile_specs:
            for eng in engines:
                tasks.append({"key": f"{eng}_{spec['key']}", "engine": eng, "profile": spec["key"], "display": spec["display"], "tokens": spec["tokens"]})
    else:
        for eng in engines:
            for spec in profile_specs:
                tasks.append({"key": f"{eng}_{spec['key']}", "engine": eng, "profile": spec["key"], "display": spec["display"], "tokens": spec["tokens"]})

    results_map = {}
    if backup_old and json_report_path.is_file():
        stamp = datetime.now(timezone.utc).strftime("%Y%m%d_%H%M%S")
        json_report_path.rename(str(json_report_path) + f".bak_{stamp}")

    if (resume or reuse_legacy) and json_report_path.is_file():
        try:
            prev = json.loads(json_report_path.read_text(encoding="utf-8"))
            for k, v in (prev.get("runs") or {}).items():
                if reuse_legacy and not k.startswith("legacy_"):
                    continue
                results_map[k] = v
            print(f"[{'REUSE-LEGACY' if reuse_legacy else 'RESUME'}] Loaded {len(results_map)} runs from {json_report_path}")
        except Exception as e:
            print(f"[WARN] Could not load checkpoint {json_report_path}: {e}")

    def save_reports(completed_count: int, total_count: int):
        payload = {
            "schema_version": 1,
            "platform": "linux",
            "machine_id": machine_id,
            "updated_utc": datetime.now(timezone.utc).isoformat(),
            "machine": machine,
            "corpus": {
                "name": corpus_label,
                "tag": corpus_tag or "10gb",
                "path": corpus_dir,
                "file_count": corpus_files,
                "total_bytes": corpus_bytes,
                "total_gib": round(corpus_bytes / (1024 ** 3), 4),
            },
            "binaries": binaries_meta,
            "config": {
                "preset": preset,
                "custom_args": custom_args,
                "order": order,
                "threads": threads,
                "test_lib": test_lib,
                "with_wine_legacy": bool(legacy_bins),
                "resume": resume,
                "reuse_legacy": reuse_legacy,
                "profiles": [s["display"] for s in profile_specs],
                "engines": engines,
            },
            "progress": {"completed": completed_count, "total": total_count},
            "runs": results_map,
        }
        tmp_j = str(json_report_path) + ".tmp"
        Path(tmp_j).write_text(json.dumps(payload, indent=2), encoding="utf-8")
        os.replace(tmp_j, json_report_path)

        show_wine_leg = any(v.get("decode_legacy") is not None for v in results_map.values())
        show_lib_leg = run_lib_legacy_abi or any(v.get("decode_lib_legacy") is not None for v in results_map.values())
        show_lib_mod = run_lib_modern_api or any(v.get("decode_lib_modern") is not None for v in results_map.values())
        show_dll_leg = any(v.get("decode_dll_legacy") is not None for v in results_map.values())

        corpus_sz_str = format_bytes(corpus_bytes)
        md = [
            f"# FreeArc-c Linux Benchmark Report ({corpus_label} -- {corpus_sz_str})",
            "",
            f"- **Updated (UTC)**: {payload['updated_utc']}",
            f"- **Machine ID**: `{machine_id}` | **Progress**: {completed_count} / {total_count} runs",
            f"- **Host / OS**: {machine['hostname']} -- {machine['os_caption']}",
            f"- **CPU**: {machine['cpu_name']} ({machine['cpu_physical_cores']}C / {machine['cpu_logical_threads']}T, AVX2={machine['avx2_supported']})",
            f"- **RAM**: {machine['ram_total_gib']} GiB total",
            f"- **Dataset ({corpus_label})**: `{corpus_dir}` -- {corpus_files} files, {corpus_bytes} bytes ({corpus_sz_str})",
            "",
            "## 1. Detailed Per-Run Results",
            "",
        ]

        cols = ["Profile", "Engine", "Size (B)", "Ratio", "Enc Time", "Avg Cores", "Peak RAM", "Modern unarc"]
        seps = ["---", "---", "---:", "---:", "---:", "---:", "---:", "---:"]
        if show_lib_leg:
            cols.append("Lib (FreeArcExtract)")
            seps.append("---:")
        if show_lib_mod:
            cols.append("Lib (unarc_run)")
            seps.append("---:")
        if show_wine_leg:
            cols.append("Wine Legacy EXE")
            seps.append("---:")
        if show_dll_leg:
            cols.append("Wine Legacy DLL")
            seps.append("---:")
        cols.append("Status")
        seps.append("---")
        md.append("| " + " | ".join(cols) + " |")
        md.append("|" + "|".join(seps) + "|")

        def fmt_dec(obj):
            if not obj:
                return "-"
            tag = "OK" if obj.get("ok") else f"FAIL({obj.get('exit_code')})"
            return f"{obj.get('wall_sec', 0):.2f}s {tag}"

        for r in results_map.values():
            enc = r.get("encode") or {}
            row = [
                r.get("display_profile") or f"-{r['profile']}",
                r["engine"],
                f"{r['archive_bytes']:,}" if r.get("archive_bytes") else "-",
                f"{r['ratio_pct']:.2f}%" if r.get("ratio_pct") is not None else "-",
                f"{enc['wall_sec']:.2f}s" if enc else "-",
                f"{enc['avg_cores']:.2f} ({enc['avg_cpu_pct']:.0f}%)" if enc else "-",
                f"{enc['peak_rss_mib']:.0f} MiB" if enc else "-",
                fmt_dec(r.get("decode_modern")),
            ]
            if show_lib_leg:
                row.append(fmt_dec(r.get("decode_lib_legacy")))
            if show_lib_mod:
                row.append(fmt_dec(r.get("decode_lib_modern")))
            if show_wine_leg:
                row.append(fmt_dec(r.get("decode_legacy")))
            if show_dll_leg:
                row.append(fmt_dec(r.get("decode_dll_legacy")))
            row.append("PASS" if r.get("all_ok") else "**FAIL**")
            md.append("| " + " | ".join(row) + " |")

        md.extend([
            "",
            "## 2. Per-Profile Comparison (Bit-Exact vs -nobitexact)",
            "",
            "| Profile | BitExact Size | NBX Size | NBX vs BIT Size | NBX vs BIT Enc | Modern unarc (BIT / NBX) |",
            "|---|---:|---:|---:|---:|---:|",
        ])
        for spec in profile_specs:
            p_name = spec["key"]
            bit = results_map.get(f"bitexact_{p_name}")
            nbx = results_map.get(f"nobitexact_{p_name}")
            b_sz = f"{bit['archive_bytes']:,}" if bit and bit.get("archive_bytes") else "-"
            n_sz = f"{nbx['archive_bytes']:,}" if nbx and nbx.get("archive_bytes") else "-"
            d_sz = "-"
            spd = "-"
            if bit and nbx and bit.get("archive_bytes") and nbx.get("archive_bytes"):
                diff_b = nbx["archive_bytes"] - bit["archive_bytes"]
                d_sz = f"{diff_b:+,} B"
                if bit.get("encode") and nbx.get("encode") and nbx["encode"]["wall_sec"] > 0:
                    spd = f"{bit['encode']['wall_sec'] / nbx['encode']['wall_sec']:.2f}x"
            b_dec = fmt_dec(bit.get("decode_modern")) if bit else "-"
            n_dec = fmt_dec(nbx.get("decode_modern")) if nbx else "-"
            md.append(f"| {spec['display']} | {b_sz} | {n_sz} | {d_sz} | {spd} | {b_dec} / {n_dec} |")

        tmp_m = str(md_report_path) + ".tmp"
        Path(tmp_m).write_text("\n".join(md) + "\n", encoding="utf-8")
        os.replace(tmp_m, md_report_path)

    def run_extract_verify(title: str, cmd: list, log_prefix: str, label: str, base=None, base_name="", env=None):
        clear_dir_contents(str(extract_dir))
        print(f"  -> Decoding with {title}...")
        m = measure_process(
            cmd,
            str(work_path),
            str(logs_dir / f"{log_prefix}.out.log"),
            str(logs_dir / f"{log_prefix}.err.log"),
            label,
            machine["cpu_logical_threads"],
            env=env,
        )
        fc, tb = get_tree_stats(str(extract_dir))
        tree_ok = (fc == corpus_files) and (tb == corpus_bytes)
        ok = (m["exit_code"] == 0) and tree_ok
        res = {
            **m,
            "ok": ok,
            "extracted_files": fc,
            "extracted_bytes": tb,
            "tree_match": tree_ok,
        }
        if ok:
            print(f"     {title} OK: {m['wall_sec']:.2f}s | Peak {m['peak_rss_mib']:.0f} MiB | {fc:,} files verified")
            if base and base.get("ok") and m["wall_sec"] > 0:
                sp = base["wall_sec"] / m["wall_sec"]
                print(f"     -> vs {base_name:<12}: Speed {sp:.2f}x ({m['wall_sec'] - base['wall_sec']:+.2f}s)")
        else:
            print(f"     {title} FAILED (exit={m['exit_code']}, files={fc}/{corpus_files}, bytes={tb}/{corpus_bytes})")
        clear_dir_contents(str(extract_dir))
        return res

    global_t0 = time.perf_counter()
    completed_durs = []
    failures = 0

    print(f"\n[PLAN] {len(profiles)} profiles x {len(engines)} engines = {len(tasks)} runs. Order={order} | TestLib={test_lib}")
    for idx, t in enumerate(tasks, start=1):
        key = t["key"]
        if key in results_map:
            prev = results_map[key]
            if resume and prev.get("all_ok") is True:
                print(f"[{idx:2d}/{len(tasks)}] SKIP (Resume PASS): {t['display']} [{t['engine']}]")
                continue
            if reuse_legacy and t["engine"] == "legacy" and prev.get("all_ok") is True:
                print(f"[{idx:2d}/{len(tasks)}] SKIP (ReuseLegacy PASS): {t['display']} [legacy]")
                continue

        eta = "estimating..."
        if completed_durs:
            avg_d = sum(completed_durs) / len(completed_durs)
            eta = format_duration(avg_d * (len(tasks) - idx + 1))

        print(f"\n[{idx:2d}/{len(tasks)}] START {t['display']} | engine={t['engine']:<10} | elapsed={format_duration(time.perf_counter() - global_t0)} | ETA={eta}")
        step_t0 = time.perf_counter()
        clear_dir_contents(str(arc_tmp_dir))
        clear_dir_contents(str(extract_dir))

        arc_path = archives_dir / f"{key}.arc"
        if arc_path.exists():
            arc_path.unlink()

        has_nbx_flag = any(tok in ("-nobitexact", "--max-ratio") for tok in t["tokens"])
        has_mt_flag = any(tok.startswith("-mt") for tok in t["tokens"])
        if t["engine"] == "legacy":
            w_tmp = to_wine_path(wine_bin, str(arc_tmp_dir), wine_env)
            w_arc = to_wine_path(wine_bin, str(arc_path), wine_env)
            cmd = [wine_bin, legacy_bins["arc"], "a", "-o+", "-r"]
            if threads > 0 and not has_mt_flag:
                cmd.append(f"-mt{threads}")
            cmd.extend(t["tokens"])
            cmd.extend([f"-w{w_tmp}", w_arc, "*"])
            enc_env = wine_env
        else:
            cmd = [modern_bins["arc"], "a", "-o+", "-r"]
            if t["engine"] == "nobitexact" and not has_nbx_flag:
                cmd.append("-nobitexact")
            if threads > 0 and not has_mt_flag:
                cmd.append(f"-mt{threads}")
            cmd.extend(t["tokens"])
            cmd.extend([f"-w{arc_tmp_dir}", str(arc_path), "*"])
            enc_env = None

        print(f"  -> Encoding ({t['engine']} {t['display']})...")
        enc_res = measure_process(
            cmd,
            corpus_dir,
            str(logs_dir / f"{key}_enc.out.log"),
            str(logs_dir / f"{key}_enc.err.log"),
            f"enc:{key}",
            machine["cpu_logical_threads"],
            env=enc_env,
        )
        clear_dir_contents(str(arc_tmp_dir))

        arc_bytes = arc_path.stat().st_size if arc_path.is_file() else 0
        enc_ok = (enc_res["exit_code"] == 0) and (arc_bytes > 0)
        ratio_pct = round(100.0 * arc_bytes / corpus_bytes, 4) if arc_bytes > 0 else None
        if enc_ok:
            print(
                f"     Encoded: {arc_bytes:,} B ({ratio_pct:.2f}%) | Wall {enc_res['wall_sec']:.2f}s | "
                f"Cores {enc_res['avg_cores']:.2f} | Peak {enc_res['peak_rss_mib']:.0f} MiB"
            )
        else:
            print(f"     Encode FAILED (exit={enc_res['exit_code']}, size={arc_bytes})")

        dec_legacy = None
        dec_modern = None
        dec_lib_leg = None
        dec_lib_mod = None
        dec_dll_leg = None

        if enc_ok:
            dec_modern = run_extract_verify(
                "Modern unarc (Linux)",
                [modern_bins["unarc"], "x", "-o+", f"-dp{extract_dir}", str(arc_path)],
                f"{key}_dec_modern",
                f"decMod:{key}",
            )
            if run_lib_legacy_abi:
                dec_lib_leg = run_extract_verify(
                    "libunarc.so (FreeArcExtract)",
                    [modern_lib_bench, "--lib", modern_so_path, "--api", "legacy", "x", "-o+", f"-dp{extract_dir}", "--", str(arc_path)],
                    f"{key}_dec_lib_legacy",
                    f"decLibLeg:{key}",
                    base=dec_modern,
                    base_name="ModernCLI",
                )
            if run_lib_modern_api:
                dec_lib_mod = run_extract_verify(
                    "libunarc.so (unarc_run)",
                    [modern_lib_bench, "--lib", modern_so_path, "--api", "modern", "x", "-o+", f"-dp{extract_dir}", "--", str(arc_path)],
                    f"{key}_dec_lib_modern",
                    f"decLibMod:{key}",
                    base=dec_modern,
                    base_name="ModernCLI",
                )
            if legacy_bins:
                w_ext = to_wine_path(wine_bin, str(extract_dir), wine_env)
                w_arc = to_wine_path(wine_bin, str(arc_path), wine_env)
                dec_legacy = run_extract_verify(
                    "Wine Legacy unarc.exe (0.67)",
                    [wine_bin, legacy_bins["unarc"], "x", "-o+", f"-dp{w_ext}", w_arc],
                    f"{key}_dec_legacy_wine",
                    f"decWine067:{key}",
                    env=wine_env,
                )
                if legacy_dll_path and legacy_dll_bench32:
                    w_dll = to_wine_path(wine_bin, legacy_dll_path, wine_env)
                    dec_dll_leg = run_extract_verify(
                        "Wine Legacy unarc.dll (0.67)",
                        [wine_bin, legacy_dll_bench32, "--dll", w_dll, "--api", "legacy", "x", "-o+", f"-dp{w_ext}", "--", w_arc],
                        f"{key}_dec_dll_legacy_wine",
                        f"decWineDll:{key}",
                        base=dec_legacy,
                        base_name="Wine067EXE",
                        env=wine_env,
                    )

        all_ok = (
            enc_ok
            and (dec_modern is None or dec_modern["ok"])
            and (dec_lib_leg is None or dec_lib_leg["ok"])
            and (dec_lib_mod is None or dec_lib_mod["ok"])
            and (dec_legacy is None or dec_legacy["ok"])
            and (dec_dll_leg is None or dec_dll_leg["ok"])
        )
        if not all_ok:
            failures += 1

        if arc_path.is_file():
            if keep_failed and not all_ok:
                print(f"[WARN] Keeping failed archive: {arc_path}")
            else:
                arc_path.unlink()

        completed_durs.append(time.perf_counter() - step_t0)
        results_map[key] = {
            "key": key,
            "engine": t["engine"],
            "profile": t["profile"],
            "display_profile": t["display"],
            "timestamp_utc": datetime.now(timezone.utc).isoformat(),
            "all_ok": all_ok,
            "archive_bytes": arc_bytes,
            "ratio_pct": ratio_pct,
            "encode": enc_res,
            "decode_modern": dec_modern,
            "decode_lib_legacy": dec_lib_leg,
            "decode_lib_modern": dec_lib_mod,
            "decode_legacy": dec_legacy,
            "decode_dll_legacy": dec_dll_leg,
        }
        save_reports(len(results_map), len(tasks))

    shutil.rmtree(extract_dir, ignore_errors=True)
    shutil.rmtree(arc_tmp_dir, ignore_errors=True)

    print("\n" + "=" * 88)
    print(f" LINUX BENCHMARK COMPLETE in {format_duration(time.perf_counter() - global_t0)} | Runs={len(tasks)} | Failures={failures}")
    print(f" JSON Report : {json_report_path}")
    print(f" MD Report   : {md_report_path}")
    print("=" * 88)
    return 1 if failures > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
