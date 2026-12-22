#!/usr/bin/env bash
# Runs on the QA host (local or remote over ssh), started by tools/qa.sh after syncing the lane.
# One lane = one tree (main or a worktree) = its own src, build, site and port under ~/fce-lanes/<lane>, so lanes never
# build into each other. Runs take slots: SLOTS (default 4) functional runs at once per machine; a perf run (scenario
# quickrace*, or PERF=1) takes two, so at most two other games share the machine while frames are measured.
# Env: LANE SCEN QUERY SNAP STUCK_S PERF J MODEST BASE_SITE (site with PS3_GAME + data_manifest.json) BASE_GEN (src/generated)
# Anything this lane used to throw away goes to $R/lane.log instead.
set -uo pipefail
export PATH=$HOME/.local/node/bin:/opt/homebrew/bin:$PATH
command -v ninja >/dev/null || PATH=$(python3 -m site --user-base)/bin:$PATH   # pip install --user ninja
R=$HOME/fce-lanes/$LANE
LOG=$R/lane.log
mkdir -p "$R/site" "$R/qa-out" "$HOME/fce-lanes/.slots"
EMSDK_ENV=${EMSDK_ENV:-${EMSDK:+$EMSDK/emsdk_env.sh}}
EMSDK_ENV=${EMSDK_ENV:-$HOME/emsdk/emsdk_env.sh}
if [ -f "$EMSDK_ENV" ]; then source "$EMSDK_ENV" >> "$LOG" 2>&1 || echo "emsdk env failed: see $LOG" >&2; fi

# build (first time: generated code cloned from the base tree, configure; then incremental)
[ -d "$R/src/generated" ] || { cp -cR "$BASE_GEN" "$R/src/generated" 2>>"$LOG" || cp -R "$BASE_GEN" "$R/src/generated"; }
if [ ! -f "$R/build/build.ninja" ]; then
  emcmake cmake -S "$R/src" -B "$R/build" -G Ninja -DF1CE_HOST=WEB -DF1CE_BROWSER_DATA=ON > "$R/configure.log" 2>&1 || { tail -20 "$R/configure.log"; exit 2; }
fi
ninja -C "$R/build" -j"${J:-6}" > "$R/build.log" 2>&1 || { grep -m5 -A3 "error" "$R/build.log" || tail -20 "$R/build.log"; exit 2; }
ln -sfn "$BASE_SITE/PS3_GAME" "$R/site/PS3_GAME"
cp "$BASE_SITE/data_manifest.json" "$R/site/"
cp "$BASE_SITE/seed_profiles.json" "$R/site/" 2>/dev/null || echo "qa: no seed_profiles.json in $BASE_SITE (a lane starts with 0 profiles)" >&2   # the profile screen needs it
[ -f "$BASE_SITE/online_warm.json" ] && cp "$BASE_SITE/online_warm.json" "$R/site/"
cp "$R/build/f1ce.js" "$R/build/f1ce.wasm" "$R/src/wasm/index.html" "$R/site/"
for f in "$R"/build/f1ce_online.*; do [ -e "$f" ] && cp "$f" "$R/site/"; done   # the online image is optional
hash_wasm=$(command -v md5 >/dev/null && md5 -q "$R/site/f1ce.wasm" || md5sum "$R/site/f1ce.wasm" | cut -d' ' -f1)
echo "build $LANE@$(hostname -s): $hash_wasm" >&2

# the lane's own server (port from the lane name)
PORT=$((8100 + $(printf %s "$LANE" | cksum | cut -d' ' -f1) % 400))
SERVE_PID=""
if ! nc -z 127.0.0.1 $PORT; then
  python3 "$R/tools/serve.py" "$R/site" $PORT 127.0.0.1 > "$R/serve.log" 2>&1 &
  SERVE_PID=$!
  ready=0
  for i in $(seq 50); do nc -z 127.0.0.1 $PORT && { ready=1; break; }; sleep 0.2; done
  if [ "$ready" -ne 1 ]; then
    echo "qa_lane: serve.py failed to start on :$PORT" >&2
    tail -20 "$R/serve.log" >&2
    kill "$SERVE_PID" 2>/dev/null || true
    exit 2
  fi
fi

# slots (mkdir is atomic; a slot older than 40 min is stale)
S=$HOME/fce-lanes/.slots; held=()
want=1; { [ "${PERF:-0}" = 1 ] || [[ " $SCEN" == *" quickrace"* ]]; } && want=2
release() { [ -n "${SERVE_PID:-}" ] && kill "$SERVE_PID" 2>/dev/null || true; for s in "${held[@]:-}"; do [ -n "$s" ] && rmdir "$S/$s"; done; }
trap release EXIT
# perf runs queue on one mutex first, so two of them never each hold one slot and wait forever for the other
if [ $want = 2 ]; then
  until mkdir "$S/perf" 2>>"$LOG"; do [ -n "$(find "$S/perf" -maxdepth 0 -mmin +40 2>>"$LOG")" ] && rmdir "$S/perf"; sleep 5; done
  held+=(perf)
fi
got() { local n=0; for s in ${held[@]+"${held[@]}"}; do [ "$s" != perf ] && n=$((n + 1)); done; echo $n; }   # empty held: bash 3.2 under set -u
while [ "$(got)" -lt $want ]; do
  for s in $(seq -f slot%g 0 $(( ${SLOTS:-4} - 1 ))); do
    [ -n "$(find "$S/$s" -maxdepth 0 -mmin +40 2>>"$LOG")" ] && rmdir "$S/$s"
    [ "$(got)" -lt $want ] && mkdir "$S/$s" 2>>"$LOG" && held+=("$s")
  done
  # a perf run that got one slot keeps it and waits for the other; a functional run waits for any
  [ "$(got)" -lt $want ] && sleep 5
done

cd "$R" && rm -rf qa-out && mkdir qa-out
fails=0; set -f   # step lists like ArrowDown*4 are not globs
for s in $SCEN; do
  QUERY="${QUERY:-}" SNAP="${SNAP:-}" STUCK_S="${STUCK_S:-45}" ${MODEST:+taskpolicy -b} node tools/qa.mjs "http://127.0.0.1:$PORT/" "$s" qa-out || fails=$((fails + 1))
done
set +f
if command -v sips >/dev/null; then for f in qa-out/*.png qa-out/*.jpg; do [ -f "$f" ] && sips -Z 640 "$f" >> "$LOG" 2>&1; done; fi
exit $((fails > 0))
