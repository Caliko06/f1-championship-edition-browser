#!/usr/bin/env python3
"""One-shot repository status briefing for FCE (stdlib only, <1s).

Replaces 10-15 exploratory reads/greps with a single compact (<45-line) snapshot:
  python3 tools/agent_brief.py                   # repo map, prod vs local, open gates, proofs, latest telemetry
  python3 tools/agent_brief.py path/to/a.log ... # same + specific telemetry logs
"""
from datetime import datetime, timezone
import glob, json, os, re, statistics, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(cmd):
    try:
        return subprocess.check_output(cmd, cwd=ROOT, text=True, stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.SubprocessError) as err:
        print(f"agent_brief: {' '.join(cmd)} failed: {err}", file=sys.stderr)
        return ""


def load_json(rel_path):
    full = os.path.join(ROOT, rel_path)
    if not os.path.isfile(full):
        return None, None
    try:
        with open(full, "r", encoding="utf-8") as f:
            raw = f.read().strip()
        if not raw:
            return None, f"{rel_path}: empty file"
        return json.loads(raw), None
    except (OSError, ValueError) as err:
        print(f"agent_brief: failed reading {rel_path}: {err}", file=sys.stderr)
        return None, f"{rel_path}: {err}"


def fmt_mtime(ts):
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%m-%d %H:%MZ")


def summarize_log(path):
    with open(path, "r", errors="replace") as f:
        lines = [l.rstrip() for l in f]
    if not lines:
        return f"  {os.path.basename(path)}: empty"
    hdr = lines[0]
    ua = "iPhone" if "iPhone" in hdr else "Mobile" if "Mobile" in hdr else "Desktop"
    m_cores = re.search(r"cores=(\d+)", hdr)
    cores = m_cores.group(1) if m_cores else "?"
    fps_vals, worst_vals, net_events = [], [], []
    cur_t = "0.0"
    for l in lines:
        if l.startswith("[perf] t="):
            m = re.search(r"t=([\d.]+)\s+fps=([\d.]+)\s+worst=([\d.]+)", l)
            if m:
                cur_t = m.group(1)
                fps, worst = float(m.group(2)), float(m.group(3))
                if fps > 0:
                    fps_vals.append(fps)
                    worst_vals.append(worst)
        elif any(k in l for k in ("[net] joined", "[net] lobby ready:", "[net] race start", "[net] room connection lost", "FATAL:")):
            net_events.append(f"t={cur_t}s {l.split('] ', 1)[-1][:70]}")
    text = "\n".join(lines)
    slow = text.count("pacing: slow frame")
    rsx_j = text.count("RSX: closing jump")
    aud = [l for l in lines if "audio out: 10 s:" in l]
    last_aud = aud[-1].split("audio out: 10 s:", 1)[-1].strip()[:80] if aud else "n/a"
    fps_s = (f"min={min(fps_vals):.0f} med={statistics.median(fps_vals):.0f} max={max(fps_vals):.0f} worst={max(worst_vals):.0f}ms"
             if fps_vals else "no frames")
    out = [
        f"  [{ua} c={cores}] {os.path.basename(path)} ({len(lines)}L): FPS {fps_s} | slow={slow} jumps={rsx_j}",
        f"    audio: {last_aud}",
    ]
    if net_events:
        out.append("    net: " + " | ".join(net_events[:3]))
    return "\n".join(out)


def print_prod_vs_local():
    src_m = max((os.path.getmtime(p) for p in glob.glob(os.path.join(ROOT, "src/runtime/*.cpp"))), default=0)
    prod, prod_err = load_json("qa-out/e2e-prod-live/report.json")
    prod_wasm = ((prod or {}).get("gates") or {}).get("contracts", {}).get("wasm", {})
    prod_ts = str((prod or {}).get("startedAt", ""))[:16].replace("T", " ")
    print(f"prod vs local (prod report: {prod_ts + 'Z' if prod_ts else 'missing'}):")
    if prod_err:
        print(f"  ERROR: {prod_err}")
    for name in ("f1ce.wasm", "f1ce_online.wasm"):
        wp = os.path.join(ROOT, "build-wasm-web/site", name)
        p_bytes = (prod_wasm.get(name) or {}).get("bytes")
        if not os.path.isfile(wp):
            print(f"  {name:16} local=MISSING | prod={p_bytes or 'n/a'} [BUILD NEEDED]")
            continue
        st = os.stat(wp)
        fresh = "fresh" if st.st_mtime >= src_m else "STALE"
        if p_bytes is None:
            sync = "[NO PROD DATA]"
        elif st.st_size == p_bytes:
            sync = "[IN SYNC]"
        else:
            sync = f"[DEPLOY NEEDED {st.st_size - p_bytes:+,} B]"
        print(f"  {name:16} local={st.st_size:,} B ({fmt_mtime(st.st_mtime)}, {fresh}) vs prod={p_bytes:,} B {sync}"
              if p_bytes is not None else
              f"  {name:16} local={st.st_size:,} B ({fmt_mtime(st.st_mtime)}, {fresh}) vs prod=n/a {sync}")


