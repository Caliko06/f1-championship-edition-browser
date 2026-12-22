#!/usr/bin/env bash
# Where the CPU goes in a real race, one command, on a finished build-wasm-web (relinks only, the build is untouched):
#   tools/prof.sh [function ...]          extra names: print their callers
# Env: QUERY (default F1CE_60FPS=1), PORT (8098), OUT (qa-out/prof). Quiet machine only for fps; shares are fine loaded.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD; B=$ROOT/build-wasm-web; P=$B/prof; OUT=${OUT:-$ROOT/qa-out/prof}; PORT=${PORT:-8098}
mkdir -p "$P/site" "$OUT"
link=$(ninja -C "$B" -t commands site/f1ce.js | grep -- ' -o f1ce.js' | tail -1)
[ -n "$link" ] || { echo "prof: no link command for site/f1ce.js (run make build-eboot first)" >&2; exit 1; }
(cd "$B" && eval "${link/ -o f1ce.js/ --profiling-funcs -o $P/site/f1ce.js}")
for f in "$B"/site/*; do n=${f##*/}; [ "$n" = f1ce.js ] || [ "$n" = f1ce.wasm ] || ln -sfn "$f" "$P/site/$n"; done
node deploy/dev_server.mjs --site "$P/site" --port "$PORT" --quiet > "$OUT/server.log" 2>&1 & srv=$!
trap 'kill $srv 2>/dev/null || true' EXIT
QUERY=${QUERY:-F1CE_60FPS=1} QA_TRACE="$OUT/trace.json" node tools/qa.mjs "http://127.0.0.1:$PORT/" quickrace "$OUT" > "$OUT/qa.log" 2>&1 \
  || { tail -5 "$OUT/qa.log" >&2; exit 1; }
node tools/trace_hot.mjs "$OUT/trace.json" 25 "$@"
