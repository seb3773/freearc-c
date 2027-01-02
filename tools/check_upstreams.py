#!/usr/bin/env python3
"""Check vendored CLS/FPM third-party GitHub repositories for upstream updates.

Uses `git ls-remote` in parallel (zero GitHub API rate limit!) to detect newer
commits and tags. Optional `--details` enriches OUTDATED entries via GitHub's
REST API (uses GITHUB_TOKEN / GH_TOKEN if present and handles rate limits cleanly).

Pure Python 3 standard library.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any

DEFAULT_MANIFEST = Path(__file__).resolve().parent / "upstreams.json"
PRERELEASE_RE = re.compile(r"(alpha|beta|rc|pre|dev|nightly|snapshot)", re.IGNORECASE)
VER_RE = re.compile(r"^v?(\d+(?:\.\d+)*)(?:[-+_].*)?$", re.IGNORECASE)
SHA_RE = re.compile(r"^[0-9a-f]{7,40}$", re.IGNORECASE)


def parse_version_tuple(tag: str, require_dot: bool = False) -> tuple[int, ...] | None:
    """Extract a comparable numeric tuple from a git tag, or None."""
    cleaned = tag.strip()
    if cleaned.startswith("refs/tags/"):
        cleaned = cleaned[len("refs/tags/") :]
    m = VER_RE.match(cleaned)
    if not m:
        return None
    ver_str = m.group(1)
    if require_dot and "." not in ver_str:
        return None
    nums = tuple(int(part) for part in ver_str.split("."))
    if not nums:
        return None
    if nums[0] >= 1990 and len(nums) == 1:
        return None
    return nums


def is_prerelease(tag: str) -> bool:
    return bool(PRERELEASE_RE.search(tag))


def cmp_versions(a: tuple[int, ...], b: tuple[int, ...]) -> int:
    maxlen = max(len(a), len(b))
    pa = a + (0,) * (maxlen - len(a))
    pb = b + (0,) * (maxlen - len(b))
    return (pa > pb) - (pa < pb)


def git_ls_remote(repo: str, timeout: int = 20) -> dict[str, Any]:
    url = f"https://github.com/{repo}.git"
    env = dict(os.environ, GIT_TERMINAL_PROMPT="0")
    try:
        proc = subprocess.run(
            ["git", "ls-remote", "--symref", url, "HEAD", "refs/tags/*"],
            capture_output=True,
            text=True,
            timeout=timeout,
            env=env,
        )
    except subprocess.TimeoutExpired:
        return {"error": f"timeout after {timeout}s"}
    except OSError as exc:
        return {"error": str(exc)}

    if proc.returncode != 0:
        msg = (proc.stderr or proc.stdout).strip().splitlines()
        return {"error": msg[-1] if msg else f"git exited {proc.returncode}"}

    head_sha = None
    default_branch = None
    tags: dict[str, str] = {}
    peeled: dict[str, str] = {}

    for line in proc.stdout.splitlines():
        if not line:
            continue
        if line.startswith("ref: "):
            # ref: refs/heads/main\tHEAD
            parts = line.split("\t")
            if len(parts) == 2 and parts[1] == "HEAD":
                default_branch = parts[0].removeprefix("ref: refs/heads/")
            continue
        parts = line.split("\t")
        if len(parts) != 2:
            continue
        sha, ref = parts
        if ref == "HEAD":
            head_sha = sha
        elif ref.startswith("refs/tags/"):
            tname = ref[len("refs/tags/") :]
            if tname.endswith("^{}"):
                peeled[tname[:-3]] = sha
            else:
                tags[tname] = sha

    # Prefer peeled commit SHA for annotated tags.
    for tname, sha in peeled.items():
        tags[tname] = sha

    return {
        "head": head_sha,
        "branch": default_branch,
        "tags": tags,
    }


def latest_tag(
    tags: dict[str, str],
    include_pre: bool = False,
    pinned_tag: str | None = None,
) -> tuple[str | None, tuple[int, ...] | None]:
    best_name: str | None = None
    best_ver: tuple[int, ...] | None = None
    require_dot = bool(pinned_tag and "." in pinned_tag)

    for name in tags:
        if not include_pre and is_prerelease(name):
            continue
        ver = parse_version_tuple(name, require_dot=require_dot)
        if ver is None:
            continue
        if best_ver is None or cmp_versions(ver, best_ver) > 0:
            best_ver = ver
            best_name = name
    return best_name, best_ver


def gh_api_get(path: str, timeout: int = 12) -> tuple[Any | None, str | None]:
    url = f"https://api.github.com/{path}"
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "freearc-c-check-upstreams",
    }
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8")), None
    except urllib.error.HTTPError as exc:
        if exc.code in (403, 429):
            return None, "rate-limited (set GITHUB_TOKEN or GH_TOKEN)"
        return None, f"HTTP {exc.code}"
    except Exception as exc:  # noqa: BLE001
        return None, str(exc)


def fetch_details(repo: str, pinned: str, latest: str, kind: str) -> dict[str, Any]:
    info: dict[str, Any] = {}
    data, err = gh_api_get(f"repos/{repo}/compare/{pinned}...{latest}")
    if err:
        info["api_error"] = err
        return info
    if isinstance(data, dict):
        info["ahead_by"] = data.get("ahead_by")
        info["behind_by"] = data.get("behind_by")
        commits = data.get("commits") or []
        info["recent_commits"] = [
            {
                "sha": (c.get("sha") or "")[:7],
                "date": ((c.get("commit") or {}).get("committer") or {}).get("date", "")[:10],
                "msg": ((c.get("commit") or {}).get("message") or "").splitlines()[0][:80],
            }
            for c in commits[-5:]
        ]
    return info


def check_entry(
    entry: dict[str, Any],
    include_pre: bool = False,
    details: bool = False,
    timeout: int = 20,
) -> dict[str, Any]:
    name = entry["name"]
    repo = entry["repo"]
    etype = entry.get("type", "unpinned")
    pinned = entry.get("pinned")
    res: dict[str, Any] = {
        "name": name,
        "repo": repo,
        "type": etype,
        "pinned": pinned,
        "note": entry.get("note", ""),
        "status": "ERROR",
        "latest": None,
        "head": None,
        "latest_tag": None,
        "compare_url": None,
        "details": None,
        "error": None,
    }

    remote = git_ls_remote(repo, timeout=timeout)
    if "error" in remote:
        res["error"] = remote["error"]
        return res

    head = remote["head"]
    tags = remote["tags"]
    res["head"] = head[:10] if head else None
    res["branch"] = remote.get("branch")

    ltag, lver = latest_tag(tags, include_pre=include_pre, pinned_tag=pinned if etype == "tag" else None)
    res["latest_tag"] = ltag

    if etype == "commit" and pinned:
        if head and head.lower().startswith(pinned.lower()):
            res["status"] = "OK"
            res["latest"] = head[:10]
        else:
            res["status"] = "OUTDATED"
            res["latest"] = head[:10] if head else "?"
            res["compare_url"] = f"https://github.com/{repo}/compare/{pinned[:10]}...{head[:10]}"
            if details and head:
                res["details"] = fetch_details(repo, pinned, head, "commit")
    elif etype == "tag" and pinned:
        pver = parse_version_tuple(pinned)
        if ltag and lver and pver:
            c = cmp_versions(lver, pver)
            res["latest"] = ltag
            if c > 0:
                res["status"] = "OUTDATED"
                res["compare_url"] = f"https://github.com/{repo}/compare/{pinned}...{ltag}"
                if details:
                    res["details"] = fetch_details(repo, pinned, ltag, "tag")
            else:
                res["status"] = "OK"
        else:
            res["status"] = "UNKNOWN"
            res["latest"] = ltag or (head[:10] if head else None)
    else:
        res["status"] = "UNPINNED"
        res["latest"] = ltag or (head[:10] if head else None)

    return res


def update_pin(manifest_path: Path, spec: str) -> int:
    if "=" not in spec:
        print(f"ERROR: --pin expects NAME=REF, got {spec!r}", file=sys.stderr)
        return 2
    name, ref = spec.split("=", 1)
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    for entry in data["entries"]:
        if entry["name"] == name:
            entry["pinned"] = ref
            entry["type"] = "commit" if SHA_RE.match(ref) else "tag"
            manifest_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
            print(f"Pinned {name} -> {ref} ({entry['type']}) in {manifest_path}")
            return 0
    print(f"ERROR: entry {name!r} not found in {manifest_path}", file=sys.stderr)
    return 1


def print_table(results: list[dict[str, Any]], show_unpinned: bool = True) -> None:
    counts: dict[str, int] = {}
    for r in results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1

    order = {"OUTDATED": 0, "ERROR": 1, "UNKNOWN": 2, "UNPINNED": 3, "OK": 4}
    results = sorted(results, key=lambda r: (order.get(r["status"], 9), r["name"]))

    for status in ("OUTDATED", "ERROR", "UNKNOWN", "UNPINNED", "OK"):
        if status == "UNPINNED" and not show_unpinned:
            continue
        group = [r for r in results if r["status"] == status]
        if not group:
            continue
        print(f"\n=== {status} ({len(group)}) ===")
        for r in group:
            pin = (r["pinned"] or "—")[:12]
            if status == "OUTDATED":
                extra = ""
                det = r.get("details") or {}
                if "ahead_by" in det and det["ahead_by"] is not None:
                    extra = f" (+{det['ahead_by']} commits)"
                elif "api_error" in det:
                    extra = f" [api: {det['api_error']}]"
                print(f"  {r['name']:28s} {pin:12s} -> {r['latest']}{extra}")
                if r.get("compare_url"):
                    print(f"    {r['compare_url']}")
                for c in det.get("recent_commits") or []:
                    print(f"      - {c['sha']} {c['date']} {c['msg']}")
            elif status == "ERROR":
                print(f"  {r['name']:28s} {r['repo']:36s} ERROR: {r['error']}")
            elif status == "UNPINNED":
                tag_info = f"tag={r['latest_tag']}" if r["latest_tag"] else "no tags"
                print(f"  {r['name']:28s} {r['repo']:36s} head={r['head']} ({tag_info})")
            elif status == "OK":
                tag_note = f"  [latest tag: {r['latest_tag']}]" if r["type"] == "commit" and r["latest_tag"] else ""
                print(f"  {r['name']:28s} {pin:12s} (up to date){tag_note}")
            else:
                print(f"  {r['name']:28s} {pin:12s} latest={r['latest']}")

    summary = ", ".join(f"{k}={v}" for k, v in sorted(counts.items()))
    print(f"\nSummary: {len(results)} checked ({summary})")


def print_markdown(results: list[dict[str, Any]]) -> None:
    print("| Component | Repo | Status | Pinned | Latest | Compare |")
    print("|---|---|---|---|---|---|")
    for r in sorted(results, key=lambda x: (x["status"] != "OUTDATED", x["name"])):
        cmp_link = f"[diff]({r['compare_url']})" if r.get("compare_url") else "—"
        print(
            f"| `{r['name']}` | `{r['repo']}` | {r['status']} | "
            f"`{(r['pinned'] or '—')[:12]}` | `{r['latest'] or '—'}` | {cmp_link} |"
        )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--only", help="Comma-separated list of component names to check")
    ap.add_argument("--changed-only", action="store_true", help="Show only OUTDATED and ERROR entries")
    ap.add_argument("--hide-unpinned", action="store_true", help="Hide UNPINNED entries")
    ap.add_argument("--details", action="store_true", help="Query GitHub API for commit diff summary on OUTDATED entries")
    ap.add_argument("--prerelease", action="store_true", help="Consider alpha/beta/rc tags")
    ap.add_argument("--jobs", type=int, default=8, help="Parallel git ls-remote workers (default: 8)")
    ap.add_argument("--timeout", type=int, default=20, help="Per-repo timeout in seconds (default: 20)")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    ap.add_argument("--markdown", action="store_true", help="Emit Markdown table")
    ap.add_argument("--pin", help="Update pinned ref in manifest (NAME=REF) and exit")
    ap.add_argument("--exit-code", action="store_true", help="Exit 1 if any OUTDATED entry is found")
    args = ap.parse_args()

    if args.pin:
        return update_pin(args.manifest, args.pin)

    data = json.loads(args.manifest.read_text(encoding="utf-8"))
    entries = data["entries"]
    if args.only:
        wanted = {x.strip() for x in args.only.split(",") if x.strip()}
        entries = [e for e in entries if e["name"] in wanted]
        if not entries:
            print("No matching entries found.", file=sys.stderr)
            return 2

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        results = list(
            ex.map(
                lambda e: check_entry(e, include_pre=args.prerelease, details=args.details, timeout=args.timeout),
                entries,
            )
        )

    if args.changed_only:
        results_view = [r for r in results if r["status"] in ("OUTDATED", "ERROR")]
    else:
        results_view = results

    if args.json:
        print(json.dumps(results_view, indent=2))
    elif args.markdown:
        print_markdown(results_view)
    else:
        print_table(results_view, show_unpinned=not args.hide_unpinned)

    if args.exit_code and any(r["status"] == "OUTDATED" for r in results):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
