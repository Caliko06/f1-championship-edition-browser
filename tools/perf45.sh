#!/usr/bin/env bash
# Floor gate: every race second >= 45 fps at 1080p full visuals (min >= 45, spikes == 0, 1920x1080 verified).
# Usage: bash tools/perf45.sh [runs=2] [QUERY=F1CE_60FPS=1]
# Env:
#   QA_HOST=local|remote  (default local)
#   FORCE_LANE=1          force tools/qa.sh lane sync+ninja even when build-wasm-web/site/f1ce.wasm is fresh
#   SITE_DIR=...          local site dir to serve directly (default build-wasm-web/site)
#   PERF_OUT=...          output root dir (default qa-out)
#   NO_MACBENCH=1         skip ~/.claude/hooks/macbench.sh turn wrapper in direct mode
#   PERF_STRICT45=1       also exit 1 when the absolute 45 fps floor is red (default: only a ratchet regression fails)
#   ALLOW_DIRTY_BUILD=1   local dev only: measure a wasm whose fce-build stamp is +dirty or not HEAD (default VOID)
# Rule Zero: the wasm measured must be HEAD (fce-build stamp == HEAD, or no src/ change between stamp and HEAD) and
# not +dirty; otherwise the run is VOID (exit 3). A crash is an immediate FAIL (no retry). Besides the absolute 45 fps
# floor, each run is ratcheted against census/floors.json perf1080 (min >= base-2, spikes <= base, worst <= base*1.15);
# the ratchet verdict alone sets the exit code, so a regression fails even while the 45 fps floor is still red.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

HEAD_SHA=$(git rev-parse --short=12 HEAD)
# build_match <stamp> -> prints "<0|1> <reason>"
build_match() {
  local stamp=$1 base=${1%+dirty}
  if [[ -z "$stamp" ]]; then echo "0 no-stamp"; return; fi
  if [[ "$stamp" == *+dirty ]]; then echo "0 dirty"; return; fi
  if [[ "$stamp" == "$HEAD_SHA" ]]; then echo "1 head"; return; fi
  if git cat-file -e "$base^{commit}" 2>/dev/null && git diff --quiet "$base" HEAD -- src; then
    echo "1 no-src-change-since-$base"; return
  fi
  echo "0 stale-vs-head"
}
WASM_STAMP=""
if [[ "${QA_HOST:-local}" == "local" && -f "${SITE_DIR:-build-wasm-web/site}/f1ce.wasm" ]]; then
  WASM_STAMP=$(strings "${SITE_DIR:-build-wasm-web/site}/f1ce.wasm" | grep -o -m1 'fce-build=[0-9a-f]*\(+dirty\)\{0,1\}' | cut -d= -f2 || true)
  read -r BUILD_OK BUILD_WHY < <(build_match "$WASM_STAMP")
  echo "perf45: rule zero build=$WASM_STAMP head=$HEAD_SHA match=$BUILD_OK ($BUILD_WHY)" >&2
  if [[ "$BUILD_OK" != 1 && "${ALLOW_DIRTY_BUILD:-0}" != 1 ]]; then
    echo "VOID: local wasm build=$WASM_STAMP is not HEAD $HEAD_SHA ($BUILD_WHY); rebuild, or ALLOW_DIRTY_BUILD=1 for dev iteration" >&2
    exit 3
  fi
fi

RUNS=${1:-2}
Q=${2:-F1CE_60FPS=1}
HOST=${QA_HOST:-local}
SITE_DIR=${SITE_DIR:-build-wasm-web/site}
QUERY_FULL="$Q"
case "&$Q&" in
  *"&QA_QUIET_AIR="*) ;;
  *) QUERY_FULL="${Q:+$Q&}QA_QUIET_AIR=1" ;;
esac

