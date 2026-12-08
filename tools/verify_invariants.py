#!/usr/bin/env python3
"""Executable architectural invariant checks for FCE.

Guards hard platform, OpSec, syntax, math-parity, schema, and OWNER fidelity
invariants in <1s (`make test`). Behavioral features are verified by live tests
(deploy/test_worker.mjs, tools/protocol_conformance.mjs, tools/e2e_prod_gate.mjs)
rather than brittle substring greps.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
failures: list[str] = []
passes: list[str] = []


def check(name: str, ok: bool, detail: str) -> None:
    tag = "PASS" if ok else "FAIL"
    print(f"{tag} {name}: {detail}")
    (passes if ok else failures).append(f"{name}: {detail}")


def main() -> int:
    rsx_gl = (ROOT / "src/runtime/rsx_gl.cpp").read_text()
    host_web = (ROOT / "src/runtime/host_web.cpp").read_text()
    plan_txt = (ROOT / "web/plan/plan.json").read_text()
    index_html = (ROOT / "src/wasm/index.html").read_text()
    data_range = (ROOT / "src/wasm/data_range.cpp").read_text()
    data_cmake = (ROOT / "src/wasm/data.cmake").read_text()
    pre_web = (ROOT / "src/wasm/pre_web.js").read_text()
    tracked_all = subprocess.check_output(["git", "ls-files"], cwd=ROOT, text=True).splitlines()

    # 1. RSX: no mod-32 phase-lock with UnitMemo (& 15) in upload_texture
    check(
        "rsx-no-vram-phaselock",
        "(g_frame + key) % 32" not in rsx_gl,
        "upload_texture has no mod-32 phase-lock with 16-frame UnitMemo",
    )

    # 2. RSX: WebGL2 additive passes (GL_ONE/GL_ONE) bypass shader sRGB pre-encode
    check(
        "rsx-additive-srgb-guard",
        "additive_blend" in rsx_gl and "!additive_blend" in rsx_gl,
        "GL_ONE/GL_ONE additive passes bypass shader sRGB pre-encode",
    )

    # 3. RSX: VAO excludes streamed g_ring.buf, no 16-frame LUT spike cadence, F1CE_NO_MSAA checks value != 0
    check(
        "rsx-vao-and-msaa-guards",
        "g_ring.buf) { can_vao = false;" in rsx_gl
        and "(g_frame & 15u)" not in rsx_gl
        and 'atoi(getenv("F1CE_NO_MSAA")) != 0' in rsx_gl,
        "rsx_gl excludes g_ring.buf from VAO cache, avoids (g_frame & 15u) LUT cadence, and checks F1CE_NO_MSAA != 0",
    )

    # 4. RSX: critical_pass checks real depth-enable reg 0x0A74 (not 0x0A6C)
    check(
        "rsx-critical-pass-depth-reg",
        "!(reg(0x0A74) & 1)" in rsx_gl and "!(reg(0x0A6C) & 1)" not in rsx_gl,
        "rsx_gl critical_pass uses depth-enable reg 0x0A74 (never 0x0A6C)",
    )

    # 5. Concurrency: no post-boot setenv/unsetenv in host_web.cpp (Emscripten pthread UB)
    check(
        "host-no-post-boot-setenv",
        "setenv(" not in host_web and "unsetenv(" not in host_web,
        "host_web.cpp performs zero post-boot setenv/unsetenv calls",
    )

    # 6. Zero swallowed errors (empty catch / .catch(()=>{}) / except: pass) across tracked JS/HTML/PY files
    audit_prefixes = ("src/wasm/", "src/tools/", "deploy/", "web/", "tools/")
    audit_exts = (".html", ".js", ".mjs", ".py")
    audit_skip = {"tools/verify_invariants.py", "deploy/test_worker.mjs", "tools/protocol_conformance.mjs"}
    audit_files = [
        f for f in tracked_all
        if f.startswith(audit_prefixes)
        and f not in audit_skip
        and f.endswith(audit_exts)
        and (ROOT / f).is_file()
    ]
    swallow_pats = (
        re.compile(r"catch\s*(?:\([^)]*\))?\s*\{\s*(?://[^\n]*|/\*[\s\S]*?\*/\s*)*\}"),
        re.compile(r"\.catch\(\s*(?:\([^)]*\)|[A-Za-z_$][\w$]*)\s*=>\s*\{\s*(?://[^\n]*|/\*[\s\S]*?\*/\s*)*\}\s*\)"),
        re.compile(r"except[^:]*:\s*(?:\n\s*)?pass\b"),
    )
    swallow_hits = []
    for rel in audit_files:
        txt = (ROOT / rel).read_text()
        for pat in swallow_pats:
            if pat.search(txt):
                swallow_hits.append(rel)
                break
    check(
        "no-swallowed-errors-prod",
        not swallow_hits,
        f"0 silent catch/except-pass across {len(audit_files)} tracked files in src/wasm/, src/tools/, deploy/, web/, tools/"
        if not swallow_hits else f"found in: {swallow_hits}",
    )

    # 7. Upload hygiene: deploy/upload.py uses TemporaryDirectory (no leaked mkdtemp dirs)
    upload_py = (ROOT / "deploy/upload.py").read_text()
    check(
        "upload-no-mkdtemp-leak",
        "TemporaryDirectory" in upload_py and "mkdtemp" not in upload_py,
        "deploy/upload.py cleans scratch dirs via TemporaryDirectory",
    )

    # 8. Lua 5.1-work hard limit: every function (including nested/anonymous) in hle_frontend.cpp kPatch <= 22 locals (crashes > 24)
    frontend_cpp = (ROOT / "src/runtime/hle_frontend.cpp").read_text()
    m_patch = re.search(r'kPatch\[\]\s*=\s*R"LUA\((.*?)\)LUA"', frontend_cpp, re.S)
    lua_src = m_patch.group(1) if m_patch else ""
    lua_clean = re.sub(r"--\[\[.*?\]\]", "", lua_src, flags=re.S)
    lua_clean = re.sub(r"--[^\n]*", "", lua_clean)
    lua_clean = re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', '""', lua_clean)
    lua_toks = list(re.finditer(r"\b(function|if|for|while|repeat|do|end|until|local)\b|([A-Za-z_][A-Za-z0-9_.]*)|([(),=])|\n", lua_clean))
    lua_stack, lua_fns = [], []
    ti = 0
    while ti < len(lua_toks):
        tok = lua_toks[ti].group(0)
        pos = lua_toks[ti].start()
        if tok == "function":
            ln = lua_clean[:pos].count("\n") + 1
            fname, tj = f"<anon@{ln}>", ti + 1
            if tj < len(lua_toks) and lua_toks[tj].group(2):
                fname = lua_toks[tj].group(2)
                tj += 1
                while tj < len(lua_toks) and lua_toks[tj].group(0) in (".", ":"):
                    tj += 2
            n_args = 0
            if tj < len(lua_toks) and lua_toks[tj].group(0) == "(":
                tj += 1
                while tj < len(lua_toks) and lua_toks[tj].group(0) != ")":
                    if lua_toks[tj].group(2):
                        n_args += 1
                    tj += 1
            lua_stack.append({"name": fname, "depth": 1, "locals": n_args})
            ti = tj + 1
            continue
        if lua_stack:
            if tok in ("if", "for", "while", "repeat"):
                if tok == "for":
                    lua_stack[-1]["locals"] += 3
                lua_stack[-1]["depth"] += 1
            elif tok == "do":
                prev_ln = lua_clean[lua_clean.rfind("\n", 0, pos) + 1:pos]
                if not re.search(r"\b(for|while)\b", prev_ln):
                    lua_stack[-1]["depth"] += 1
            elif tok in ("end", "until"):
                lua_stack[-1]["depth"] -= 1
                if lua_stack[-1]["depth"] == 0:
                    lua_fns.append(lua_stack.pop())
            elif tok == "local":
                if ti + 1 < len(lua_toks) and lua_toks[ti + 1].group(0) == "function":
                    lua_stack[-1]["locals"] += 1
                else:
                    tj = ti + 1
                    while tj < len(lua_toks) and lua_toks[tj].group(0) not in ("=", "\n"):
                        if lua_toks[tj].group(2):
                            lua_stack[-1]["locals"] += 1
                        tj += 1
        ti += 1
    worst_entry = max(lua_fns, key=lambda r: r["locals"]) if lua_fns else {"name": "", "locals": 0}
    worst_fn, worst_locals = worst_entry["name"], worst_entry["locals"]
    check(
        "lua-local-var-cap",
        bool(lua_src) and bool(lua_fns) and not lua_stack and worst_locals <= 22,
        f"max Lua locals across {len(lua_fns)} functions is {worst_locals} ({worst_fn}, cap <= 22 for Lua 5.1-work 24 limit)",
    )

    # 9. EM_JS blocks across all src/**/*.cpp must not contain regex literals with \n/\r escapes (breaks Emscripten acorn parser)
    emjs_bad = []
    emjs_blocks = 0
    for cpp_path in sorted((ROOT / "src").rglob("*.cpp")):
        if "generated" in cpp_path.parts:
            continue
        src_txt = cpp_path.read_text(errors="replace")
        for m in re.finditer(r"\bEM_JS\s*\(", src_txt):
            brace = src_txt.find("{", m.end())
            if brace < 0:
                continue
            depth = 0
            end = brace
            while end < len(src_txt):
                ch = src_txt[end]
                if ch == "{":
                    depth += 1
                elif ch == "}":
                    depth -= 1
                    if depth == 0:
                        break
                end += 1
            body = src_txt[brace : end + 1]
            emjs_blocks += 1
            cleaned = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/|'(?:\\.|[^'\\])*'|\"(?:\\.|[^\"\\])*\"|`(?:\\.|[^`\\])*`", " ", body)
            if re.search(r"(?<![A-Za-z0-9_$\)])/(?![/*])(?:\\.|[^/\\\n])*\\[nr](?:\\.|[^/\\\n])*/[gimsuvy]*", cleaned):
                emjs_bad.append(cpp_path.relative_to(ROOT).as_posix())
    check(
        "emjs-no-regex-escapes",
        emjs_blocks > 0 and not emjs_bad,
        f"0 regex literals with \\n/\\r across {emjs_blocks} EM_JS blocks in src/"
        if not emjs_bad else f"bad EM_JS regex in: {emjs_bad}",
    )

    # 10. Zero-slop web shell: no rejected HTML #launcher/autopilot, 5 real BCES00005 profiles seeded
    seed_path = ROOT / "src/wasm/seed_profiles.json"
    seed_ok = False
    if seed_path.exists():
        sd = json.loads(seed_path.read_text())
        seed_ok = len(sd.get("profiles", [])) == 5 and all(p["dir"].startswith("BCES00005") for p in sd["profiles"])
    no_slop = ("#launcher" not in index_html) and ("autopilotTick" not in index_html) and ("seed_profiles.json" in data_cmake)
    check(
        "web-zero-slop-seeded-profiles",
        no_slop and seed_ok,
        "index.html has no #launcher/autopilot slop and 5 real BCES00005 profiles are staged in data.cmake",
    )

    # 11. OWNER visual & CPU fidelity bar: FORCE_INLINE active, no -Oz outlining, 1080p + 4x MSAA + Motion Blur default, direct present
    ppu_h = (ROOT / "src/runtime/ppu_runtime.h").read_text()
    cmake_active = "\n".join(l.split("#", 1)[0] for l in (ROOT / "src/CMakeLists.txt").read_text().splitlines())
    data_cmake_active = "\n".join(l.split("#", 1)[0] for l in data_cmake.splitlines())
    fidelity_ok = (
        "__attribute__((noinline))" not in ppu_h
        and "-Oz" not in cmake_active
        and "-Oz" not in data_cmake_active
        and "name: 'Ultra',      scale: '1920x1080', aniso: '16'" in index_html
        and "ENV['F1CE_SCALE'] = '1920x1080'" in pre_web
        and "F1CE_NO_MSAA" not in index_html
        and "F1CE_MOTION_BLUR" not in index_html
        and "queuedBmp" not in index_html
    )
    check(
        "visual-and-cpu-fidelity-intact",
        fidelity_ok,
        "FORCE_INLINE active, no -Oz outlining, 1920x1080 + 4x MSAA + Motion Blur default, direct zero-drop present",
    )

    # 12. Tracked repo footprint <= 50% of 29,261,248 B baseline and spu_blocks.bin.z exists
    repo_bytes = sum(os.path.getsize(ROOT / f) for f in tracked_all if (ROOT / f).is_file())
    repo_cap = 14_630_624
    spu_z = (ROOT / "src/tools/spu_blocks.bin.z").is_file()
    check(
        "repo-footprint-50pct-cut",
        repo_bytes <= repo_cap and spu_z,
        f"{repo_bytes:,} B <= {repo_cap:,} B (50% of 29,261,248 B baseline), spu_blocks.bin.z={'present' if spu_z else 'MISSING'}",
    )

    # 13. Repo hygiene: no disc data, upstream clone, build trees or proof dirs tracked in git
    zones = ("up/", "dl/", "game/", "build-wasm-", "qa-out")
    disc_ext = (".elf", ".bin", ".self", ".sprx", ".wad", ".bik", ".7z", ".iso", ".pkg")
    leaked = [f for f in tracked_all if f.startswith(zones) or f.lower().endswith(disc_ext)]
    check(
        "repo-hygiene-no-disc-or-upstream",
        not leaked,
        "0 tracked files from up/, dl/, game/, build-wasm-*, qa-out or disc formats" if not leaked else f"tracked: {leaked[:5]}",
    )

    # 14. up/ is a read-only reference: pinned upstream commit, no local edits (skipped if not cloned)
    up = ROOT / "up"
    if (up / ".git").exists():
        up_head = subprocess.check_output(["git", "-C", str(up), "rev-parse", "--short=7", "HEAD"], text=True).strip()
        up_dirty = [l for l in subprocess.check_output(["git", "-C", str(up), "status", "--porcelain", "--untracked-files=no"], text=True).splitlines() if l.strip()]
        check("upstream-read-only", up_head == "ec02474" and not up_dirty, f"up/ at {up_head}, {len(up_dirty)} modified tracked files (want ec02474, 0)")

    # 15. Census names: every census/names_*.tsv data row has a V/I/U state in the header's state column
    bad_rows = []
    for tsv in sorted((ROOT / "census").glob("names_*.tsv")):
        rows = [l.rstrip("\n").split("\t") for l in tsv.read_text().splitlines() if l.strip() and not l.startswith("#")]
        hdr = rows[0]
        col = next((i for i, h in enumerate(hdr) if h in ("state", "status")), None)
        for n, r in enumerate(rows[1:], 2):
            if col is None or len(r) != len(hdr) or r[col] not in ("V", "I", "U"):
                bad_rows.append(f"{tsv.name}:{n}")
    check("census-names-viu-state", not bad_rows, "every names_*.tsv row has header-width columns and a V/I/U state" if not bad_rows else f"bad rows: {bad_rows[:6]}")

    # 16. plan.json rows: known state, and VERIFIED carries evidence
    plan = json.loads(plan_txt)
    states = {"VERIFIED", "TODO", "IN PROGRESS", "SKIPPED", "OPEN", "BLOCKED"}
    bad_plan = [
        f"step {s.get('n')}: {c.get('do', '')[:40]}"
        for s in plan["steps"]
        for c in s.get("checks", [])
        if c.get("state") not in states or (c.get("state") == "VERIFIED" and not str(c.get("ev", "")).strip())
    ]
    check("plan-rows-state-and-evidence", not bad_plan, "every plan.json row has a known state; VERIFIED rows carry ev" if not bad_plan else f"bad: {bad_plan[:4]}")

    # 17. Every qa-out/ proof path cited in web/plan/plan.json still exists when qa-out/ is present (hermetic on clean clones)
    cited = sorted(set(re.findall(r"qa-out/([A-Za-z0-9_.-]+)", plan_txt)))
    if (ROOT / "qa-out").is_dir():
        missing = []
        for entry in cited:
            if entry == "chill-":
                for track in ("monaco", "monza", "suzuka", "brazil", "canada", "melbourne"):
                    if not (ROOT / "qa-out" / f"chill-{track}").exists():
                        missing.append(f"qa-out/chill-{track}")
            elif not (ROOT / "qa-out" / entry).exists():
                missing.append(f"qa-out/{entry}")
        check(
            "plan-cited-proofs-intact",
            not missing,
            f"all {len(cited)} cited qa-out proof groups exist" if not missing else f"missing: {missing}",
        )
    else:
        check(
            "plan-cited-proofs-intact",
            True,
            f"skipped ({len(cited)} gitignored qa-out groups absent on clean checkout; tracked proofs checked separately)",
        )

    # 18. Every repo file cited as evidence by plan.json or census/*.json still exists
    cite_pat = re.compile(r"(?<![\w/.])((?:docs|census|web/shots|tools|deploy|src)/[A-Za-z0-9_./-]+\.(?:html|json|md|png|webp|jpg|tsv|py|mjs|cpp|sh|h)(?![A-Za-z]))")
    cite_src = plan_txt + "".join(f.read_text() for f in (ROOT / "census").glob("*.json"))
    dead = sorted({c for c in cite_pat.findall(cite_src) if not ((ROOT / c).exists() or (ROOT / "src" / c).exists())})
    check("plan-cited-repo-files-exist", not dead, "every repo file cited by plan.json / census/*.json exists" if not dead else f"missing: {dead[:6]}")

    # 19. Docs never restate test or check counts (they rot every time; run the command instead)
    count_pat = re.compile(r"[0-9]+/[0-9]+ (?:passed|pass|checks|live checks)|[0-9]+\+? live checks|\(`[0-9]+/[0-9]+`\)|\([0-9]+ (?:checks|tests|invariants)\b")
    count_hits = [f"{f}: {m.group(0)}" for f in tracked_all if f.endswith(".md") for m in count_pat.finditer((ROOT / f).read_text())]
    check("docs-no-restated-counts", not count_hits, "no hardcoded pass/check counts in docs" if not count_hits else f"found: {count_hits[:4]}")

    # 20. Browser JS syntax check (pre_web.js, data_boot.js, index.html inline <script>, data_range.cpp io_worker_src)
    js_blobs = [
        ("src/wasm/pre_web.js", pre_web),
        ("src/wasm/data_boot.js", (ROOT / "src/wasm/data_boot.js").read_text()),
    ]
    for idx, m in enumerate(re.finditer(r"<script[^>]*>(.*?)</script>", index_html, re.S), 1):
        if m.group(1).strip():
            js_blobs.append((f"src/wasm/index.html#<script:{idx}>", m.group(1)))
    m_worker = re.search(r'io_worker_src\[\]\s*=\s*R"JS\((.*?)\)JS"', data_range, re.S)
    if m_worker:
        js_blobs.append(("src/wasm/data_range.cpp#io_worker_src", m_worker.group(1)))
    js_bad = []
    with tempfile.TemporaryDirectory(prefix="fce-jschk-") as td:
        for idx, (label, code) in enumerate(js_blobs):
            p = Path(td) / f"s{idx}.js"
            p.write_text(code, encoding="utf-8")
            r = subprocess.run(["node", "--check", str(p)], capture_output=True, text=True)
            if r.returncode != 0:
                js_bad.append(f"{label}: {r.stderr.strip().splitlines()[-1] if r.stderr.strip() else 'syntax error'}")
    check(
        "browser-js-syntax-valid",
        bool(m_worker) and not js_bad,
        f"all {len(js_blobs)} browser JS sources pass node --check" if not js_bad else "; ".join(js_bad[:2]),
    )

    # 21. BRC grid math parity across stage_brc.py, deploy/upload.py, data_range.cpp, and index.html (real extracted JS)
    sys.path.insert(0, str(ROOT / "tools"))
    sys.path.insert(0, str(ROOT / "deploy"))
    import stage_brc as _stage_brc
    import upload as _upload
    grid_samples = [0, 1, (1 << 20) - 1, 1 << 20, (1 << 20) + 1, (4 << 20) - 1, 4 << 20, (4 << 20) + 1, 8 << 20, 375 << 20]
    m_dr_grid = re.search(
        r"(const GRID\s*=[^\n]+\nconst gridIndex\s*=[^\n]+\nconst gridSpan\s*=[^\n]+)",
        m_worker.group(1) if m_worker else "",
    )
    m_html_grid = re.search(r"(const gridSpans\s*=[\s\S]*?\.filter\([^\n]+\);)", index_html)
    grid_parity = False
    grid_detail = "missing GRID/gridIndex/gridSpan in data_range.cpp or gridSpans in index.html"
    if m_dr_grid and m_html_grid:
        js_harness = (
            "const sizes = JSON.parse(process.argv[1]);\n"
            + m_dr_grid.group(1) + "\n"
            + m_html_grid.group(1) + "\n"
            + "const out = sizes.map((sz) => {\n"
            + "  const sp = gridSpans(sz);\n"
            + "  for (let i = 0; i < sp.length; i++) {\n"
            + "    const gs = gridSpan(i, sz);\n"
            + "    if (gs[0] !== sp[i][0] || gs[1] !== sp[i][1] || gridIndex(sp[i][0]) !== i) process.exit(2);\n"
            + "  }\n"
            + "  return sp;\n"
            + "});\n"
            + "console.log(JSON.stringify(out));\n"
        )
        js_grid_ok = subprocess.run(["node", "-e", js_harness, json.dumps(grid_samples)], capture_output=True, text=True)
        if js_grid_ok.returncode == 0:
            js_grids = json.loads(js_grid_ok.stdout)
            grid_parity = True
            for sz, jg in zip(grid_samples, js_grids):
                py_g = [list(x) for x in _stage_brc.grid(sz)]
                if py_g != jg or len(py_g) != _upload.grid_count(sz):
                    grid_parity = False
                    grid_detail = f"mismatch at size={sz}: py={py_g} js={jg}"
                    break
            if grid_parity:
                grid_detail = f"stage_brc.grid, upload.grid_count, and extracted data_range.cpp/index.html JS agree on {len(grid_samples)} boundary sizes"
        else:
            grid_detail = f"node eval failed (rc={js_grid_ok.returncode}): {js_grid_ok.stderr.strip()[:160]}"
    check("brc-grid-math-parity", grid_parity, grid_detail)

    # 22. OpSec hygiene: no personal home paths, private/Tailscale SSH hosts, piracy links, secrets, or .claude/ gitlinks
    opsec_bad = [f for f in tracked_all if f.startswith(".claude/")]
    opsec_bin_ext = {".webp", ".png", ".jpg", ".jpeg", ".gif", ".ico", ".wasm", ".bin", ".z", ".mp3", ".wav", ".pdf"}
    opsec_pats = (
        ("personal_home_path", re.compile(r"(?<![A-Za-z0-9_:])(?:/Users/|/home/)(?!00000001/|user/)[A-Za-z0-9._-]+/")),
        ("tailscale_or_ssh_host", re.compile(r"\b100\.\d{1,3}\.\d{1,3}\.\d{1,3}\b|\bssh\s+[a-z0-9._-]+@(?!host\b|example\b)|\bid_(?:rsa|ed25519|ecdsa)\b")),
        ("piracy_source", re.compile(r"archive\.org|aria2c\s+torrent|\bBitTorrent\b", re.I)),
        ("secret_material", re.compile(r"\b(?:ghp_|gho_|AKIA)[A-Za-z0-9]{16,}|-----BEGIN [A-Z ]*PRIVATE KEY-----")),
    )
    for rel in tracked_all:
        if rel in ("tools/verify_invariants.py", "SECURITY.md", "CONTRIBUTING.md"):
            continue
        fp = ROOT / rel
        if not fp.is_file() or fp.suffix.lower() in opsec_bin_ext or fp.stat().st_size > 2_000_000:
            continue
        txt = fp.read_text(errors="replace")
        for label, pat in opsec_pats:
            if pat.search(txt):
                opsec_bad.append(f"{rel} ({label})")
                break
    check(
        "opsec-no-personal-leaks",
        not opsec_bad,
        f"0 personal paths, private SSH/IPs, piracy refs, secrets, or .claude/ entries across {len(tracked_all)} tracked paths"
        if not opsec_bad else f"found: {opsec_bad[:6]}",
    )

    # 23. re.toml manifest is valid TOML with repo-relative paths (hermetic re-bridge / re-rsi compatibility)
    re_toml_path = ROOT / "re.toml"
    re_toml_ok = False
    re_toml_detail = "missing re.toml"
    if re_toml_path.is_file():
        rt_data = tomllib.loads(re_toml_path.read_text(encoding="utf-8"))
        proj = rt_data.get("project") or {}
        imgs = rt_data.get("images") or []
        img_names = {im.get("name") for im in imgs}
        paths = [p for p in (proj.get("wasm"), proj.get("decomp_dir"), *(im.get("path") for im in imgs)) if p]
        bad_paths = [p for p in paths if os.path.isabs(p) or p.startswith("~") or ".." in Path(p).parts]
        re_toml_ok = (
            bool(proj.get("name"))
            and proj.get("arch") == "ppc64"
            and {"EBOOT.elf", "ONLINE.elf"}.issubset(img_names)
            and not bad_paths
        )
        re_toml_detail = (
            f"re.toml valid ({len(imgs)} images: {', '.join(im.get('name', '?') for im in imgs)}, all paths repo-relative)"
            if re_toml_ok else f"invalid project/images or non-relative paths: {bad_paths}"
        )
    check("re-toml-valid-and-relative", re_toml_ok, re_toml_detail)

    total = len(passes) + len(failures)
    print(f"\n{total - len(failures)} passed, {len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
