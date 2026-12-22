#!/usr/bin/env python3
"""Upstream patch registry, generated from git: what our src/ changed in the community recomp, per file and function.

    python3 tools/patches.py           # rewrite census/patches.tsv
    python3 tools/patches.py --check   # exit 1 if it is stale (make test)

Base: commit 73d1527 is upstream @ ec02474 copied verbatim into src/ (generated/ and input/ excluded), so every
difference from it is ours and the registry needs only git, never up/. The why of a row: git log 73d1527.. -- <path>.

Columns: path, state, regions.
  same      byte-identical to upstream: take the new upstream file as is
  modified  regions = the functions our hunks sit in (git's C++/Python hunk headers), in file order
  dropped   upstream file we deleted (not built for the web)
  ours      file upstream does not have
Regions name functions, never line numbers, so a row only changes when a patch reaches a new function.
"""
import os, re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TSV = ROOT / "census/patches.tsv"
BASE = "73d1527"
ATTRS = "*.cpp diff=cpp\n*.h diff=cpp\n*.inl diff=cpp\n*.py diff=python\n"
IDENT = re.compile(r"([A-Za-z_~][\w:~]*)\s*\(\s*(\w*)")
LAST_IDENT = re.compile(r"([A-Za-z_]\w*)\s*(?:\[[^]]*\])?\s*$")


def git(*args, attrs=None):
    pre = ["-c", f"core.attributesFile={attrs}"] if attrs else []
    return subprocess.check_output(["git", *pre, *args], cwd=ROOT, text=True, errors="replace")


def region(header):
    """Hunk header text -> function name ('s32 run_dir(PPUContext& c' -> run_dir); '(top)' before the first one."""
    h = header.strip()
    if not h:
        return "(top)"
    eq, paren = h.find("="), h.find("(")
    if eq >= 0 and (paren < 0 or eq < paren):  # a global's initializer: 'const char* g_x = getenv(' -> g_x
        m = LAST_IDENT.search(h[:eq])
        if m:
            return m.group(1)
    m = IDENT.search(h)
    if not m:
        return re.sub(r"\s*[{;].*$", "", h)[:48]
    name, arg = m.groups()
    return f"{name}({arg})" if name.isupper() and arg else name  # HLE_FUNC(cellPadGetData), not HLE_FUNC


def build():
    names = lambda *a: set(filter(None, git(*a).split("\0")))
    base = names("ls-tree", "-r", "-z", "--name-only", BASE, "--", "src")
    head = names("ls-files", "-z", "src")
    changed = names("diff", "-z", "--name-only", BASE, "--", "src") & head & base
    with tempfile.NamedTemporaryFile("w", suffix=".attrs", delete=False) as f:
        f.write(ATTRS)
    try:
        hunks = {p: [] for p in changed}
        if changed:
            cur = None
            diff_out = git(
                "-c", "core.quotePath=false", "diff", "-U0", "--no-renames", BASE, "--", *sorted(changed),
                attrs=f.name,
            )
            for line in diff_out.splitlines():
                if line.startswith("diff --git "):
                    # "diff --git a/<p> b/<p>" -> split on " b/" using exact match against changed
                    rest = line[11:]
                    mid = len(rest) // 2
                    cand = rest[2:mid] if rest.startswith("a/") and rest[mid:mid + 3] == " b/" else None
                    cur = cand if cand in hunks else None
                elif cur is not None and line.startswith("@@"):
                    r = region(line.split("@@", 2)[2])
                    if r not in hunks[cur]:
                        hunks[cur].append(r)
        rows = []
        for path in sorted(base | head):
            if path in base and path not in head:
                rows.append((path, "dropped", "-"))
            elif path not in base:
                rows.append((path, "ours", "-"))
            elif path not in changed:
                rows.append((path, "same", "-"))
            else:
                rows.append((path, "modified", "; ".join(hunks[path]) or "(binary)"))
    finally:
        os.unlink(f.name)
    return rows


def has_base():
    return subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"{BASE}^{{commit}}"],
        cwd=ROOT,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    ).returncode == 0


def check_shallow():
    if not TSV.exists():
        print("FAIL patches registry missing: census/patches.tsv")
        return 1
    lines = TSV.read_text().splitlines()
    if not lines or lines[0] != "path\tstate\tregions":
        print("FAIL patches registry header invalid: census/patches.tsv")
        return 1
    valid_states = {"same", "modified", "dropped", "ours"}
    rows = []
    for lineno, line in enumerate(lines[1:], 2):
        parts = line.split("\t")
        if len(parts) != 3 or parts[1] not in valid_states or not parts[0]:
            print(f"FAIL patches registry malformed row at line {lineno}: {line!r}")
            return 1
        rows.append(tuple(parts))
    present = {p for p, s, _ in rows if s != "dropped"}
    head = set(filter(None, git("ls-files", "-z", "src").split("\0")))
    if present != head:
        extra = sorted(head - present)
        missing = sorted(present - head)
        print(
            f"FAIL patches registry out of sync with tracked src/ "
            f"(unregistered={extra[:5]}, missing={missing[:5]})"
        )
        return 1
    count = {s: sum(r[1] == s for r in rows) for s in ("same", "modified", "dropped", "ours")}
    summary = ", ".join(f"{n} {s}" for s, n in count.items())
    print(f"PASS patches registry: {summary} vs upstream @ ec02474 (tracked src/ verified; base {BASE} absent in shallow/clean history)")
    return 0


def run_check(check_only=True, fix=False, quiet=False):
    if not has_base():
        if check_only and not fix:
            rc = check_shallow()
            return rc, "patches shallow check"
        msg = f"FAIL cannot regenerate census/patches.tsv: base commit {BASE} is not in git history"
        print(msg)
        return 1, msg
    rows = build()
    tsv = "path\tstate\tregions\n" + "".join("\t".join(r) + "\n" for r in rows)
    count = {s: sum(r[1] == s for r in rows) for s in ("same", "modified", "dropped", "ours")}
    summary = ", ".join(f"{n} {s}" for s, n in count.items())
    stale = not TSV.exists() or TSV.read_text() != tsv
    if check_only and not fix:
        if stale:
            msg = "FAIL patches registry stale: census/patches.tsv (run python3 tools/patches.py)"
            print(msg)
            return 1, msg
        msg = f"PASS patches registry: {summary} vs upstream @ ec02474"
        if not quiet:
            print(msg)
        return 0, msg
    if stale:
        TSV.write_text(tsv)
    if fix:
        msg = (f"FIXED patches registry: census/patches.tsv ({summary})" if stale
               else f"PASS patches registry: {summary} vs upstream @ ec02474")
        if not quiet or stale:
            print(msg)
        return 0, msg
    msg = f"wrote census/patches.tsv: {summary} vs upstream @ ec02474 (base {BASE})"
    print(msg)
    return 0, msg


def main():
    rc, _ = run_check(
        check_only="--check" in sys.argv,
        fix="--fix" in sys.argv,
        quiet="--quiet" in sys.argv or "-q" in sys.argv,
    )
    return rc


if __name__ == "__main__":
    sys.exit(main())
