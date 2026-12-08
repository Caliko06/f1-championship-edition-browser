#!/usr/bin/env python3
"""Deterministic environment & toolchain verifier for FCE in the browser.

    python3 tools/doctor.py [--strict]
"""

import argparse, json, os, re, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEPLOY, SITE_DIR = ROOT / "deploy", ROOT / "build-wasm-web" / "site"
DISC_CANDIDATES = [ROOT / "game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME", ROOT / "game/PS3_GAME"]
TOOLS = [
    ("emcc", ["emcc", "--version"], (3, 1, 50), True, "brew install emscripten   # >= 3.1.50"),
    ("emcmake", ["emcmake", "cmake", "--version"], (3, 20, 0), True, "brew install emscripten   # provides emcmake"),
    ("c++", ["c++", "--version"], None, True, "xcode-select --install    # host C++20 compiler for make bootstrap"),
    ("cmake", ["cmake", "--version"], (3, 20, 0), True, "brew install cmake        # >= 3.20"),
    ("ninja", ["ninja", "--version"], (1, 10, 0), True, "brew install ninja        # >= 1.10"),
    ("python3", ["python3", "--version"], (3, 10, 0), True, "brew install python@3.12  # >= 3.10"),
    ("node", ["node", "--version"], (20, 0, 0), True, "brew install node         # >= 20.0.0"),
    ("npm", ["npm", "--version"], (10, 0, 0), True, "brew install node         # bundled with Node >= 20"),
    ("brotli", ["brotli", "--version"], None, False, "brew install brotli       # required for make brc and deploy.py"),
    ("rclone", ["rclone", "version"], None, False, "brew install rclone       # for R2 >300 MiB uploads"),
]

parse_ver = lambda s: tuple(int(x or 0) for x in m.groups()) if (m := re.search(r"(\d+)\.(\d+)(?:\.(\d+))?", s)) else None
fmt_ver = lambda v: ".".join(map(str, v))
fmt_size = lambda n: f"{n / (1 << 20):.1f} MiB" if n >= (1 << 20) else f"{n} B"


def run_ver(cmd):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
        line = next((l.strip() for l in (r.stdout + "\n" + r.stderr).splitlines() if l.strip()), "")
        return r.returncode, line
    except FileNotFoundError:
        return 127, "not found"
    except (OSError, subprocess.SubprocessError) as exc:
        return 1, str(exc)


def check_tool(name, cmd, min_ver, required, fix):
    sev = "FAIL" if required else "WARN"
    exe = cmd[0] if os.path.isabs(cmd[0]) and os.path.exists(cmd[0]) else shutil.which(cmd[0])
    if not exe:
        return (sev, name, "missing", fix)
    rc, line = run_ver(cmd)
    if rc != 0:
        return (sev, name, f"error ({line})", fix)
    ver = parse_ver(line)
    if min_ver and (ver is None or ver < min_ver):
        return (sev, name, f"{fmt_ver(ver) if ver else line} < {fmt_ver(min_ver)}", fix)
    return ("OK", name, f"{fmt_ver(ver) if ver else line} ({line[:60]})", "")


def check_wrangler():
    pkg_path = DEPLOY / "package.json"
    if not pkg_path.exists():
        return ("FAIL", "wrangler", "deploy/package.json missing", "restore deploy/package.json && npm --prefix deploy ci")
    pinned = (json.loads(pkg_path.read_text(encoding="utf-8")).get("devDependencies") or {}).get("wrangler", "")
    local_bin = DEPLOY / "node_modules" / ".bin" / ("wrangler.cmd" if os.name == "nt" else "wrangler")
    if not local_bin.exists():
        return ("FAIL", "wrangler", f"not installed locally (pinned {pinned})", "npm --prefix deploy ci")
    rc, line = run_ver([str(local_bin), "--version"])
    if rc != 0:
        return ("FAIL", "wrangler", f"failed to run ({line})", "npm --prefix deploy ci")
    ver_str = fmt_ver(v) if (v := parse_ver(line)) else line
    if pinned and ver_str != pinned.lstrip("^~"):
        return ("FAIL", "wrangler", f"installed {ver_str} != pinned {pinned}", "npm --prefix deploy ci")
    return ("OK", "wrangler", f"{ver_str} (pinned local: deploy/node_modules/.bin/wrangler)", "")


