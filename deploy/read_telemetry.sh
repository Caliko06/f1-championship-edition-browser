#!/bin/sh
# Anonymous crash/funnel beacons (deploy/worker.mjs storeBeacon -> R2 bucket), one UTC day (default today):
# builds served (build stamp), funnel conversion open -> run and load p50/p90 by OS and image, then crashes grouped by stop line
# and build (compact 1-line summary of newest 3 by default; --full for full JSON).
# Usage: FCE_TELEMETRY_BUCKET=my-fce-telemetry deploy/read_telemetry.sh [YYYY-MM-DD] [--crashes-only] [--full] [--json] [--no-cache]
set -eu
B=${FCE_TELEMETRY_BUCKET:-my-fce-telemetry}

D=""
CRASHES_ONLY=0
FULL=0
AS_JSON=0
NO_CACHE=0
PULL=""

while [ "$#" -gt 0 ]; do
  case "$1" in
    --crashes-only) CRASHES_ONLY=1 ;;
    --full) FULL=1 ;;
    --json) AS_JSON=1 ;;
    --no-cache) NO_CACHE=1 ;;
    --pull) [ "$#" -ge 2 ] || { echo "read_telemetry.sh: --pull needs a directory" >&2; exit 2; }; PULL="$2"; shift ;;
    -h|--help)
      echo "Usage: deploy/read_telemetry.sh [YYYY-MM-DD] [--crashes-only] [--full] [--json] [--no-cache]" >&2
      exit 0
      ;;
    -*)
      echo "read_telemetry.sh: unknown option: $1" >&2
      echo "Usage: deploy/read_telemetry.sh [YYYY-MM-DD] [--crashes-only] [--full] [--json] [--no-cache]" >&2
      exit 2
      ;;
    *)
      if [ -n "$D" ]; then
        echo "read_telemetry.sh: unexpected extra argument: $1" >&2
        exit 2
      fi
      D="$1"
      ;;
  esac
  shift
done
[ -n "$D" ] || D=$(date -u +%F)

# Auto-load Cloudflare / R2 credentials (same env export logic as deploy/deploy.py:50-63; never echo secrets).
CRED_FILE="$HOME/.config/cloudflare/credentials.env"
if [ -f "$CRED_FILE" ]; then
  while IFS= read -r _line || [ -n "$_line" ]; do
    _line=$(printf '%s' "$_line" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
    case "$_line" in
      ""|\#*) continue ;;
      *=*)
        _k=$(printf '%s' "${_line%%=*}" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
        _v=$(printf '%s' "${_line#*=}" | sed "s/^[[:space:]]*//;s/[[:space:]]*$//;s/^\"//;s/\"$//;s/^'//;s/'$//")
        case "$_k" in
          [A-Za-z_][A-Za-z0-9_]*)
            eval "[ -n \"\${$_k+x}\" ]" || eval "export $_k=\"\$_v\""
            ;;
        esac
        ;;
    esac
  done < "$CRED_FILE"
fi
[ -n "${R2_ACCESS_KEY_ID:-}" ] && [ -z "${RCLONE_CONFIG_R2_ACCESS_KEY_ID:-}" ] && export RCLONE_CONFIG_R2_ACCESS_KEY_ID="$R2_ACCESS_KEY_ID"
[ -n "${R2_SECRET_ACCESS_KEY:-}" ] && [ -z "${RCLONE_CONFIG_R2_SECRET_ACCESS_KEY:-}" ] && export RCLONE_CONFIG_R2_SECRET_ACCESS_KEY="$R2_SECRET_ACCESS_KEY"
[ -n "${R2_ENDPOINT:-}" ] && [ -z "${RCLONE_CONFIG_R2_ENDPOINT:-}" ] && export RCLONE_CONFIG_R2_ENDPOINT="$R2_ENDPOINT"
: "${RCLONE_CONFIG_R2_TYPE:=s3}"; export RCLONE_CONFIG_R2_TYPE
: "${RCLONE_CONFIG_R2_PROVIDER:=Cloudflare}"; export RCLONE_CONFIG_R2_PROVIDER

# --pull <dir>: copy the day's feedback, crash and funnel objects in the bucket's layout, for tools/feedback_inbox.mjs.
if [ -n "$PULL" ]; then
  for _pre in "feedback/$D" "$D" "funnel/$D"; do
    rclone copy --transfers 32 --checkers 32 --fast-list --ignore-existing "r2:$B/$_pre/" "$PULL/$_pre"
  done
  exit 0
