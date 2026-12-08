# Contributing

Contributions that improve browser performance, compatibility, multiplayer reliability, or developer ergonomics are welcome.

## Ground Rules

1. **No copyrighted game assets:** Never commit PS3 disc dumps, decrypted ELFs, WADs, Bink videos, audio, or generated `src/generated*/` files.
2. **OpSec hygiene:** Never commit absolute home paths (`/Users/...`, `/home/...`), SSH hosts/IPs, API tokens, credentials, or `.claude/` worktrees. `tools/verify_invariants.py` rejects these automatically.
3. **Preserve visual & audio fidelity:** Default shipping settings stay `1920x1080` + 4x MSAA + Motion Blur + 16x AF with original game assets intact. Improve frame pacing through real rendering/streaming optimizations rather than lowering defaults.
4. **Dual-server protocol parity:** `web/serve.py` (local) and `deploy/worker.mjs` (production) implement one protocol. Any change to routes, headers, Range semantics, `/rooms`, `/rooms/claim`, `/rooms/stream`, `/room`, or `/practice` must update **both** servers and pass `node tools/protocol_conformance.mjs`.
5. **Keep `up/` read-only:** `up/` is an optional local reference clone of `mauricristiano95-hub/F1_CE_PS3` at `ec02474`. All changes belong in `src/`, `deploy/`, `web/`, `tools/`, and `docs/`.

## Keeping Registries Up to Date

- **Added or removed an `F1CE_*` flag?** Regenerate the flag registry:
  ```sh
  python3 tools/flags.py
  ```
  This updates `census/flags.tsv` and `src/runtime/flags_known.inc`.
- **Patched a new function or file in `src/`?** Regenerate the upstream patch registry:
  ```sh
  python3 tools/patches.py
  ```
  This updates `census/patches.tsv`.

## Verification Before Opening a PR

Run the full fast verification suite (must exit `0`):
```sh
make test
```

If your change touches the WASM runtime, renderer, frontend Lua, or multiplayer flows, rebuild and run the browser E2E gate:
```sh
make build
make e2e
```

## Documentation Discipline

- Never hardcode test/check pass counts in Markdown files (e.g. `N/N passed`): `tools/verify_invariants.py` rejects hardcoded counts so docs cannot drift from reality. Name the verification command instead.
- Ground technical claims in `docs/re/` with code paths, guest addresses, or reproducible commands (`V` = verified, `I` = inferred, `U` = unverified).
