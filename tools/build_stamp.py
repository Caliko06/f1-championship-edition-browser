#!/usr/bin/env python3
"""Build stamp: the engine commit a build was made from, in the wasm and in the staged page.

  build_stamp.py <repo> <out.cpp>                write out.cpp (only when it changes, so ninja relinks only on a new stamp):
                                                 const char f1ce_build_stamp[] = "fce-build=<sha12>[+dirty]";
  build_stamp.py --html <stamp.cpp> <in> <out>   copy index.html with <meta name="fce-build" content="..."> set to the stamp
  build_stamp.py --status [site_dir] [--json]    inspect staged page + wasm stamps against engine HEAD

The stamp is scoped to WASM_INPUTS (12 hex) plus +dirty only when a tracked WASM input differs from HEAD; non-C++ edits
(docs, tools, deploy, index.html) never rewrite build_stamp.cpp or trigger double-WASM ghost relinks. Read it back from
any wasm with `strings f1ce.wasm | grep fce-build=` or `stamp_of_wasm()`; the page prints it on its first log line.
"""
import json, os, pathlib, re, subprocess, sys

WASM_INPUTS = (
    "src/CMakeLists.txt",
    "src/runtime",
    "src/tools",
    "src/wasm/data_index.cpp",
    "src/wasm/data_range.cpp",
    "src/wasm/data_range.h",
    "src/wasm/data_boot.js",
    "src/wasm/pre_web.js",
    "src/wasm/data.cmake",
)

META = re.compile(r'(<meta name="fce-build" content=")[^"]*(")')
STAMP_HTML = re.compile(r'<meta name="fce-build" content="([^"]*)"')
STAMP_WASM = re.compile(rb'fce-build=([0-9a-f]+(?:\+dirty)?|nogit)')
TAIL_BYTES = 2 * 1024 * 1024


def _git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True)


def repo_head(repo):
    head = _git(repo, "rev-parse", "--short=12", "HEAD")
    if head.returncode != 0 or not head.stdout.strip():
        return "nogit"
    dirty = _git(repo, "--no-optional-locks", "status", "--porcelain", "--untracked-files=no").stdout.strip()
    return head.stdout.strip() + ("+dirty" if dirty else "")


def engine_stamp(repo):
    root = pathlib.Path(repo)
    inputs = [p for p in WASM_INPUTS if (root / p).exists()]
    sha = ""
    if inputs:
        r = _git(root, "log", "-n1", "--format=%h", "--abbrev=12", "--", *inputs)
        if r.returncode == 0:
            sha = r.stdout.strip()
    if not sha:
        r = _git(root, "rev-parse", "--short=12", "HEAD")
        if r.returncode != 0 or not r.stdout.strip():
            return "nogit"
        sha = r.stdout.strip()
    if inputs:
        dirty = _git(root, "--no-optional-locks", "status", "--porcelain", "--untracked-files=no", "--", *inputs).stdout.strip()
    else:
        dirty = _git(root, "--no-optional-locks", "status", "--porcelain", "--untracked-files=no").stdout.strip()
    return sha + ("+dirty" if dirty else "")


def stamp(repo):
    return engine_stamp(repo)


def read(cpp):
    m = re.search(r'"fce-build=([^"]+)"', pathlib.Path(cpp).read_text(encoding="utf-8"))
    return m.group(1) if m else "unknown"


def stamp_of_wasm(path):
    p = pathlib.Path(path)
    if not p.is_file():
        return "none"
    with p.open("rb") as f:
        f.seek(0, os.SEEK_END)
        size = f.tell()
        start = max(0, size - TAIL_BYTES)
        f.seek(start)
        m = STAMP_WASM.search(f.read())
        if m:
            return m.group(1).decode("ascii")
        if start > 0:
            f.seek(0)
            m = STAMP_WASM.search(f.read(start + 64))
            if m:
                return m.group(1).decode("ascii")
    return "none"


def stamp_of_html(path):
    p = pathlib.Path(path)
    if not p.is_file():
        return "none"
    m = STAMP_HTML.search(p.read_text(encoding="utf-8", errors="replace"))
    return m.group(1) if m else "none"


def site_status(repo, site_dir):
    root = pathlib.Path(repo)
    site = pathlib.Path(site_dir)
    head = repo_head(root)
    eng = engine_stamp(root)
    html_path = site / "index.html"
    page = stamp_of_html(html_path) if html_path.is_file() else "missing"
    wasms = {}
    for name in ("f1ce.wasm", "f1ce_online.wasm"):
        wp = site / name
        if wp.is_file():
            wasms[name] = stamp_of_wasm(wp)
    reasons = []
    if eng.endswith("+dirty"):
        reasons.append(f"engine inputs have uncommitted changes ({eng})")
    if page == "missing":
        reasons.append("site/index.html missing")
    else:
        if page.endswith("+dirty"):
            reasons.append(f"index.html built from dirty tree ({page})")
        if page != eng:
            reasons.append(f"index.html stamp {page} != engine {eng}")
    if not wasms:
        reasons.append("no staged .wasm files found")
    for name, wst in wasms.items():
        if wst.endswith("+dirty"):
            reasons.append(f"{name} built from dirty tree ({wst})")
        if wst != eng:
            reasons.append(f"{name} stamp {wst} != engine {eng}")
    present = ([page] if page != "missing" else []) + list(wasms.values())
    in_sync = (
        bool(wasms)
        and page != "missing"
        and not eng.endswith("+dirty")
        and all(s == eng and not s.endswith("+dirty") for s in present)
    )
    return {
        "head": head,
        "engine_head": eng,
        "page": page,
        "wasms": wasms,
        "in_sync": in_sync,
        "reasons": reasons,
    }


def main():
    args = sys.argv[1:]
    if args[:1] == ["--html"]:
        cpp, src, dst = args[1:4]
        html, n = META.subn(lambda m: m.group(1) + read(cpp) + m.group(2), pathlib.Path(src).read_text(encoding="utf-8"), count=1)
        if n != 1:
            sys.exit(f"build_stamp: no fce-build meta in {src}")
        pathlib.Path(dst).write_text(html, encoding="utf-8")
        return
    if "--status" in args:
        as_json = "--json" in args
        rest = [a for a in args if a not in ("--status", "--json")]
        repo = pathlib.Path(__file__).resolve().parents[1]
        site = pathlib.Path(rest[0]) if rest else repo / "build-wasm-web" / "site"
        if not site.is_absolute():
            site = repo / site
        st = site_status(repo, site)
        if as_json:
            print(json.dumps(st, indent=2))
            return
        print(f"head:        {st['head']}")
        print(f"engine_head: {st['engine_head']}")
        print(f"page:        {st['page']}")
        for name, wst in st["wasms"].items():
            print(f"{name + ':':12s} {wst}")
        print(f"in_sync:     {st['in_sync']}")
        for r in st["reasons"]:
            print(f"  reason: {r}")
        return
    repo, cpp = args[0:2]
    body = f'// generated by tools/build_stamp.py\nextern "C" const char f1ce_build_stamp[] = "fce-build={stamp(repo)}";\n'
    out = pathlib.Path(cpp)
    if not out.exists() or out.read_text(encoding="utf-8") != body:
        out.write_text(body, encoding="utf-8")


if __name__ == "__main__":
    main()
