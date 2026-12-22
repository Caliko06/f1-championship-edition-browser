#!/usr/bin/env bash
# Runs QA scenarios (tools/qa.mjs) for THIS tree (main or a worktree) and prints one JSON line each; exit 1 if any failed.
#   bash tools/qa.sh [scenario|steps ...]     default: menus quickrace
#   QA_HOST=local|remote (default local; remote requires QA_SSH_HOST=user@host and optional QA_SSH_KEY)
#   QUERY='F1CE_..=..&..'  extra URL settings;  SNAP=1 a picture after every key;  STUCK_S=45;  PERF=1 exclusive machine
#   OUT=dir  where pictures and logs land (default qa-out/, gitignored)
#   MODEST=1  (macOS) the whole browser runs as a background task: efficiency cores only, low clock. The modest-device
#             stand-in for frame numbers; only comparable on an otherwise quiet machine.
# Each tree gets its own lane directory (~/fce-lanes/<lane>: src, build, site, port; tools/qa_lane.sh), so
# lanes build and run in parallel without touching each other; perf runs acquire the perf slot (qa_lane.sh).
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
SCEN=${*:-menus quickrace}
OUT=${OUT:-qa-out}
LANE=${FCE_LANE:-$(basename "$(git rev-parse --show-toplevel)")}; [ "$LANE" = FCE ] && LANE=main
REMOTE=${QA_SSH_HOST:-}
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=8)
[ -n "${QA_SSH_KEY:-}" ] && SSH+=(-i "$QA_SSH_KEY")
perf=0; { [ "${PERF:-0}" = 1 ] || [[ " $SCEN" == *" quickrace"* ]]; } && perf=1
H=${QA_HOST:-local}
if [ "$H" = remote ] && [ -z "$REMOTE" ]; then
  echo "qa: QA_HOST=remote requires QA_SSH_HOST=user@host" >&2
  exit 2
fi
ENVS=(LANE="$LANE" SCEN="$SCEN" QUERY="${QUERY:-}" SNAP="${SNAP:-}" STUCK_S="${STUCK_S:-45}" PERF=$perf J="${J:-6}" MODEST="${MODEST:-}")
mkdir -p "$OUT"
if [ "$H" = remote ]; then
  R=fce-lanes/$LANE
  "${SSH[@]}" "$REMOTE" "mkdir -p $R/src $R/tools" || exit 2
  rsync -rlp --checksum --delete --exclude generated -e "${SSH[*]}" src/ "$REMOTE:$R/src/"
  rsync -a -e "${SSH[*]}" tools/qa.mjs tools/_browser.mjs tools/build_stamp.py web/serve.py "$REMOTE:$R/tools/"
  "${SSH[@]}" "$REMOTE" "mkdir -p $R/census"; rsync -a -e "${SSH[*]}" census/menu_graph.json "$REMOTE:$R/census/"
  q=(); for e in "${ENVS[@]}"; do q+=("${e%%=*}=$(printf %q "${e#*=}")"); done
  q+=("BASE_SITE=${QA_REMOTE_SITE:-\$HOME/fce-remote/site}" "BASE_GEN=${QA_REMOTE_GEN:-\$HOME/fce-build/src/generated}")
  "${SSH[@]}" "$REMOTE" "${q[*]} bash -s" < tools/qa_lane.sh; rc=$?
  rsync -a -e "${SSH[*]}" "$REMOTE:$R/qa-out/" "$OUT"/
else
  R=$HOME/fce-lanes/$LANE
  mkdir -p "$R/src" "$R/tools"
  rsync -rlp --checksum --delete --exclude generated src/ "$R/src/"
  cp tools/qa.mjs tools/_browser.mjs tools/build_stamp.py web/serve.py "$R/tools/"
  mkdir -p "$R/census"; cp census/menu_graph.json "$R/census/"
  env "${ENVS[@]}" BASE_SITE="${BASE_SITE:-$ROOT/build-wasm-web/site}" BASE_GEN="${BASE_GEN:-$ROOT/src/generated}" bash tools/qa_lane.sh; rc=$?
  rsync -a "$R/qa-out/" "$OUT"/
fi
echo "qa: lane $LANE on $H, rc=$rc" >&2
exit $rc
