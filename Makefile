.PHONY: help doctor brief install-deploy bootstrap configure build build-eboot build-online stage-html brc test check sync e2e e2e-adv verify-live mp-transitions qa-online-dash qa-lighting perf1080 rsi serve deploy-dry break lobby-host clean-build

BUILD_DIR ?= build-wasm-web
# UNPACKED_WADS=1 (re)configures with -DF1CE_UNPACKED_WADS=ON (S4 design C), UNPACKED_WADS=0 back to OFF; unset = no change.
UNPACKED_WADS ?=
SITE_DIR  ?= $(BUILD_DIR)/site
PORT      ?= 8090

help: ## Show available targets
	@awk 'BEGIN {FS = ":.*## "} /^[a-zA-Z0-9_-]+:.*## / {printf "  \033[36m%-16s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

doctor: ## Verify toolchain, pinned wrangler, disc, and staged site artifacts
	python3 tools/doctor.py

install-deploy: ## Install pinned deploy dependencies (wrangler) from lockfile
	npm --prefix deploy ci

bootstrap: ## Decrypt EBOOT.BIN/ONLINE.BIN from game/ disc into src/input/ and generate PPU/SPU translated C++ sources
	python3 -c 'import pathlib,subprocess,sys; \
	cands=[pathlib.Path("game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME"),pathlib.Path("game/PS3_GAME")]; \
	disc=next((p for p in cands if (p/"PARAM.SFO").is_file()),None); \
	disc or sys.exit("bootstrap: unpack PS3_GAME into game/PS3_GAME first"); \
	out=pathlib.Path("src/input"); out.mkdir(parents=True,exist_ok=True); \
	bin_out=pathlib.Path("$(BUILD_DIR)/dump_elf"); bin_out.parent.mkdir(parents=True,exist_ok=True); \
	subprocess.run(["c++","-std=c++20","-O2","-Isrc","tools/dump_elf.cpp","src/runtime/self_decrypt.cpp","-o",str(bin_out)],check=True); \
	subprocess.run([str(bin_out),str(disc),"EBOOT",str(out/"EBOOT.elf")],check=True); \
	subprocess.run([str(bin_out),str(disc),"ONLINE",str(out/"ONLINE.elf")],check=True); \
	subprocess.run([sys.executable,"src/tools/recomp.py"],check=True); \
	subprocess.run([sys.executable,"src/tools/recomp.py","online"],check=True); \
	subprocess.run([sys.executable,"src/tools/spu_native_fn.py"],check=True)'

configure: ## Configure Emscripten WebAssembly build in $(BUILD_DIR)
	emcmake cmake -S src -B $(BUILD_DIR) -G Ninja -DF1CE_HOST=WEB -DCMAKE_BUILD_TYPE=Release$(if $(UNPACKED_WADS), -DF1CE_UNPACKED_WADS=$(if $(filter 1,$(UNPACKED_WADS)),ON,OFF))

build: ## Build f1ce, f1ce_online, and stage $(SITE_DIR) automatically
	@if [ ! -f "$(BUILD_DIR)/build.ninja" ] || [ -n "$(UNPACKED_WADS)" ]; then $(MAKE) configure; fi
	ninja -C $(BUILD_DIR)

build-eboot: ## Fast incremental build: EBOOT (f1ce.{js,wasm}) + index.html only (skips f1ce_online relink)
	@if [ ! -f "$(BUILD_DIR)/build.ninja" ]; then $(MAKE) configure; fi
	ninja -C $(BUILD_DIR) $(abspath $(SITE_DIR))/f1ce.js $(abspath $(SITE_DIR))/f1ce.wasm $(abspath $(SITE_DIR))/index.html

build-online: ## Fast incremental build: ONLINE (f1ce_online.{js,wasm}) + index.html only (skips f1ce relink)
	@if [ ! -f "$(BUILD_DIR)/build.ninja" ]; then $(MAKE) configure; fi
	ninja -C $(BUILD_DIR) $(abspath $(SITE_DIR))/f1ce_online.js $(abspath $(SITE_DIR))/f1ce_online.wasm $(abspath $(SITE_DIR))/index.html

