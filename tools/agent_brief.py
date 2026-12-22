#!/usr/bin/env python3
"""One-shot repository status briefing for FCE (stdlib only, <1s).

Replaces 10-15 exploratory reads/greps with a single compact (<45-line) snapshot:
  python3 tools/agent_brief.py                   # repo map, prod vs local, open gates, proofs, latest telemetry
  python3 tools/agent_brief.py --json            # machine-readable JSON snapshot
  python3 tools/agent_brief.py path/to/a.log ... # same + specific telemetry logs
"""
import argparse
from datetime import datetime, timezone
import glob, json, os, re, statistics, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_stamp

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SITE_DIR = os.path.join(ROOT, "build-wasm-web/site")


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


def wasm_freshness(wasm_stamp, engine_head):
    if wasm_stamp == engine_head and not engine_head.endswith("+dirty"):
        return "FRESH"
    if wasm_stamp.split("+", 1)[0] != engine_head.split("+", 1)[0]:
        return "STALE"
    return "DIRTY"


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


def commits_ahead(ref):
    if not ref:
        return None
    base = ref.split("+", 1)[0]
    if not base or base in ("none", "nogit", "missing"):
        return None
    out = run(["git", "rev-list", "--count", f"{base}..HEAD"])
    return int(out) if out.isdigit() else None


def collect_prod_vs_local(site_st):
    dep, dep_err = load_json("qa-out/deploy-live/report.json")
    prod, prod_err = load_json("qa-out/e2e-prod-live/report.json")
    if dep and not dep_err:
        prod_wasm = {k: {"bytes": v} for k, v in (dep.get("wasms") or {}).items()}
        prod_ts = str(dep.get("deployedAt", ""))[:16].replace("T", " ")
        prod_stamp = dep.get("stamp")
        prod_head = dep.get("head") or prod_stamp
        prod_err = None
    else:
        prod_wasm = ((prod or {}).get("gates") or {}).get("contracts", {}).get("wasm", {})
        prod_ts = str((prod or {}).get("startedAt", ""))[:16].replace("T", " ")
        prod_stamp = (prod or {}).get("build")
        prod_head = (prod or {}).get("head") or prod_stamp
    ahead = commits_ahead(prod_head)
    eng = site_st["engine_head"]
    items = []
    for name in ("f1ce.wasm", "f1ce_online.wasm"):
        wp = os.path.join(SITE_DIR, name)
        p_bytes = (prod_wasm.get(name) or {}).get("bytes")
        if not os.path.isfile(wp):
            items.append({
                "name": name,
                "present": False,
                "local_bytes": None,
                "mtime": None,
                "stamp": "missing",
                "engine_head": eng,
                "freshness": "MISSING",
                "prod_bytes": p_bytes,
                "sync": "BUILD NEEDED",
            })
            continue
        st = os.stat(wp)
        wst = site_st["wasms"].get(name, "none")
        fresh = wasm_freshness(wst, eng)
        if p_bytes is None:
            sync = "NO PROD DATA"
        elif st.st_size == p_bytes and (not prod_stamp or prod_stamp == wst):
            sync = "IN SYNC"
        elif st.st_size == p_bytes:
            sync = f"STAMP {prod_stamp}->{wst}"
        else:
            sync = f"DEPLOY NEEDED {st.st_size - p_bytes:+,} B"
        items.append({
            "name": name,
            "present": True,
            "local_bytes": st.st_size,
            "mtime": fmt_mtime(st.st_mtime),
            "stamp": wst,
            "engine_head": eng,
            "freshness": fresh,
            "prod_bytes": p_bytes,
            "sync": sync,
        })
    return {
        "prod_report_at": (prod_ts + "Z") if prod_ts else None,
        "prod_stamp": prod_stamp,
        "prod_head": prod_head,
        "commits_ahead_of_prod": ahead,
        "prod_error": prod_err,
        "page_stamp": site_st["page"],
        "engine_head": eng,
        "in_sync": site_st["in_sync"],
        "items": items,
    }


