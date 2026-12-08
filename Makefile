.PHONY: help doctor brief install-deploy bootstrap configure build brc test e2e verify-live perf1080 rsi serve deploy-dry break lobby-host clean-build

BUILD_DIR ?= build-wasm-web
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
	subprocess.run(["c++","-std=c++20","-O2","-Isrc/runtime","tools/dump_elf.cpp","src/runtime/self_decrypt.cpp","-lz","-o",str(bin_out)],check=True); \
	subprocess.run([str(bin_out),str(disc/"USRDIR/EBOOT.BIN"),str(out/"EBOOT.elf")],check=True); \
	subprocess.run([str(bin_out),str(disc/"USRDIR/ONLINE.BIN"),str(out/"ONLINE.elf")],check=True); \
	subprocess.run([sys.executable,"src/tools/recomp.py"],check=True); \
	subprocess.run([sys.executable,"src/tools/recomp.py","online"],check=True); \
	subprocess.run([sys.executable,"src/tools/spu_native_fn.py"],check=True)'

configure: ## Configure Emscripten WebAssembly build in $(BUILD_DIR)
	emcmake cmake -S src -B $(BUILD_DIR) -G Ninja -DF1CE_HOST=WEB -DCMAKE_BUILD_TYPE=Release

build: ## Build f1ce, f1ce_online, and stage $(SITE_DIR) automatically
	@if [ ! -f "$(BUILD_DIR)/build.ninja" ]; then $(MAKE) configure; fi
	ninja -C $(BUILD_DIR)

brc: ## Stage brotli grid chunks of the compressible disc files under $(SITE_DIR)/brc + the manifest's "brc" list (deploy does it too)
	python3 tools/stage_brc.py $(SITE_DIR)

test: ## Run invariants, flag + upstream patch registry checks, hermetic Worker tests, serve.py == worker.mjs protocol conformance, deploy dry-run (all run; exit 1 if any fails)
	@rc=0; \
	python3 tools/verify_invariants.py || rc=1; \
	python3 tools/flags.py --check || rc=1; \
	python3 tools/patches.py --check || rc=1; \
	node deploy/test_worker.mjs || rc=1; \
	node tools/protocol_conformance.mjs || rc=1; \
	if [ -f "$(SITE_DIR)/index.html" ]; then python3 deploy/deploy.py --dry-run || rc=1; else echo "SKIP deploy dry-run: no staged site at $(SITE_DIR) (run make build)"; fi; \
	exit $$rc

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
	node tools/e2e_prod_gate.mjs "$$url" --mode "$${MODE:-all}" --out qa-out/e2e-gate-run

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

verify-live: ## Run browser E2E (Worker dev_server), OPFS 5-mode, and 2-visit saves proof in parallel (isolated ports/profiles)
	@bash -euo pipefail -c '\
	  mkdir -p qa-out/verify-live; \
	  $(MAKE) e2e >qa-out/verify-live/e2e.log 2>&1 & p_e2e=$$!; \
	  node tools/test_opfs_range.mjs >qa-out/verify-live/opfs.log 2>&1 & p_opfs=$$!; \
	  ( \
	    out=qa-out/verify-live/saves; prof=$$(mktemp -d "$${TMPDIR:-/tmp}/fce-saves.XXXXXX"); \
	    rm -rf "$$out" && mkdir -p "$$out"; \
	    port=$$(python3 -c "import socket; s=socket.socket(); s.bind((\"127.0.0.1\",0)); print(s.getsockname()[1]); s.close()"); \
	    python3 web/serve.py "$(SITE_DIR)" "$$port" 127.0.0.1 >/dev/null 2>"$$out/serve.err" & spid=$$!; \
	    trap "kill $$spid 2>/dev/null || true; wait $$spid 2>/dev/null || true; rm -rf \"$$prof\"" EXIT INT TERM; \
	    for i in $$(seq 1 100); do curl -fsS "http://127.0.0.1:$$port/rooms" >/dev/null 2>&1 && break; sleep 0.05; done; \
	    P="wait:12,Enter,@LoadProfile,wait:3,Enter,@SinglePlayer"; \
	    PROFILE_DIR="$$prof" node tools/saves_qa.mjs "http://127.0.0.1:$$port/" "$$P,dumpfs:before,pick:Options,wait:4,z,wait:4,ArrowUp,wait:2,ArrowRight,wait:2,z,wait:3,Escape,wait:12,dumpfs:confirm" "$$out/s1" && \
	    PROFILE_DIR="$$prof" node tools/saves_qa.mjs "http://127.0.0.1:$$port/" "$$P,dumpfs:visit2" "$$out/s2" && \
	    ! diff -q "$$out/s1/"*.fs-before.txt "$$out/s1/"*.fs-confirm.txt >/dev/null && \
	    diff -u "$$out/s1/"*.fs-confirm.txt "$$out/s2/"*.fs-visit2.txt; \
	  ) >qa-out/verify-live/saves.log 2>&1 & p_saves=$$!; \
	  rc=0; \
	  for spec in "e2e:$$p_e2e" "opfs:$$p_opfs" "saves:$$p_saves"; do \
	    name=$${spec%%:*}; pid=$${spec#*:}; \
	    if wait "$$pid"; then echo "PASS verify-live/$$name"; else echo "FAIL verify-live/$$name (tail):"; tail -n 25 "qa-out/verify-live/$$name.log"; rc=1; fi; \
	  done; \
	  exit $$rc'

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