fi

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

if [ "$NO_CACHE" -eq 1 ]; then
  DAY_DIR="$T/nocache/$D"
else
  CACHE_BASE="${FCE_TELEMETRY_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/fce-telemetry}"
  DAY_DIR="$CACHE_BASE/$D"
fi
FUNNEL_DIR="$DAY_DIR/funnel"
CRASH_DIR="$DAY_DIR/crash"
mkdir -p "$CRASH_DIR"
[ "$CRASHES_ONLY" -eq 1 ] || mkdir -p "$FUNNEL_DIR"

rclone copy --transfers 32 --checkers 32 --fast-list --ignore-existing \
  "r2:$B/$D/" "$CRASH_DIR" 2>"$T/crash.err" &
PID_CRASH=$!

PID_FUNNEL=""
if [ "$CRASHES_ONLY" -eq 0 ]; then
  rclone copy --transfers 32 --checkers 32 --fast-list --ignore-existing \
    "r2:$B/funnel/$D/" "$FUNNEL_DIR" 2>"$T/funnel.err" &
  PID_FUNNEL=$!
fi

RC_CRASH=0
wait "$PID_CRASH" || RC_CRASH=$?
RC_FUNNEL=0
if [ -n "$PID_FUNNEL" ]; then
  wait "$PID_FUNNEL" || RC_FUNNEL=$?
fi

check_rclone() {
  _rc="$1"
  _err="$2"
  _label="$3"
  if [ "$_rc" -ne 0 ]; then
    if [ -s "$_err" ] && grep -qi "directory not found" "$_err"; then
      return 0
    fi
    echo "read_telemetry.sh: rclone $_label failed (exit $_rc):" >&2
    [ -s "$_err" ] && cat "$_err" >&2
    exit 1
  fi
}

check_rclone "$RC_CRASH" "$T/crash.err" "crash ($D)"
if [ "$CRASHES_ONLY" -eq 0 ]; then
  check_rclone "$RC_FUNNEL" "$T/funnel.err" "funnel ($D)"
fi

python3 - "$D" "$FUNNEL_DIR" "$CRASH_DIR" "$CRASHES_ONLY" "$FULL" "$AS_JSON" <<'EOF'
import sys, os, json, collections

day, fdir, cdir, crashes_only, full_dump, as_json = (
    sys.argv[1], sys.argv[2], sys.argv[3],
    sys.argv[4] == "1", sys.argv[5] == "1", sys.argv[6] == "1",
)

def load_dir(root):
    out = []
    if not root or not os.path.isdir(root):
        return out
    files = []
    for dirpath, _dirnames, filenames in os.walk(root):
        for fn in filenames:
            if fn.startswith("."):
                continue
            files.append(os.path.join(dirpath, fn))
    files.sort(key=lambda p: os.path.relpath(p, root))
    for path in files:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as fh:
                raw = fh.read()
        except OSError as exc:
            print(f"[warn] unreadable {path}: {exc}", file=sys.stderr)
            continue
        text = raw.strip()
        if not text:
            continue
        lines = [ln.strip() for ln in raw.splitlines() if ln.strip()]
        if len(lines) == 1:
            try:
                obj = json.loads(lines[0])
                if isinstance(obj, dict):
                    obj.setdefault("_file", os.path.basename(path))
                    out.append(obj)
            except json.JSONDecodeError as exc:
                print(f"[warn] bad json in {path}: {exc}", file=sys.stderr)
            continue
        parsed_ndjson = []
        ndjson_err = None
        for s in lines:
            try:
                obj = json.loads(s)
                if isinstance(obj, dict):
                    obj.setdefault("_file", os.path.basename(path))
                    parsed_ndjson.append(obj)
            except json.JSONDecodeError as exc:
                ndjson_err = exc
                break
        if ndjson_err is None:
            out.extend(parsed_ndjson)
        else:
            try:
                obj = json.loads(text)
                if isinstance(obj, dict):
                    obj.setdefault("_file", os.path.basename(path))
                    out.append(obj)
            except json.JSONDecodeError as exc:
                print(f"[warn] bad json in {path}: {exc}", file=sys.stderr)
    return out

F = [] if crashes_only else load_dir(fdir)
C = load_dir(cdir)
bld = lambda r: r.get("build") or r.get("v") or "?"   # build stamp (tools/build_stamp.py); older beacons carry only the ETag v