def print_prod_vs_local(data=None):
    if data is None:
        data = collect_prod_vs_local(build_stamp.site_status(ROOT, SITE_DIR))
    prod_ts = data["prod_report_at"] or "missing"
    prod_meta = f"prod={data['prod_stamp']} @ {prod_ts}" if data.get("prod_stamp") else f"prod report: {prod_ts}"
    if data.get("commits_ahead_of_prod") is not None:
        prod_meta += f" (+{data['commits_ahead_of_prod']} commits)"
    print(f"prod vs local ({prod_meta}, page={data['page_stamp']}, engine={data['engine_head']}):")
    if data["prod_error"]:
        print(f"  ERROR: {data['prod_error']}")
    for it in data["items"]:
        name = it["name"]
        p_bytes = it["prod_bytes"]
        if not it["present"]:
            print(f"  {name:16} local=MISSING | prod={p_bytes or 'n/a'} [BUILD NEEDED]")
            continue
        prod_s = f"{p_bytes:,} B" if p_bytes is not None else "n/a"
        print(
            f"  {name:16} local={it['local_bytes']:,} B ({it['mtime']}) "
            f"stamp={it['stamp']} vs engine={it['engine_head']} [{it['freshness']}] | prod={prod_s} [{it['sync']}]"
        )


def collect_open_gates():
    plan, err = load_json("web/plan/plan.json")
    if err or not plan:
        return {"error": err or "missing web/plan/plan.json", "rows": []}
    rows = [
        {"step": s.get("n"), "state": c.get("state", "?"), "do": c.get("do", "")}
        for s in plan.get("steps", [])
        for c in s.get("checks", [])
        if c.get("state") not in ("VERIFIED", "SKIPPED")
    ]
    return {"error": None, "rows": rows}


def print_open_gates(data=None):
    if data is None:
        data = collect_open_gates()
    print("open gates (web/plan/plan.json):")
    if data["error"]:
        print(f"  ERROR: {data['error']}")
        return
    if not data["rows"]:
        print("  none (all gates VERIFIED or SKIPPED)")
        return
    for r in data["rows"]:
        print(f"  S{r['step']} [{r['state']}] {r['do'][:92]}")