# Direct local mode avoids rsync + redundant ninja rebuilds right before QA_QUIET_AIR=1 checks load < 1.5.
USE_DIRECT=0
DIRECT_REASON=""
if [[ "$HOST" == "local" && "${FORCE_LANE:-0}" != "1" ]]; then
  DIRECT_REASON=$(python3 - "$SITE_DIR" <<'PY'
import os, sys

site = sys.argv[1]
wasm = os.path.join(site, "f1ce.wasm")
html = os.path.join(site, "index.html")
if not os.path.isfile(wasm):
    print("stale:missing-wasm")
    sys.exit(0)
wasm_m = os.path.getmtime(wasm)
html_m = os.path.getmtime(html) if os.path.isfile(html) else 0.0
src_m = 0.0
newest = ""
check_paths = ["src/CMakeLists.txt", "src/runtime", "src/wasm"]
for cp in check_paths:
    if os.path.isfile(cp):
        m = os.path.getmtime(cp)
        if m > src_m:
            src_m, newest = m, cp
    elif os.path.isdir(cp):
        for root, dirs, files in os.walk(cp):
            dirs[:] = [d for d in dirs if d != "__pycache__"]
            for fn in files:
                if fn == ".DS_Store" or fn.endswith((".pyc", ".o")):
                    continue
                p = os.path.join(root, fn)
                m = os.path.getmtime(p)
                if m > src_m:
                    src_m, newest = m, p
if wasm_m < src_m:
    print(f"stale:wasm-older-than:{newest}")
    sys.exit(0)
src_html = os.path.join("src", "wasm", "index.html")
if os.path.isfile(src_html) and html_m < os.path.getmtime(src_html):
    print("stale:site-index-older-than:src/wasm/index.html")
    sys.exit(0)
print("fresh")
PY
  )
  if [[ "$DIRECT_REASON" == "fresh" ]]; then
    USE_DIRECT=1
  fi
fi

SERVE_PID=""
SERVE_PORT=""
SERVE_ERR=""
cleanup() {
  if [[ -n "$SERVE_PID" ]]; then
    kill "$SERVE_PID" 2>/dev/null || true
    wait "$SERVE_PID" 2>/dev/null || true
  fi
  if [[ -n "$SERVE_ERR" && -f "$SERVE_ERR" ]]; then
    rm -f "$SERVE_ERR"
  fi
}
trap cleanup EXIT INT TERM

if [[ $USE_DIRECT -eq 1 ]]; then
  SERVE_PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
  SERVE_ERR=$(mktemp "${TMPDIR:-/tmp}/fce-perf45-serve.XXXXXX")
  python3 web/serve.py "$SITE_DIR" "$SERVE_PORT" 127.0.0.1 >/dev/null 2>"$SERVE_ERR" &
  SERVE_PID=$!
  ready=0
  for _ in $(seq 1 100); do
    if ! kill -0 "$SERVE_PID" 2>/dev/null; then
      echo "perf45: web/serve.py exited early:" >&2
      cat "$SERVE_ERR" >&2
      exit 2
    fi
    if curl -fsS "http://127.0.0.1:$SERVE_PORT/rooms" >/dev/null 2>&1; then
      ready=1
      break
    fi
    sleep 0.05
  done
  if [[ $ready -ne 1 ]]; then
    echo "perf45: web/serve.py did not become ready on 127.0.0.1:$SERVE_PORT" >&2
    cat "$SERVE_ERR" >&2
    exit 2
  fi
  echo "perf45: direct local serve $SITE_DIR on :$SERVE_PORT (fresh wasm, no rebuild)" >&2
else
  echo "perf45: lane mode via tools/qa.sh (QA_HOST=$HOST FORCE_LANE=${FORCE_LANE:-0} check=${DIRECT_REASON:-lane})" >&2
fi

RUN_STAMP=$(date +%Y%m%d-%H%M%S)
BATCH_DIR="${PERF_OUT:-qa-out}/perf1080-$RUN_STAMP"
pass=1
ratchet_pass=1
any_void=0
runs_json=""
printf '%-4s %6s %5s %5s %5s %9s %8s %6s %7s %7s  %-14s %s\n' \
  run mean min p50 p5 worst_p50 worst_ms spikes up_idx up_vtx verdict shot