def print_open_gates():
    plan, err = load_json("web/plan/plan.json")
    print("open gates (web/plan/plan.json):")
    if err or not plan:
        print(f"  ERROR: {err or 'missing web/plan/plan.json'}")
        return
    rows = [
        (s.get("n"), c.get("state", "?"), c.get("do", ""))
        for s in plan.get("steps", [])
        for c in s.get("checks", [])
        if c.get("state") not in ("VERIFIED", "SKIPPED")
    ]
    if not rows:
        print("  none (all gates VERIFIED or SKIPPED)")
        return
    for step_n, state, desc in rows:
        print(f"  S{step_n} [{state}] {desc[:92]}")


def print_latest_proofs():
    print("latest proofs:")
    e2e_cands = sorted(glob.glob(os.path.join(ROOT, "qa-out/e2e-*/report.json")), key=os.path.getmtime)
    e2e_rel = os.path.relpath(e2e_cands[-1], ROOT) if e2e_cands else "qa-out/e2e-gate-run/report.json"
    e2e_label = os.path.basename(os.path.dirname(e2e_rel))
    e2e, e2e_err = load_json(e2e_rel)
    if e2e_err:
        print(f"  {e2e_label:14}: ERROR ({e2e_err})")
    elif e2e:
        g = e2e.get("gates") or {}
        c_ms = g.get("contracts", {}).get("ms", "?")
        pr = g.get("practice", {})
        gp = g.get("gp", {})
        p2p = (gp.get("p2p") or {}).get("hostPair", "?")
        rtt = ((gp.get("p2p") or {}).get("host") or {}).get("p2pRttMs", "?")
        ts = str(e2e.get("startedAt", ""))[:16].replace("T", " ")
        verdict = "PASS" if e2e.get("ok") else "FAIL"
        print(f"  {e2e_label:14}: {verdict} ({ts}Z) | contracts {c_ms}ms | practice {pr.get('secs','?')}s | gp {gp.get('secs','?')}s p2p={p2p} rtt={rtt}ms fps={gp.get('hostMeanFps','?')}/{gp.get('joinMeanFps','?')}")
    else:
        print("  e2e           : none")

    perf_files = sorted(glob.glob(os.path.join(ROOT, "qa-out/perf1080-*/run-*/result.json")), key=os.path.getmtime)
    if not perf_files:
        print("  perf1080      : none")
        return
    latest_dir = os.path.dirname(os.path.dirname(perf_files[-1]))
    latest_runs = sorted(p for p in perf_files if os.path.dirname(os.path.dirname(p)) == latest_dir)
    dir_name = os.path.basename(latest_dir)
    parts = []
    for p in latest_runs:
        rel = os.path.relpath(p, ROOT)
        d, err = load_json(rel)
        rn = os.path.basename(os.path.dirname(p))
        if err or not d:
            parts.append(f"{rn}=ERR({err})")
            continue
        rf = d.get("race_fps") or {}
        parts.append(f"{rn}: mean={rf.get('mean','?')} min={rf.get('min','?')} worst={rf.get('worst_ms','?')}ms spikes={rf.get('spikes','?')}/{rf.get('n','?')}")
    print(f"  {dir_name}: " + " | ".join(parts))


def main():
    print("=== FCE AGENT BRIEF ===")
    print("branch:", run(["git", "rev-parse", "--abbrev-ref", "HEAD"]), "| dirty:", len(run(["git", "status", "-s"]).splitlines()))
    print("recent commits:")
    for l in run(["git", "log", "-n", "4", "--oneline"]).splitlines():
        print(" ", l[:104])
    print("key map (Desktop-Only Online; mobile paused):")
    print("  online/worker : deploy/{worker,room,practice}.mjs (single source of truth; dev_server.mjs local; serve.py proxies /room*,/rooms*,/practice*)")
    print("  client/ui     : src/runtime/{hle_net,hle_online_qa}.cpp | src/wasm/index.html | src/tools/recomp.py (~933 ONLINE)")
    print("  workflows     : make build | make test && make rsi | make perf1080 (quiet) | make verify-live (parallel E2E/OPFS/saves) | make break (players-break-it) | make serve")
    print("  live beacons  : deploy/read_telemetry.sh [YYYY-MM-DD]")
    print_prod_vs_local()
    print_open_gates()
    print_latest_proofs()
    site_dir = os.path.join(ROOT, "build-wasm-web/site")
    mf, _ = load_json("build-wasm-web/site/data_manifest.json")
    brc_n = len((mf or {}).get("brc") or [])
    stale_br = [
        f for f in ("f1ce.wasm", "f1ce_online.wasm")
        if os.path.isfile(os.path.join(site_dir, f))
        and os.path.isfile(os.path.join(site_dir, f + ".br"))
        and int(os.path.getmtime(os.path.join(site_dir, f + ".br"))) < int(os.path.getmtime(os.path.join(site_dir, f)))
    ]
    print(f"site hygiene: manifest brc={brc_n} | stale .wasm.br={stale_br or 'none'}")

    explicit_logs = sys.argv[1:]
    if explicit_logs:
        logs = explicit_logs
    else:
        cands = sorted(glob.glob(os.path.expanduser("~/Downloads/fce-telemetry-*.log")), key=os.path.getmtime, reverse=True)
        logs = cands[:1]
    if logs:
        print("telemetry:")
        for p in logs:
            if os.path.isfile(p):
                print(summarize_log(p))
            else:
                print(f"  MISSING: {p}", file=sys.stderr)


if __name__ == "__main__":
    main()