def collect_latest_proofs():
    e2e_cands = sorted(glob.glob(os.path.join(ROOT, "qa-out/e2e-*/report.json")), key=os.path.getmtime)
    vl_parts = [os.path.join(ROOT, f"qa-out/verify-live/e2e-{k}/report.json") for k in ("contracts", "picture", "practice", "gp")]
    vl_present = [p for p in vl_parts if os.path.isfile(p)]
    vl_mtime = max((os.path.getmtime(p) for p in vl_present), default=0)
    e2e_mtime = os.path.getmtime(e2e_cands[-1]) if e2e_cands else 0

    e2e_out = None
    if vl_present and vl_mtime >= e2e_mtime:
        merged_gates, ok_all, latest_ts = {}, True, ""
        for p in vl_present:
            d, err = load_json(os.path.relpath(p, ROOT))
            if err or not d:
                ok_all = False
                continue
            ok_all = ok_all and bool(d.get("ok"))
            merged_gates.update(d.get("gates") or {})
            latest_ts = max(latest_ts, str(d.get("startedAt", ""))[:16].replace("T", " "))
        pr, gp, pic = merged_gates.get("practice", {}), merged_gates.get("gp", {}), merged_gates.get("picture", {})
        e2e_out = {
            "label": "verify-live",
            "ok": ok_all,
            "started_at": (latest_ts + "Z") if latest_ts else "?",
            "contracts_ms": merged_gates.get("contracts", {}).get("ms"),
            "picture_ratio": pic.get("ratio"),
            "practice_secs": pr.get("secs"),
            "gp_secs": gp.get("secs"),
            "p2p_pair": (gp.get("p2p") or {}).get("hostPair"),
            "p2p_rtt_ms": ((gp.get("p2p") or {}).get("host") or {}).get("p2pRttMs"),
            "host_mean_fps": gp.get("hostMeanFps"),
            "join_mean_fps": gp.get("joinMeanFps"),
        }
    else:
        e2e_rel = os.path.relpath(e2e_cands[-1], ROOT) if e2e_cands else "qa-out/e2e-gate-run/report.json"
        e2e_label = os.path.basename(os.path.dirname(e2e_rel))
        e2e, e2e_err = load_json(e2e_rel)
        if e2e_err:
            e2e_out = {"label": e2e_label, "error": e2e_err}
        elif e2e:
            g = e2e.get("gates") or {}
            pr, gp, pic = g.get("practice", {}), g.get("gp", {}), g.get("picture", {})
            e2e_out = {
                "label": e2e_label,
                "ok": bool(e2e.get("ok")),
                "started_at": str(e2e.get("startedAt", ""))[:16].replace("T", " ") + "Z",
                "contracts_ms": g.get("contracts", {}).get("ms"),
                "picture_ratio": pic.get("ratio"),
                "practice_secs": pr.get("secs"),
                "gp_secs": gp.get("secs"),
                "p2p_pair": (gp.get("p2p") or {}).get("hostPair"),
                "p2p_rtt_ms": ((gp.get("p2p") or {}).get("host") or {}).get("p2pRttMs"),
                "host_mean_fps": gp.get("hostMeanFps"),
                "join_mean_fps": gp.get("joinMeanFps"),
            }

    brk_path = os.path.join(ROOT, "qa-out/break/summary.json")
    brk_out = None
    if os.path.isfile(brk_path):
        bd, berr = load_json("qa-out/break/summary.json")
        if berr or not bd:
            brk_out = {"error": berr or "invalid"}
        else:
            rows = (bd.get("browser") or []) + (bd.get("server") or [])
            ok_n = sum(1 for r in rows if r.get("ok"))
            brk_out = {
                "ok": ok_n == len(rows) and len(rows) > 0,
                "passed": ok_n,
                "total": len(rows),
                "at": fmt_mtime(os.path.getmtime(brk_path)),
            }

    perf_files = sorted(glob.glob(os.path.join(ROOT, "qa-out/perf1080-*/run-*/result.json")), key=os.path.getmtime)
    perf_out = None
    if perf_files:
        latest_dir = os.path.dirname(os.path.dirname(perf_files[-1]))
        latest_runs = sorted(p for p in perf_files if os.path.dirname(os.path.dirname(p)) == latest_dir)
        runs = []
        for p in latest_runs:
            rel = os.path.relpath(p, ROOT)
            d, err = load_json(rel)
            rn = os.path.basename(os.path.dirname(p))
            if err or not d:
                runs.append({"run": rn, "error": err})
            else:
                rf = d.get("race_fps") or {}
                runs.append({
                    "run": rn,
                    "mean": rf.get("mean"),
                    "min": rf.get("min"),
                    "worst_ms": rf.get("worst_ms"),
                    "spikes": rf.get("spikes"),
                    "n": rf.get("n"),
                })
        perf_out = {"dir": os.path.basename(latest_dir), "runs": runs}
    return {"e2e": e2e_out, "break": brk_out, "perf1080": perf_out}


def print_latest_proofs(data=None):
    if data is None:
        data = collect_latest_proofs()
    print("latest proofs:")
    e2e = data["e2e"]
    if not e2e:
        print("  e2e           : none")
    elif e2e.get("error"):
        print(f"  {e2e['label']:14}: ERROR ({e2e['error']})")
    else:
        verdict = "PASS" if e2e["ok"] else "FAIL"
        pic_s = f" | pic {e2e['picture_ratio']}" if e2e.get("picture_ratio") is not None else ""
        print(
            f"  {e2e['label']:14}: {verdict} ({e2e['started_at']}) | contracts {e2e['contracts_ms']}ms{pic_s} | "
            f"practice {e2e['practice_secs']}s | gp {e2e['gp_secs']}s p2p={e2e['p2p_pair']} "
            f"rtt={e2e['p2p_rtt_ms']}ms fps={e2e['host_mean_fps']}/{e2e['join_mean_fps']}"
        )
    brk = data.get("break")
    if brk:
        if brk.get("error"):
            print(f"  break         : ERROR ({brk['error']})")
        else:
            print(f"  break         : {'PASS' if brk['ok'] else 'FAIL'} {brk['passed']}/{brk['total']} ({brk['at']})")
    perf = data["perf1080"]
    if not perf:
        print("  perf1080      : none")
        return
    parts = []
    for r in perf["runs"]:
        if r.get("error"):
            parts.append(f"{r['run']}=ERR({r['error']})")
        else:
            parts.append(f"{r['run']}: mean={r['mean']} min={r['min']} worst={r['worst_ms']}ms spikes={r['spikes']}/{r['n']}")
    print(f"  {perf['dir']}: " + " | ".join(parts))