for i in $(seq 1 "$RUNS"); do
  out=""
  dir="$BATCH_DIR/run-$i"
  last_dir="$dir"
  # One attempt: a crash or a run without race_fps is a FAIL, never silently retried.
  mkdir -p "$dir"
  rm -f "$dir/air-uptime.txt" "$dir/result.json"
  if [[ $USE_DIRECT -eq 1 ]]; then
    out=$(PERF=1 QUERY="$QUERY_FULL" node tools/qa.mjs "http://127.0.0.1:$SERVE_PORT/" quickrace "$dir" | tail -1) || true
  else
    out=$(QA_HOST="$HOST" PERF=1 QUERY="$QUERY_FULL" OUT="$dir" bash tools/qa.sh quickrace | tail -1) || true
  fi
  [[ -n "$out" ]] && printf '%s\n' "$out" > "$dir/result.json"
  [[ -f "$dir/air-uptime.txt" ]] && cat "$dir/air-uptime.txt" >&2
  if [[ "$out" != *'"race_fps":{'* ]]; then
    echo "perf45: run $i FAIL (no race_fps, no retry): $(printf '%s' "$out" | grep -o '"reason":"[a-z]*"' || echo 'no-json')" >&2
  fi

  read -r ok mean min p50 p5 worst_p50 worst_ms spikes up_idx up_vtx is_1080 res_seen run_build ratchet ratchet_why shot_url < <(
    python3 - "$ROOT" "$last_dir" "$out" <<'PY'
import json, os, re, statistics, sys

root, run_dir, raw = sys.argv[1], sys.argv[2], sys.argv[3].strip()
if not raw:
    rpath = os.path.join(run_dir, "result.json")
    if os.path.isfile(rpath):
        with open(rpath, errors="replace") as fh:
            raw = fh.read().strip()
data = {}
if raw:
    try:
        data = json.loads(raw) or {}
    except ValueError as err:
        print(f"perf45: invalid qa JSON: {err}", file=sys.stderr)
f = data.get("race_fps") or {}
ok = 1 if data.get("ok") else 0

log_path = os.path.join(run_dir, "quickrace.log")
fce_path = os.path.join(run_dir, "quickrace.fce.log")
log_lines = []
for p in (log_path, fce_path):
    if os.path.isfile(p):
        with open(p, errors="replace") as fh:
            log_lines.extend(fh.read().splitlines())

res_seen = "unknown"
is_1080 = 0
for line in log_lines:
    m = re.search(r"WebGL2 context .*?,\s*(\d+x\d+)", line)
    if m:
        res_seen = m.group(1)
        if res_seen == "1920x1080":
            is_1080 = 1
        break

# Extract race-window per-second upload counts from [perf] g lines after `[step] race:` (fallback `[qa] drive 1`):
#   up=<idx>/<idx_kb>,<vtx>/<vtx_kb>,<c>/<c_kb>
up_idx_vals, up_vtx_vals = [], []
if os.path.isfile(log_path):
    with open(log_path, errors="replace") as fh:
        raw_lines = fh.read().splitlines()
    start_idx = next((i for i, l in enumerate(raw_lines) if "[step] race:" in l), None)
    if start_idx is None:
        start_idx = next((i for i, l in enumerate(raw_lines) if "[qa] drive 1" in l), None)
    if start_idx is not None:
        for line in raw_lines[start_idx + 1:]:
            if "[step] " in line:
                break
            if "[perf] g " in line:
                m = re.search(r"\bup=(\d+)/\d+,(\d+)/\d+,", line)
                if m:
                    up_idx_vals.append(int(m.group(1)))
                    up_vtx_vals.append(int(m.group(2)))

up_idx = int(round(statistics.median(up_idx_vals))) if up_idx_vals else 0
up_vtx = int(round(statistics.median(up_vtx_vals))) if up_vtx_vals else 0

pic = data.get("pic") or os.path.join(run_dir, "quickrace.png")
abs_pic = pic if os.path.isabs(pic) else os.path.abspath(os.path.join(root, pic))
shot_url = f"file://{abs_pic}" if os.path.isfile(abs_pic) else "none"

# Build actually served in this run: `build=` on the [perf] start line.
run_build = "unknown"
for line in log_lines:
    m = re.search(r"\[perf\] start .* build=(\S+)", line)
    if m:
        run_build = m.group(1)
        break

# Ratchet against census/floors.json perf1080.
with open(os.path.join(root, "census", "floors.json")) as fh:
    fl = json.load(fh)["perf1080"]
tol = fl.get("tolerance", {})
r_min = f.get("min", 0) >= fl["min_fps"] - tol.get("min_fps_minus", 2)
r_spk = f.get("spikes", 1 << 30) <= fl["spikes"] + tol.get("spikes_plus", 0)
r_wst = f.get("worst_ms", 1 << 30) <= fl["worst_ms"] * tol.get("worst_ms_factor", 1.15)
ratchet = 1 if (ok and f and r_min and r_spk and r_wst) else 0
why = ",".join(n for n, good in (("min", r_min), ("spikes", r_spk), ("worst", r_wst)) if not good) or ("ok" if ratchet else "no-run")

print(
    ok,
    f.get("mean", 0),
    f.get("min", 0),
    f.get("fps_p50", 0),
    f.get("fps_p5", 0),
    f.get("worst_p50", 0),
    f.get("worst_ms", 0),
    f.get("spikes", 0),
    up_idx,
    up_vtx,
    is_1080,
    res_seen,
    run_build,
    ratchet,
    why,
    shot_url,
)
PY
  )

  # Rule Zero after the run: the build the page reported must be the one we checked (lane mode: the only check).
  [[ "$run_build" == unknown && $USE_DIRECT -eq 1 && -n "$WASM_STAMP" ]] && run_build="$WASM_STAMP"   # old logs: no build= field
  read -r run_build_ok run_build_why < <(build_match "$([[ "$run_build" == unknown ]] && echo "" || echo "$run_build")")
  void=0
  if [[ "$run_build_ok" != 1 && "${ALLOW_DIRTY_BUILD:-0}" != 1 ]]; then
    void=1
    echo "perf45: VOID run $i: page build=$run_build is not HEAD $HEAD_SHA ($run_build_why)" >&2
  fi

  verdict=FAIL
  if [[ $void -eq 1 ]]; then
    verdict="VOID(build)"
    any_void=1
  elif [[ "$is_1080" -ne 1 ]]; then
    verdict="FAIL(!1080p)"
    echo "perf45: ERROR run $i did NOT render at 1920x1080 (observed WebGL2 context: $res_seen)" >&2
    pass=0
  elif [[ "$ok" -eq 1 && "$min" =~ ^[0-9]+$ && "$spikes" =~ ^[0-9]+$ && "$min" -ge 45 && "$spikes" -eq 0 ]]; then
    verdict=PASS
  else
    pass=0
  fi
  if [[ $void -eq 0 && "$ratchet" -ne 1 ]]; then
    ratchet_pass=0
    verdict="$verdict/REGRESS($ratchet_why)"
  fi
  printf '%-4s %6s %5s %5s %5s %9s %8s %6s %7s %7s  %-14s %s\n' \
    "$i" "$mean" "$min" "$p50" "$p5" "$worst_p50" "$worst_ms" "$spikes" "$up_idx" "$up_vtx" "$verdict" "$shot_url"
  runs_json+="${runs_json:+,}{\"run\":$i,\"build\":\"$run_build\",\"buildMatch\":$([[ $run_build_ok == 1 ]] && echo true || echo false),\"mean\":\"$mean\",\"min\":\"$min\",\"spikes\":\"$spikes\",\"worst_ms\":\"$worst_ms\",\"floor45\":$([[ $verdict == PASS* ]] && echo true || echo false),\"ratchet\":$([[ $ratchet == 1 ]] && echo true || echo false),\"ratchetWhy\":\"$ratchet_why\",\"verdict\":\"$verdict\"}"
