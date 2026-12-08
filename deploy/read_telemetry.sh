#!/bin/sh
# Anonymous crash/funnel beacons (deploy/worker.mjs storeBeacon -> R2 bucket), one UTC day (default today):
# builds served (build stamp), funnel conversion open -> run and load p50/p90 by OS and image, then crashes grouped by stop line
# and build, newest 3 in full.
# Usage: FCE_TELEMETRY_BUCKET=my-fce-telemetry deploy/read_telemetry.sh [YYYY-MM-DD]
D=${1:-$(date -u +%F)}
B=${FCE_TELEMETRY_BUCKET:-my-fce-telemetry}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
rclone cat "r2:$B/funnel/$D/" > "$T/funnel" 2>/dev/null
rclone cat "r2:$B/$D/" > "$T/crash" 2>/dev/null
python3 - "$D" "$T/funnel" "$T/crash" <<'EOF'
import sys, json, collections
day, fp, cp = sys.argv[1:]
rows = lambda p: [json.loads(l) for l in open(p) if l.strip()]
F, C = rows(fp), rows(cp)
sessions = {}
for r in F: sessions.setdefault(r.get("sid"), {})[r.get("ev")] = r
print(f"{day} UTC: {len(sessions)} sessions, {len(C)} crash reports")
by = collections.defaultdict(lambda: {"run": [], "stop": 0, "left": 0, "silent": 0})
gate = collections.Counter(f'{r.get("os", "?")}/{r.get("br", "?")}' for r in F if r.get("ev") == "gate")
bld = lambda r: r.get("build") or r.get("v") or "?"   # build stamp (tools/build_stamp.py); older beacons carry only the ETag v
builds = collections.Counter(bld(r) for r in F if r.get("ev") == "open")
if builds: print(f"  builds served: {', '.join(f'{k} {n}' for k, n in builds.most_common(6))}")
mism = [r for r in F + C if r.get("engine") and r.get("build") and r["engine"] != r["build"]]
if mism: print(f"  page/engine build MISMATCH in {len(mism)} beacon(s), e.g. page {mism[0]['build']} engine {mism[0]['engine']}")
if gate: print(f"  phones turned away by the mobile pause: {sum(gate.values())} ({', '.join(f'{k} {n}' for k, n in gate.most_common())})")
for evs in sessions.values():
    if "gate" in evs: continue
    o = evs.get("open") or next(iter(evs.values()))
    e = by[(o.get("os", "?"), o.get("image", "?"))]
    if "run" in evs: e["run"].append(evs["run"].get("load_ms", 0))
    elif "stop" in evs: e["stop"] += 1
    elif "left" in evs: e["left"] += 1
    else: e["silent"] += 1
for (osn, img), e in sorted(by.items(), key=lambda x: -(len(x[1]["run"]) + x[1]["stop"] + x[1]["left"] + x[1]["silent"])):
    ms = sorted(e["run"]); n = len(ms) + e["stop"] + e["left"] + e["silent"]
    p = lambda q: ms[min(len(ms) - 1, int(len(ms) * q))] / 1000 if ms else 0
    print(f"  {osn:8s} {img:7s} | run {len(ms):4d}/{n:<4d} ({100 * len(ms) / max(1, n):5.1f}%) stop {e['stop']:3d} left {e['left']:3d} silent {e['silent']:3d} | load p50 {p(.5):.1f}s p90 {p(.9):.1f}s")
for (stop, v, st), k in collections.Counter((r.get("stop", "")[:90], bld(r), r.get("state", "")) for r in C).most_common(20):
    print(f"  {k:4d} x [{v}] {st:4s} {stop}")
for r in C[-3:]: print(json.dumps(r, indent=1)[:3000])
EOF