stage-html: ## Instant (<0.1s) index.html staging with current engine build stamp (zero WASM relink)
	python3 tools/build_stamp.py --html $(BUILD_DIR)/build_stamp.cpp src/wasm/index.html $(SITE_DIR)/index.html
	cp -p src/wasm/public/* $(SITE_DIR)/

brc: ## Stage brotli grid chunks of the compressible disc files under $(SITE_DIR)/brc + the manifest's "brc" list (deploy does it too)
	python3 tools/stage_brc.py $(SITE_DIR)

test: ## Run full live check suite (invariants, flags, patches, Worker tests, protocol conformance, deploy dry-run; quiet by default, VERBOSE=1 for full output)
	@SITE_DIR="$(SITE_DIR)" python3 tools/check.py --all --no-cache $(if $(filter 1,$(VERBOSE)),--verbose,)

check: ## Fast diff-aware + content-addressed cached check + next-gate router (FIX=1 auto-syncs flags/patches, RSI=1 includes re-rsi)
	@SITE_DIR="$(SITE_DIR)" python3 tools/check.py --diff $(if $(filter 1,$(FIX)),--fix,) $(if $(filter 1,$(RSI)),--rsi,) $(if $(filter 1,$(VERBOSE)),--verbose,)

sync: ## Regenerate census/flags.tsv, src/runtime/flags_known.inc, and census/patches.tsv in one shot
	@python3 tools/flags.py && python3 tools/patches.py

e2e: ## Run autonomous 4-gate E2E suite (contracts, grid picture lighting, 2P Practice+reconnect, 2P GP finish) against URL (default local Worker dev_server.mjs)
	@rm -rf qa-out/e2e-gate-run && mkdir -p qa-out; \
	url="$(URL)"; pid=""; \
	cleanup() { [ -n "$$pid" ] && kill "$$pid" 2>/dev/null && wait "$$pid" 2>/dev/null || true; }; \
	trap cleanup EXIT INT TERM; \
	if [ -z "$$url" ]; then \
	  port=$$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'); \
	  node deploy/dev_server.mjs --site "$(SITE_DIR)" --port "$$port" --quiet >/dev/null 2>qa-out/e2e-serve.err & pid=$$!; \
	  url="http://127.0.0.1:$$port/"; \
	  i=0; while [ $$i -lt 100 ]; do \
	    kill -0 "$$pid" 2>/dev/null || { echo "dev_server.mjs exited:"; cat qa-out/e2e-serve.err; exit 1; }; \
	    curl -fsS "$${url}rooms" >/dev/null 2>&1 && break; \
	    sleep 0.05; i=$$((i+1)); \
	  done; \
	  curl -fsS "$${url}rooms" >/dev/null 2>&1 || { echo "dev_server.mjs did not become ready"; exit 1; }; \
	fi; \
	SITE_DIR="$(SITE_DIR)" node tools/e2e_prod_gate.mjs "$$url" --mode "$${MODE:-all}" --out qa-out/e2e-gate-run

e2e-adv: ## Run autonomous adversarial multiplayer browser loop (1080p/MSAA, map voting, consecutive races, departures, P2P fallback)
	@url="$${URL:-}"; \
	if [ -z "$$url" ]; then \
	  port=$$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'); \
	  F1CE_READY_COUNTDOWN_MS=6000 F1CE_READY_ALL_MS=1500 node deploy/dev_server.mjs --site $(SITE_DIR) --port "$$port" --quiet >qa-out/adv-server.log 2>&1 & \
	  spid=$$!; trap "kill $$spid 2>/dev/null || true; wait $$spid 2>/dev/null || true" EXIT INT TERM; \
	  for i in $$(seq 1 100); do curl -fsS "http://127.0.0.1:$$port/rooms" >/dev/null 2>&1 && break; sleep 0.05; done; \
	  url="http://127.0.0.1:$$port"; \
	fi; \
	node tools/qa_adversarial_mp.mjs "$$url" --out qa-out/adv-mp

verify-live: ## 2-lane wave-packed browser E2E: Wave 1 (contracts+opfs + 1-lane picture || 1-lane saves), Wave 2 (practice), Wave 3 (gp) — shared dev_server, never >2 game lanes
	@bash -euo pipefail -c '\
	  mkdir -p qa-out/verify-live; rc=0; \
	  port=$$(python3 -c "import socket; s=socket.socket(); s.bind((\"127.0.0.1\",0)); print(s.getsockname()[1]); s.close()"); \
	  F1CE_READY_COUNTDOWN_MS=6000 F1CE_READY_ALL_MS=800 node deploy/dev_server.mjs --site "$(SITE_DIR)" --port "$$port" --quiet >/dev/null 2>qa-out/verify-live/serve.err & spid=$$!; \
	  prof=$$(mktemp -d "$${TMPDIR:-/tmp}/fce-saves.XXXXXX"); \
	  trap "kill $$spid 2>/dev/null || true; wait $$spid 2>/dev/null || true; rm -rf \"$$prof\"" EXIT INT TERM; \
	  url="http://127.0.0.1:$$port/"; \
	  for i in $$(seq 1 150); do curl -fsS "$${url}rooms" >/dev/null 2>&1 && break; sleep 0.02; done; \
	  curl -fsS "$${url}rooms" >/dev/null 2>&1 || { echo "dev_server.mjs did not become ready"; cat qa-out/verify-live/serve.err; exit 1; }; \
	  SITE_DIR="$(SITE_DIR)" node tools/e2e_prod_gate.mjs "$$url" --mode contracts --out qa-out/verify-live/e2e-contracts >qa-out/verify-live/contracts.log 2>&1 & p_ct=$$!; \
	  node tools/test_opfs_range.mjs >qa-out/verify-live/opfs.log 2>&1 & p_opfs=$$!; \
	  SITE_DIR="$(SITE_DIR)" node tools/e2e_prod_gate.mjs "$$url" --mode picture --out qa-out/verify-live/e2e-picture >qa-out/verify-live/picture.log 2>&1 & p_pic=$$!; \
	  ( \
	    out=qa-out/verify-live/saves; rm -rf "$$out" && mkdir -p "$$out"; \
	    P="start,Enter,@LoadProfile,pick:LoadProfile,@SinglePlayer"; \
	    PROFILE_DIR="$$prof" node tools/saves_qa.mjs "$$url" "$$P,dumpfs:before,pick:Options,@DrivingAids,z,@MEN_DA_G,ArrowUp,wait:0.4,ArrowRight,wait:0.4,z,@DrivingAids,Escape,savewait,dumpfs:confirm" "$$out/s1" && \
	    PROFILE_DIR="$$prof" node tools/saves_qa.mjs "$$url" "$$P,dumpfs:visit2" "$$out/s2" && \
	    ! diff -q "$$out/s1/"*.fs-before.txt "$$out/s1/"*.fs-confirm.txt >/dev/null && \
	    diff -u "$$out/s1/"*.fs-confirm.txt "$$out/s2/"*.fs-visit2.txt; \
	  ) >qa-out/verify-live/saves.log 2>&1 & p_saves=$$!; \
	  for spec in "contracts:$$p_ct" "opfs:$$p_opfs" "picture:$$p_pic" "saves:$$p_saves"; do \
	    name=$${spec%%:*}; pid=$${spec#*:}; \
	    if wait "$$pid"; then echo "PASS verify-live/$$name"; else echo "FAIL verify-live/$$name (tail):"; tail -n 25 "qa-out/verify-live/$$name.log"; rc=1; fi; \
	  done; \
	  if SITE_DIR="$(SITE_DIR)" node tools/e2e_prod_gate.mjs "$$url" --mode practice --out qa-out/verify-live/e2e-practice >qa-out/verify-live/practice.log 2>&1; then echo "PASS verify-live/practice"; else echo "FAIL verify-live/practice (tail):"; tail -n 25 qa-out/verify-live/practice.log; rc=1; fi; \
	  if SITE_DIR="$(SITE_DIR)" node tools/e2e_prod_gate.mjs "$$url" --mode gp --out qa-out/verify-live/e2e-gp >qa-out/verify-live/gp.log 2>&1; then echo "PASS verify-live/gp"; else echo "FAIL verify-live/gp (tail):"; tail -n 25 qa-out/verify-live/gp.log; rc=1; fi; \
	  exit $$rc'

qa-online-dash: ## 2-client Main Menu online dash E2E (auto-spawns dev_server.mjs)
	SITE_DIR="$(SITE_DIR)" node tools/qa_online_dash.mjs $(URL)

qa-lighting: ## Picture lighting gate (lit asphalt + car against sky, band 0.55-0.85)
	@url="$(URL)"; pid=""; \
	trap '[ -n "$$pid" ] && kill $$pid 2>/dev/null && wait $$pid 2>/dev/null || true' EXIT INT TERM; \
	if [ -z "$$url" ]; then \
	  port=$$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'); \
	  node deploy/dev_server.mjs --site "$(SITE_DIR)" --port "$$port" --quiet >/dev/null 2>&1 & pid=$$!; \
	  url="http://127.0.0.1:$$port/"; \
	  for i in $$(seq 1 150); do curl -fsS "$${url}rooms" >/dev/null 2>&1 && break; sleep 0.02; done; \
	fi; \
	node tools/qa.mjs "$$url" lighting qa-out/lighting

mp-transitions: ## 2-lane MP transitions E2E: rapid Practice switching, queued in-race GP join + warm OPFS switches, online load countdown <= 1.5 s
	SITE_DIR="$(SITE_DIR)" node tools/qa_mp_transitions.mjs

break: ## Players-break-it E2E: 13 browser scenarios + 34 server abuse cases vs the local Worker (~6 min; ONLY=regex)
	node tools/qa_break.mjs "$(ONLY)"

lobby-host: ## Host a persistent public AI+human lobby (override with URL=https://...)
	node tools/online_lobby_host.mjs $${URL:-http://127.0.0.1:8090/}

serve: ## Serve $(SITE_DIR) locally via real Worker (deploy/dev_server.mjs) on PORT=$(PORT)
	node deploy/dev_server.mjs --site $(SITE_DIR) --port $(PORT)

deploy-dry: ## Print full deployment plan without network or writes
	python3 deploy/deploy.py --dry-run

brief: ## One-shot agent briefing: repo map, prod vs local, open gates, proofs, and latest telemetry
	python3 tools/agent_brief.py

perf1080: ## Run 1080p >= 45 fps floor benchmark (quiet machine only — do not run alongside heavy jobs)
	bash tools/perf45.sh $(RUNS)

rsi: ## Audit repo against RE-RSI mechanical rules
	re-rsi audit .

clean-build: ## Clean Ninja build outputs safely (preserves CMake config and disc)
	@if [ -f "$(BUILD_DIR)/build.ninja" ]; then ninja -C $(BUILD_DIR) -t clean; fi