done

echo "---"
printf '{"head":"%s","build":"%s","buildMatch":%s,"allowDirty":%s,"void":%s,"floor45":%s,"ratchet":%s,"runs":[%s]}\n' \
  "$HEAD_SHA" "${WASM_STAMP:-remote}" "$([[ ${BUILD_OK:-1} == 1 && $any_void -eq 0 ]] && echo true || echo false)" \
  "$([[ ${ALLOW_DIRTY_BUILD:-0} == 1 ]] && echo true || echo false)" "$([[ $any_void -eq 1 ]] && echo true || echo false)" \
  "$([[ $pass -eq 1 ]] && echo true || echo false)" "$([[ $ratchet_pass -eq 1 ]] && echo true || echo false)" "$runs_json" \
  > "$BATCH_DIR/report.json"
echo "report: $BATCH_DIR/report.json"
if [[ $any_void -eq 1 ]]; then
  echo "VOID: a run measured a build that is not HEAD $HEAD_SHA"
  exit 3
fi
if [[ $pass -eq 1 ]]; then
  echo "PASS: every second >= 45 fps at 1920x1080 full visuals"
else
  echo "FLOOR RED: 45 fps floor not met (needs 1920x1080 active, min >= 45, and 0 seconds over 22.2 ms)"
fi
if [[ $ratchet_pass -ne 1 ]]; then
  echo "FAIL: regression vs census/floors.json perf1080 (min >= base-2, spikes <= base, worst_ms <= base*1.15)"
  exit 1
fi
if [[ $pass -ne 1 ]]; then
  echo "RATCHET OK: no regression vs census/floors.json (45 fps floor still red)"
  [[ "${PERF_STRICT45:-0}" == 1 ]] && exit 1
fi
exit 0
