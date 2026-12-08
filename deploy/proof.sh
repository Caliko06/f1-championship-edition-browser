#!/usr/bin/env bash
# Prove the deploy path locally (no Cloudflare account, no wrangler): unit tests in Node, then the real build booting
# through the same worker.mjs in headless Chrome, then the QA bot into the main menu. SITE / DISC / PORT / OUT override.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MAIN=$(git -C "$ROOT" worktree list --porcelain | sed -n 's/^worktree //p' | head -1)
pick() { if [ -e "$ROOT/$1" ]; then echo "$ROOT/$1"; else echo "$MAIN/$1"; fi; }
SITE=${SITE:-$(pick build-wasm-web/site)}
DISC=${DISC:-$(pick "game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME")}
PORT=${PORT:-8091}; OUT=${OUT:-${TMPDIR:-/tmp}/fce-worker-proof}; URL="http://127.0.0.1:$PORT/"; DEV_PID=""
# One TERM to the server this script started; anything but the expected SIGTERM exit is a real failure and gets named.
cleanup() {
  local status=$? rc=0
  trap - EXIT
  if [ -n "$DEV_PID" ] && kill -TERM "$DEV_PID" 2>/dev/null; then wait "$DEV_PID" 2>/dev/null || rc=$?; fi
  if [ "$rc" -ne 0 ] && [ "$rc" -ne 143 ]; then echo "== dev_server exited $rc during cleanup" >&2; fi
  exit "$status"
}
trap cleanup EXIT
mkdir -p "$OUT"
echo "== unit: worker.mjs in Node, local R2 fixture" && node "$ROOT/deploy/test_worker.mjs"
echo "== serve: $SITE + $DISC as R2 on $URL"
node "$ROOT/deploy/dev_server.mjs" --site "$SITE" --disc "$DISC" --port "$PORT" > "$OUT/dev.log" 2>&1 &
DEV_PID=$!
for _ in $(seq 40); do nc -z 127.0.0.1 "$PORT" && break; sleep 0.25; done
nc -z 127.0.0.1 "$PORT" || { echo "== dev_server never listened on $URL" >&2; exit 1; }
echo "== browser: isolation, a Range request from the page, one 1080p frame after 40 s"
EVAL="(async()=>{const r=await fetch('/PS3_GAME/USRDIR/audio/com/gbr06.idx',{headers:{Range:'bytes=100-199'}});return {isolated:self.crossOriginIsolated,sab:typeof SharedArrayBuffer!=='undefined',rangeStatus:r.status,contentRange:r.headers.get('content-range'),rangeBytes:(await r.arrayBuffer()).byteLength}})()" \
  node "$ROOT/tools/shot.mjs" "${URL}?F1CE_SKIP_INTRO=1" "$OUT/boot.png" 40 | tail -6
if strings -a "$SITE/f1ce.wasm" | grep -q '\[qa\] menu'; then
  echo "== bot: title -> profile -> main menu through the Worker"
  node "$ROOT/tools/qa.mjs" "$URL" menus "$OUT/qa" | tail -2
else
  echo "== bot: skipped, $SITE/f1ce.wasm predates the [qa] menu hook (point SITE at a newer build)"
fi
kill "$DEV_PID" 2>/dev/null; wait "$DEV_PID" 2>/dev/null   # dev_server writes its [dev] summary on shutdown
echo "== served by worker.mjs:" && grep '\[dev\] summary' "$OUT/dev.log" | tail -1
echo "== evidence in $OUT (boot.png, dev.log, qa/)"