def check_disc():
    for cand in DISC_CANDIDATES:
        if (cand / "PARAM.SFO").is_file():
            missing = [n for n in ("EBOOT.BIN", "ONLINE.BIN") if not (cand / "USRDIR" / n).is_file()]
            rel = cand.relative_to(ROOT)
            if missing:
                return ("FAIL", "disc", f"{rel} missing {', '.join(missing)}", "re-extract BCES-00005 disc into game/")
            return ("OK", "disc", f"{rel} (PARAM.SFO, EBOOT.BIN, ONLINE.BIN present)", "")
    return ("FAIL", "disc", "PS3_GAME not found under game/", "unpack your BCES-00005 PS3_GAME folder into game/PS3_GAME/")


def check_generated():
    gen = list((ROOT / "src" / "generated").glob("ppu_*.cpp"))
    if not gen:
        return ("FAIL", "src/generated", "no ppu_*.cpp translated sources", "make bootstrap")
    online = list((ROOT / "src" / "generated_online").glob("ppu_*.cpp"))
    return ("OK", "src/generated", f"{len(gen)} EBOOT + {len(online)} ONLINE PPU units", "")


def check_site():
    if not SITE_DIR.is_dir():
        return [("FAIL", "site/", f"{SITE_DIR.relative_to(ROOT)} missing", "make build")]
    online_src = bool(list((ROOT / "src" / "generated_online").glob("ppu_*.cpp")))
    newest_src = max(
        (
            p.stat().st_mtime
            for p in (ROOT / "src").rglob("*")
            if p.is_file()
            and "__pycache__" not in p.parts
            and (
                (p.parent == ROOT / "src" and p.name == "CMakeLists.txt")
                or ("runtime" in p.parts)
                or ("wasm" in p.parts and p.name != "index.html")
            )
        ),
        default=0,
    )
    out = []
    for name, req, hint in [
        ("index.html", True, "make build"), ("f1ce.js", True, "make build"),
        ("f1ce.wasm", True, "make build"), ("data_manifest.json", True, "make build"),
        ("seed_profiles.json", True, "make build"), ("online_warm.json", True, "make build"),
        ("f1ce_online.js", online_src, "make build" if online_src else "make bootstrap && make build"),
        ("f1ce_online.wasm", online_src, "make build" if online_src else "make bootstrap && make build"),
    ]:
        p = SITE_DIR / name
        if p.is_file() and p.stat().st_size > 0:
            stale = name.endswith(".wasm") and p.stat().st_mtime < newest_src
            br = SITE_DIR / f"{name}.br"
            if name.endswith(".wasm") and br.is_file() and int(br.stat().st_mtime) < int(p.stat().st_mtime):
                out.append(("FAIL", f"site/{name}.br", "stale .br older than .wasm (Worker would serve old wasm!)", f"rm -f {br.relative_to(ROOT)}"))
            if stale:
                out.append(("WARN", f"site/{name}", f"{fmt_size(p.stat().st_size)} (older than src/)", "make build"))
            else:
                out.append(("OK", f"site/{name}", fmt_size(p.stat().st_size), ""))
        else:
            out.append(("FAIL" if req else "WARN", f"site/{name}", "missing or empty", hint))
    if not (SITE_DIR / "PS3_GAME" / "PARAM.SFO").is_file():
        out.append(("WARN", "site/PS3_GAME", "symlink missing or broken", "make configure && make build"))
    else:
        out.append(("OK", "site/PS3_GAME", "linked to disc", ""))

    mpath = SITE_DIR / "data_manifest.json"
    if mpath.is_file():
        try:
            files = json.loads(mpath.read_text(encoding="utf-8")).get("files")
            if not isinstance(files, dict) or not files:
                out.append(("FAIL", "site/manifest", "empty or invalid 'files' map", "make build"))
            else:
                out.append(("OK", "site/manifest", f"{len(files)} disc files ({sum(files.values()) / (1 << 30):.2f} GiB)", ""))
        except (OSError, ValueError) as exc:
            out.append(("FAIL", "site/manifest", f"invalid JSON: {exc}", "make build"))
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--strict", action="store_true", help="treat WARN as FAIL")
    args = p.parse_args()

    checks = [check_tool(*t) for t in TOOLS] + [check_wrangler(), check_disc(), check_generated()] + check_site()
    fails = warns = 0
    for status, name, detail, fix in checks:
        print(f"[{status:4s}] {name:20s} {detail}")
        if fix and status != "OK":
            print(f"       fix: {fix}")
        fails += status == "FAIL"
        warns += status == "WARN"
    print(f"\nSummary: {len(checks) - fails - warns} ok, {warns} warn, {fails} fail")
    sys.exit(1 if fails or (args.strict and warns) else 0)


if __name__ == "__main__":
    main()