sessions = {}
for r in F:
    sessions.setdefault(r.get("sid"), {})[r.get("ev")] = r

builds = collections.Counter(bld(r) for r in F if r.get("ev") == "open")
mism = [r for r in F + C if r.get("engine") and r.get("build") and r["engine"] != r["build"]]
gate = collections.Counter(f'{r.get("os", "?")}/{r.get("br", "?")}' for r in F if r.get("ev") == "gate")

by = collections.defaultdict(lambda: {"run": [], "stop": 0, "left": 0, "silent": 0})
for evs in sessions.values():
    if "gate" in evs:
        continue
    o = evs.get("open") or next(iter(evs.values()))
    e = by[(o.get("os", "?"), o.get("image", "?"))]
    if "run" in evs:
        e["run"].append(evs["run"].get("load_ms", 0))
    elif "stop" in evs:
        e["stop"] += 1
    elif "left" in evs:
        e["left"] += 1
    else:
        e["silent"] += 1

funnel_rows = []
for (osn, img), e in sorted(by.items(), key=lambda x: -(len(x[1]["run"]) + x[1]["stop"] + x[1]["left"] + x[1]["silent"])):
    ms = sorted(e["run"])
    n = len(ms) + e["stop"] + e["left"] + e["silent"]
    p = lambda q: ms[min(len(ms) - 1, int(len(ms) * q))] / 1000 if ms else 0.0
    funnel_rows.append({
        "os": osn,
        "image": img,
        "run": len(ms),
        "total": n,
        "run_pct": round(100.0 * len(ms) / max(1, n), 1),
        "stop": e["stop"],
        "left": e["left"],
        "silent": e["silent"],
        "load_p50_s": round(p(0.5), 1),
        "load_p90_s": round(p(0.9), 1),
    })

# boot phases of the runs that carry them (index.html bootMarks, page builds from 2026-12-18): median and p90 per OS and
# GPU backend, in s since the page started. wasm = engine instantiated, flip = first frame, start = start screen
# (boot turbo closed), prel = shader prelink done, load = curtain lifted (timeout = lifted at 92 s with no picture)
MARKS = ["m_wasm", "m_host", "m_flip", "m_start", "m_prel", "load_ms"]
def backend(g):
    g = (g or [""])[0] if isinstance(g, list) else str(g or "")
    for k in ("D3D11", "Metal", "Vulkan", "OpenGL", "SwiftShader"):
        if k in g:
            return k
    return "other"
ph = collections.defaultdict(list)
for evs in sessions.values():
    r = evs.get("run")
    if r and any(k in r for k in MARKS[:-1]):
        ph[(r.get("os", "?"), backend(r.get("gpu")), "par" if r.get("pc") else "nopar")].append(r)