def collect_brief(explicit_logs):
    branch = run(["git", "rev-parse", "--abbrev-ref", "HEAD"])
    unpushed = commits_ahead(f"dot/{branch}")
    dirty_count = len(run(["git", "status", "-s"]).splitlines())
    recent_commits = [l[:104] for l in run(["git", "log", "-n", "4", "--oneline"]).splitlines()]
    site_st = build_stamp.site_status(ROOT, SITE_DIR)
    prod_vs_local = collect_prod_vs_local(site_st)
    open_gates = collect_open_gates()
    latest_proofs = collect_latest_proofs()

    mf, _ = load_json("build-wasm-web/site/data_manifest.json")
    brc_n = len((mf or {}).get("brc") or [])
    stale_br = [
        f for f in ("f1ce.wasm", "f1ce_online.wasm")
        if os.path.isfile(os.path.join(SITE_DIR, f))
        and os.path.isfile(os.path.join(SITE_DIR, f + ".br"))
        and int(os.path.getmtime(os.path.join(SITE_DIR, f + ".br"))) < int(os.path.getmtime(os.path.join(SITE_DIR, f)))
    ]

    if explicit_logs:
        logs = explicit_logs
    else:
        cands = sorted(glob.glob(os.path.expanduser("~/Downloads/fce-telemetry-*.log")), key=os.path.getmtime, reverse=True)
        logs = cands[:1]
    telemetry = []
    for p in logs:
        if os.path.isfile(p):
            telemetry.append({"path": p, "present": True, "summary": summarize_log(p)})
        else:
            telemetry.append({"path": p, "present": False, "summary": None})

    return {
        "branch": branch,
        "unpushed": unpushed,
        "dirty_count": dirty_count,
        "recent_commits": recent_commits,
        "site_status": site_st,
        "prod_vs_local": prod_vs_local,
        "open_gates": open_gates,
        "latest_proofs": latest_proofs,
        "site_hygiene": {"manifest_brc": brc_n, "stale_wasm_br": stale_br},
        "telemetry": telemetry,
    }


def main():
    p = argparse.ArgumentParser(description="One-shot repository status briefing for FCE.")
    p.add_argument("--json", action="store_true", help="emit machine-readable JSON snapshot")
    p.add_argument("logs", nargs="*", help="optional telemetry log files to summarize")
    args = p.parse_args()

    brief = collect_brief(args.logs)
    if args.json:
        print(json.dumps(brief, indent=2))
        return

    print("=== FCE AGENT BRIEF ===")
    unp = f" (+{brief['unpushed']} unpushed)" if brief.get("unpushed") else ""
    print(f"branch: {brief['branch']}{unp} | dirty: {brief['dirty_count']}")
    print("recent commits:")
    for l in brief["recent_commits"]:
        print(" ", l)
    print("key map (Desktop-Only Online; mobile paused):")
    print("  online/worker : deploy/{worker,room,practice}.mjs (single source of truth; dev_server.mjs local; serve.py proxies /room*,/rooms*,/practice*)")
    print("  client/ui     : src/runtime/{hle_net,hle_online_qa}.cpp | src/wasm/index.html | src/tools/recomp.py (~933 ONLINE)")
    print("  workflows     : make build | make test && make rsi | make perf1080 (quiet) | make verify-live (parallel E2E/OPFS/saves) | make break (players-break-it) | make serve")
    print("  live beacons  : deploy/read_telemetry.sh [YYYY-MM-DD]")
    print_prod_vs_local(brief["prod_vs_local"])
    print_open_gates(brief["open_gates"])
    print_latest_proofs(brief["latest_proofs"])
    hyg = brief["site_hygiene"]
    print(f"site hygiene: manifest brc={hyg['manifest_brc']} | stale .wasm.br={hyg['stale_wasm_br'] or 'none'}")

    if brief["telemetry"]:
        print("telemetry:")
        for t in brief["telemetry"]:
            if t["present"]:
                print(t["summary"])
            else:
                print(f"  MISSING: {t['path']}", file=sys.stderr)


if __name__ == "__main__":
    main()
