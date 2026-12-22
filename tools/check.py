#!/usr/bin/env python3
"""Unified, content-addressed, diff-aware CI & agentic check runner for FCE.

Replaces multi-interpreter sequential ceremonies with:
  1. Single-process Python checks (verify_invariants + flags + patches) sharing git ls-files & file cache,
     running concurrently alongside Node suites (test_worker, protocol_conformance), deploy dry-run, and optional RSI.
  2. Content-addressed local cache (.git/fce-check-cache.json) keyed by exact input (path, size, mtime_ns) tuples.
  3. Diff-aware routing (--diff / `make check`) that runs only checks affected by changed files and prints the exact
     minimal browser/build gates and contextual guardrails needed next.
  4. Compact failure-only output by default (~95% fewer tokens on pass; full output on failure or --verbose).

Usage:
  python3 tools/check.py --all --no-cache       # `make test`: full live parallel run, compact output
  python3 tools/check.py --diff                 # `make check`: cached + diff-scoped + next-gate router
  python3 tools/check.py --diff --fix           # auto-regenerate stale flags/patches registries
  python3 tools/check.py --all --rsi            # include `re-rsi audit .` in parallel
  python3 tools/check.py --route                # only print required next gates for current diff
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import io
import json
import os
import subprocess
import sys
import time
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = ROOT / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import flags as flags_mod  # noqa: E402
import patches as patches_mod  # noqa: E402
import verify_invariants as inv_mod  # noqa: E402

CACHE_VERSION = 1


def git_out(*args: str) -> str:
    res = subprocess.run(["git", "-C", str(ROOT), *args], capture_output=True, text=True)
    return res.stdout.strip() if res.returncode == 0 else ""


def cache_path() -> Path | None:
    gdir = git_out("rev-parse", "--git-dir")
    if not gdir:
        return None
    p = Path(gdir)
    if not p.is_absolute():
        p = ROOT / p
    return p / "fce-check-cache.json"


def load_cache() -> dict:
    cp = cache_path()
    if not cp or not cp.is_file():
        return {"v": CACHE_VERSION, "entries": {}}
    try:
        data = json.loads(cp.read_text(encoding="utf-8"))
        if data.get("v") == CACHE_VERSION and isinstance(data.get("entries"), dict):
            return data
    except (OSError, ValueError) as err:
        print(f"check: ignoring unreadable cache {cp}: {err}", file=sys.stderr)
    return {"v": CACHE_VERSION, "entries": {}}


def save_cache(data: dict) -> None:
    cp = cache_path()
    if not cp:
        return
    try:
        tmp = cp.with_suffix(".tmp")
        tmp.write_text(json.dumps(data, sort_keys=True), encoding="utf-8")
        tmp.replace(cp)
    except OSError as err:
        print(f"check: could not write cache {cp}: {err}", file=sys.stderr)


def fingerprint_paths(rels: list[str], extra: str = "") -> str:
    h = hashlib.blake2b(digest_size=16)
    if extra:
        h.update(extra.encode("utf-8"))
        h.update(b"\0")
    for rel in sorted(set(rels)):
        p = ROOT / rel
        try:
            st = p.stat()
            h.update(f"{rel}\t{st.st_size}\t{st.st_mtime_ns}\n".encode("utf-8"))
        except OSError:
            h.update(f"{rel}\tMISSING\n".encode("utf-8"))
    return h.hexdigest()


def resolve_since_ref(since: str | None) -> str | None:
    if since != "prod":
        return since
    for rel, key in (("qa-out/deploy-live/report.json", "head"), ("qa-out/deploy-live/report.json", "stamp"),
                     ("qa-out/e2e-prod-live/report.json", "head"), ("qa-out/e2e-prod-live/report.json", "build")):
        p = ROOT / rel
        if p.is_file():
            try:
                val = str((json.loads(p.read_text(encoding="utf-8")) or {}).get(key) or "").split("+", 1)[0]
                if val and val not in ("none", "nogit", "missing"):
                    return val
            except (OSError, ValueError) as err:
                print(f"check: ignoring unreadable {rel}: {err}", file=sys.stderr)
    return None


def changed_files(since: str | None = None) -> list[str]:
    files: set[str] = set()
    ref = resolve_since_ref(since)
    if ref:
        for line in git_out("diff", "--name-only", f"{ref}...HEAD").splitlines():
            if line.strip():
                files.add(line.strip())
    porcelain = subprocess.run(
        ["git", "-C", str(ROOT), "--no-optional-locks", "status", "--porcelain", "-uall"],
        capture_output=True, text=True,
    )
    for line in (porcelain.stdout if porcelain.returncode == 0 else "").splitlines():
        if len(line) < 4:
            continue
        raw = line[3:].strip()
        if " -> " in raw:
            raw = raw.split(" -> ", 1)[1]
        if raw.startswith('"') and raw.endswith('"'):
            raw = raw[1:-1]
        if raw:
            files.add(raw)
    return sorted(files)


def route_next_gates(changed: list[str], site_dir: Path) -> list[str]:
    notes: list[str] = []
    wasm_inputs = (
        "src/CMakeLists.txt", "src/runtime/", "src/tools/",
        "src/wasm/data_index.cpp", "src/wasm/data_range.cpp", "src/wasm/data_range.h",
        "src/wasm/data_boot.js", "src/wasm/pre_web.js", "src/wasm/data.cmake",
    )
    touched_wasm = [f for f in changed if any(f == p or f.startswith(p) for p in wasm_inputs)]
    touched_html = "src/wasm/index.html" in changed
    touched_rsx = [f for f in changed if f.startswith("src/runtime/rsx")]
    touched_frontend = any(f in ("src/runtime/hle_frontend.cpp", "src/wasm/index.html") for f in changed)
    touched_mp = any(f in ("src/runtime/hle_online_qa.cpp", "src/runtime/hle_net.cpp", "src/wasm/data_range.cpp") for f in changed)
    touched_worker = any(f.startswith("deploy/") and f.endswith(".mjs") for f in changed)
    touched_recomp = any(f.startswith("src/tools/recomp") for f in changed)
    touched_opfs = "src/wasm/data_range.cpp" in changed

    try:
        import build_stamp as bs_mod
        if hasattr(bs_mod, "site_status") and site_dir.is_dir():
            st = bs_mod.site_status(ROOT, site_dir)
            if not st.get("in_sync", True):
                why = "; ".join(st.get("reasons") or ["stale"])
                notes.append(f"build : site STALE ({why}) -> make build")
    except (ImportError, OSError, ValueError) as err:
        print(f"check: site_status skipped: {err}", file=sys.stderr)

    if touched_wasm and not any(n.startswith("build :") for n in notes):
        notes.append("build : WASM C++/pre_web changed -> make build (or make build-eboot)")
    elif touched_html and not touched_wasm:
        notes.append("stage : index.html changed (0 C++ changes) -> make stage-html (<0.1s)")
    if touched_rsx:
        notes.append("qa    : RSX changed -> make qa-lighting (and tools/gen_shader_seed.mjs if shaders/state changed)")
    if touched_frontend:
        notes.append("qa    : menu/UI changed -> make qa-online-dash")
    if touched_opfs:
        notes.append("qa    : data_range changed -> node tools/test_opfs_range.mjs")
    if touched_mp:
        notes.append("qa    : MP loading/net changed -> make mp-transitions")
    if touched_worker:
        notes.append("qa    : Worker/room/practice changed -> make e2e (or make break before deploy)")
    if touched_recomp:
        notes.append("note  : recomp.py changed -> ONLINE.BIN has a separate HOOKS dict (~line 933) + recomp.py online")
    return notes


def select_checks_for_diff(changed: list[str]) -> set[str]:
    if not changed:
        return {"invariants", "flags", "patches", "test_worker", "protocol_conformance", "deploy_dry"}
    want = {"invariants"}
    for f in changed:
        if f.startswith(("src/runtime/", "src/wasm/", "tools/", "deploy/")) or f in ("web/serve.py", "Makefile", "census/flags.tsv"):
            want.add("flags")
        if f.startswith("src/") or f in ("census/patches.tsv", "tools/patches.py"):
            want.add("patches")
        if (f.startswith("deploy/") and f.endswith(".mjs")) or f in ("web/serve.py", "tools/protocol_conformance.mjs"):
            want.add("test_worker")
            want.add("protocol_conformance")
        if f in ("deploy/deploy.py", "deploy/upload.py", "deploy/wrangler.jsonc", "tools/build_stamp.py", "src/wasm/data.cmake"):
            want.add("deploy_dry")
    return want


def run_subproc(name: str, cmd: list[str]) -> dict:
    t0 = time.monotonic()
    p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dt_ms = int((time.monotonic() - t0) * 1000)
    out = p.stdout.strip()
    first_summary = out.splitlines()[-1] if out else f"{'PASS' if p.returncode == 0 else 'FAIL'} {name}"
    return {"name": name, "ok": p.returncode == 0, "ms": dt_ms, "cached": False, "summary": first_summary, "output": out}


def run_python_inproc(name: str, fn, capture_stdio: bool = True) -> dict:
    t0 = time.monotonic()
    if capture_stdio:
        buf = io.StringIO()
        with redirect_stdout(buf), redirect_stderr(buf):
            rc, summary = fn()
        out = buf.getvalue().strip()
    else:
        rc, summary = fn()
        out = summary
    dt_ms = int((time.monotonic() - t0) * 1000)
    return {"name": name, "ok": rc == 0, "ms": dt_ms, "cached": False, "summary": summary, "output": out}


def main() -> int:
    ap = argparse.ArgumentParser(description="Unified fast CI & agent-facing check runner for FCE")
    ap.add_argument("--all", action="store_true", help="run full check suite (like `make test`)")
    ap.add_argument("--diff", action="store_true", help="run only checks affected by working-tree diff (+ next-gate routing)")
    ap.add_argument("--since", default=None, help="include files changed since git ref in --diff / --route")
    ap.add_argument("--route", action="store_true", help="only print required next gates for current diff")
    ap.add_argument("--fix", action="store_true", help="auto-regenerate stale flags/patches registries instead of failing")
    ap.add_argument("--rsi", action="store_true", help="also run `re-rsi audit .` in parallel")
    ap.add_argument("--no-cache", action="store_true", help="bypass content-addressed result cache")
    ap.add_argument("--verbose", "-v", action="store_true", help="print full verbose output of every check")
    ap.add_argument("--json", action="store_true", help="emit machine-readable JSON result")
    ap.add_argument("--site-dir", default=os.environ.get("SITE_DIR", "build-wasm-web/site"))
    args = ap.parse_args()

    t_all = time.monotonic()
    site_dir = Path(args.site_dir)
    if not site_dir.is_absolute():
        site_dir = ROOT / site_dir

    changed = changed_files(args.since)
    if args.route:
        gates = route_next_gates(changed, site_dir)
        if args.json:
            print(json.dumps({"changed": changed, "next_gates": gates}, indent=2))
        else:
            print(f"diff: {len(changed)} file(s)" + (f" ({', '.join(changed[:5])}{'...' if len(changed) > 5 else ''})" if changed else " (clean)"))
            for g in gates or ["none (no build/QA gates triggered by diff)"]:
                print(f"  {g}")
        return 0

    mode_diff = args.diff or not args.all
    selected = select_checks_for_diff(changed) if mode_diff else {
        "invariants", "flags", "patches", "test_worker", "protocol_conformance", "deploy_dry"
    }
    if args.rsi:
        selected.add("rsi")

    tracked_all = git_out("ls-files").splitlines()
    head_sha = git_out("rev-parse", "--short=12", "HEAD")

    # Compute exact input fingerprints per check for content-addressed caching.
    flag_paths = ["tools/flags.py", "census/flags.tsv", "src/runtime/flags_known.inc"]
    for globs in flags_mod.SOURCES.values():
        for g in globs:
            flag_paths.extend(p.relative_to(ROOT).as_posix() for p in ROOT.glob(g))
    worker_paths = [
        "deploy/worker.mjs", "deploy/room.mjs", "deploy/practice.mjs",
        "deploy/dev_server.mjs", "deploy/ws_local.mjs", "deploy/r2_local.mjs",
        "deploy/test_worker.mjs", "web/serve.py",
    ]
    conf_paths = worker_paths[:-1] + ["web/serve.py", "tools/protocol_conformance.mjs"]
    deploy_paths = [
        "deploy/deploy.py", "deploy/upload.py", "deploy/wrangler.jsonc", "tools/build_stamp.py",
        *(os.path.relpath(site_dir / n, ROOT) for n in ("index.html", "data_manifest.json", "f1ce.wasm", "f1ce_online.wasm")),
    ]
    fps = {
        "invariants": fingerprint_paths(tracked_all + ["tools/verify_invariants.py"], extra=head_sha),
        "flags": fingerprint_paths(flag_paths),
        "patches": fingerprint_paths([f for f in tracked_all if f.startswith("src/")] + ["census/patches.tsv", "tools/patches.py"], extra=head_sha),
        "test_worker": fingerprint_paths(worker_paths),
        "protocol_conformance": fingerprint_paths(conf_paths),
        "deploy_dry": fingerprint_paths(deploy_paths, extra=head_sha),
        "rsi": fingerprint_paths(tracked_all + ["re.toml"], extra=head_sha),
    }

    cache = {"v": CACHE_VERSION, "entries": {}} if args.no_cache else load_cache()
    entries = cache["entries"]
    results: dict[str, dict] = {}
    to_run: set[str] = set()

    for name in sorted(selected):
        if name == "deploy_dry" and not (site_dir / "index.html").is_file():
            results[name] = {
                "name": name, "ok": True, "ms": 0, "cached": False, "skipped": True,
                "summary": f"SKIP deploy_dry: no staged site at {args.site_dir}", "output": "",
            }
            continue
        rec = entries.get(name)
        if not args.no_cache and not args.verbose and rec and rec.get("fp") == fps[name] and rec.get("ok"):
            results[name] = {
                "name": name, "ok": True, "ms": 0, "cached": True,
                "summary": f"CACHED {rec.get('summary', name)}", "output": "",
            }
        else:
            to_run.add(name)

    # Launch external Node / subprocess checks in parallel while running Python checks in-process!
    sub_cmds: dict[str, list[str]] = {}
    if "test_worker" in to_run:
        cmd = ["node", "deploy/test_worker.mjs"]
        if not args.verbose:
            cmd.append("--quiet")
        sub_cmds["test_worker"] = cmd
    if "protocol_conformance" in to_run:
        cmd = ["node", "tools/protocol_conformance.mjs"]
        if not args.verbose:
            cmd.append("--quiet")
        sub_cmds["protocol_conformance"] = cmd
    if "deploy_dry" in to_run:
        cmd = [sys.executable, "deploy/deploy.py", "--dry-run"]
        if not args.verbose:
            cmd.append("--quiet")
        sub_cmds["deploy_dry"] = cmd
    if "rsi" in to_run:
        sub_cmds["rsi"] = ["re-rsi", "audit", "."]

    text_cache: dict[str, str] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(2, len(sub_cmds) + 1)) as pool:
        futs = {name: pool.submit(run_subproc, name, cmd) for name, cmd in sub_cmds.items()}
        if "patches" in to_run:
            futs["patches"] = pool.submit(
                run_python_inproc,
                "patches",
                lambda: patches_mod.run_check(check_only=not args.fix, fix=args.fix, quiet=True),
                False,
            )

        # Run in-process Python checks sharing text_cache concurrently with patches & subprocess pool!
        if "flags" in to_run:
            results["flags"] = run_python_inproc(
                "flags",
                lambda: flags_mod.run_check(check_only=not args.fix, fix=args.fix, quiet=not args.verbose, text_cache=text_cache),
            )
        if "invariants" in to_run:
            results["invariants"] = run_python_inproc(
                "invariants",
                lambda: inv_mod.run_invariants(quiet=not args.verbose, tracked_all=tracked_all, text_cache=text_cache),
            )

        for name, fut in futs.items():
            results[name] = fut.result()

    # Update cache for freshly passing checks (recompute fingerprint if --fix rewrote files).
    if not args.no_cache:
        cache_dirty = False
        for name, res in results.items():
            if not res.get("cached") and not res.get("skipped") and res["ok"]:
                fp = fps[name]
                if args.fix and name == "flags":
                    fp = fingerprint_paths(flag_paths)
                elif args.fix and name == "patches":
                    fp = fingerprint_paths([f for f in tracked_all if f.startswith("src/")] + ["census/patches.tsv", "tools/patches.py"], extra=head_sha)
                entries[name] = {"fp": fp, "ok": True, "summary": res["summary"]}
                cache_dirty = True
        if cache_dirty:
            save_cache(cache)

    order = ["invariants", "flags", "patches", "test_worker", "protocol_conformance", "deploy_dry", "rsi"]
    ordered = [results[n] for n in order if n in results]
    all_ok = all(r["ok"] for r in ordered)
    total_ms = int((time.monotonic() - t_all) * 1000)
    next_gates = route_next_gates(changed, site_dir) if mode_diff else []

    if args.json:
        print(json.dumps({
            "ok": all_ok,
            "ms": total_ms,
            "mode": "diff" if mode_diff else "all",
            "changed": changed,
            "checks": [{k: v for k, v in r.items() if k != "output" or not r["ok"]} for r in ordered],
            "next_gates": next_gates,
        }, indent=2))
        return 0 if all_ok else 1

    if args.verbose:
        for r in ordered:
            print(f"=== {r['name']} ({r['ms']}ms) ===")
            if r["output"]:
                print(r["output"])
            else:
                print(r["summary"])
    else:
        for r in ordered:
            if not r["ok"]:
                print(f"FAIL {r['name']} ({r['ms']}ms):")
                if r["output"]:
                    print(r["output"])
                else:
                    print(f"  {r['summary']}")
            else:
                tag = "CACHED" if r.get("cached") else ("SKIP" if r.get("skipped") else "PASS")
                line = r["summary"]
                changed_prefix = True
                while changed_prefix:
                    changed_prefix = False
                    for prefix in ("CACHED ", "PASS ", "SKIP "):
                        if line.startswith(prefix):
                            line = line[len(prefix):]
                            changed_prefix = True
                print(f"  {tag:6s} {r['name']:20s} {r['ms']:4d}ms  {line}")

    n_ok = sum(1 for r in ordered if r["ok"])
    n_cached = sum(1 for r in ordered if r.get("cached"))
    verdict = "PASS" if all_ok else "FAIL"
    print(f"{verdict} check ({'diff' if mode_diff else 'all'}): {n_ok}/{len(ordered)} ok ({n_cached} cached) in {total_ms}ms")
    if next_gates:
        print("next:")
        for g in next_gates:
            print(f"  {g}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