phase_rows = []
for key, rs in sorted(ph.items(), key=lambda x: -len(x[1])):
    row = {"os": key[0], "backend": key[1], "parallel": key[2], "n": len(rs),
           "timeout": sum(1 for r in rs if r.get("reason") == "timeout")}
    for k in MARKS:
        v = sorted(r[k] for r in rs if isinstance(r.get(k), (int, float)))
        row[k] = (round(v[len(v) // 2] / 1000, 1), round(v[min(len(v) - 1, int(len(v) * 0.9))] / 1000, 1)) if v else None
    phase_rows.append(row)

sm = collections.defaultdict(list)
for evs in sessions.values():
    r = evs.get("perf")
    if r and isinstance(r.get("p_secs"), (int, float)):
        sm[(r.get("os", "?"), backend(r.get("gpu")), r.get("build", "?")[:7])].append(r)
smooth_rows = []
for key, rs in sorted(sm.items(), key=lambda x: -len(x[1])):
    secs = sum(r["p_secs"] for r in rs) or 1
    fps = sorted(r.get("p_fps", 0) for r in rs)
    smooth_rows.append({"os": key[0], "backend": key[1], "build": key[2], "n": len(rs), "minutes": round(secs / 60, 1),
        "fps_p50": fps[len(fps) // 2], "fps_worst_session": fps[0],
        "low_pct": round(100 * sum(r.get("p_low", 0) for r in rs) / secs, 1),
        "hitch_per_min": round(60 * sum(r.get("p_hitch", 0) for r in rs) / secs, 2),
        "menu_hitch_per_min": (lambda ms: round(60 * sum(r.get("p_mhitch", 0) for r in rs if "p_mhitch" in r) / ms, 2) if ms else None)(
            sum((r["p_track"] if r.get("p_track", -1) >= 0 else r["p_secs"]) for r in rs if "p_mhitch" in r)),
        "prelink_s_p50": (lambda v: round(v[len(v) // 2] / 1000, 1) if v else None)(sorted(r["m_prel"] for r in rs if isinstance(r.get("m_prel"), (int, float))))})

crash_groups = [
    {"count": k, "build": v, "state": st, "stop": stop}
    for (stop, v, st), k in collections.Counter(
        (r.get("stop", "")[:90], bld(r), r.get("state", "")) for r in C
    ).most_common(20)
]

def compact_crash(r):
    tail = r.get("tail") or []
    return {
        "file": r.get("_file", ""),
        "build": bld(r),
        "os": r.get("os", "?"),
        "br": r.get("br", "?"),
        "image": r.get("image", "?"),
        "state": r.get("state", ""),
        "stop": (r.get("stop") or "")[:140],
        "tail_lines": len(tail) if isinstance(tail, list) else 0,
    }

def clean_full(r):
    return {k: v for k, v in r.items() if k != "_file"}

if as_json:
    summary = {
        "day": day,
        "crashes_only": crashes_only,
        "sessions": None if crashes_only else len(sessions),
        "crashes": len(C),
        "builds": dict(builds.most_common(6)),
        "mismatches": len(mism),
        "mobile_gate": {"total": sum(gate.values()), "by_os_br": dict(gate.most_common())},
        "funnel": funnel_rows,
        "boot_phases": phase_rows,
        "smoothness": smooth_rows,
        "crash_groups": crash_groups,
        "recent_crashes": [clean_full(r) if full_dump else compact_crash(r) for r in C[-3:]],
    }
    print(json.dumps(summary, indent=2))
    sys.exit(0)

if crashes_only:
    print(f"{day} UTC: (funnel skipped) {len(C)} crash reports")
else:
    print(f"{day} UTC: {len(sessions)} sessions, {len(C)} crash reports")
if builds:
    print(f"  builds served: {', '.join(f'{k} {n}' for k, n in builds.most_common(6))}")
if mism:
    print(f"  page/engine build MISMATCH in {len(mism)} beacon(s), e.g. page {mism[0]['build']} engine {mism[0]['engine']}")
if gate:
    print(f"  phones turned away by the mobile pause: {sum(gate.values())} ({', '.join(f'{k} {n}' for k, n in gate.most_common())})")
for row in funnel_rows:
    print(
        f"  {row['os']:8s} {row['image']:7s} | run {row['run']:4d}/{row['total']:<4d} ({row['run_pct']:5.1f}%) "
        f"stop {row['stop']:3d} left {row['left']:3d} silent {row['silent']:3d} | "
        f"load p50 {row['load_p50_s']:.1f}s p90 {row['load_p90_s']:.1f}s"
    )
for r in phase_rows[:8]:
    cell = lambda k: f"{r[k][0]:.1f}/{r[k][1]:.1f}" if r[k] else "-"
    print(f"  phases {r['os']:8s} {r['backend']:7s} {r['parallel']:5s} n {r['n']:4d} timeout {r['timeout']:3d} | p50/p90 s: "
          f"wasm {cell('m_wasm')} flip {cell('m_flip')} start {cell('m_start')} prelink {cell('m_prel')} load {cell('load_ms')}")
for r in smooth_rows[:8]:
    print(f"  smooth {r['os']:8s} {r['backend']:7s} [{r['build']}] n {r['n']:4d} {r['minutes']:6.1f} min | fps p50 {r['fps_p50']} "
          f"worst session {r['fps_worst_session']} | <25 fps {r['low_pct']}% of seconds | hitches {r['hitch_per_min']}/min (menus {r['menu_hitch_per_min']}) | prelink done {r['prelink_s_p50']} s")
for g in crash_groups:
    print(f"  {g['count']:4d} x [{g['build']}] {g['state']:4s} {g['stop']}")
if full_dump:
    for r in C[-3:]:
        print(json.dumps(clean_full(r), indent=1)[:3000])
else:
    for r in C[-3:]:
        c = compact_crash(r)
        print(f"  recent [{c['file']}] [{c['build']}] {c['os']}/{c['br']} {c['image']} {c['state']}: {c['stop']} (tail={c['tail_lines']} lines)")
EOF
