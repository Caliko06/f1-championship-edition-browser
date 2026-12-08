# Security & OpSec Policy

## Scope

This repository hosts the browser runtime, local server (`web/serve.py`), and Cloudflare Worker + Durable Objects (`deploy/worker.mjs`, `deploy/room.mjs`, `deploy/practice.mjs`) for FCE in the browser.

## Reporting a Vulnerability

Please do **not** open a public GitHub issue for security vulnerabilities (such as Worker auth bypass, path traversal, WebSocket DoS, or credential leaks).

Instead, report it privately via **GitHub Security Advisories** ("Report a vulnerability" under the Security tab of this repository) with:
- Affected file(s) and endpoint(s)
- Minimal reproduction steps or failing test case
- Impact assessment

## Built-in Security & OpSec Controls

- **Secrets masking:** `src/runtime/loader.cpp` and `src/wasm/index.html` redact `PASSWORD`, `KEY`, and `TOKEN` environment/query parameters before logging.
- **Private site gate:** When `F1CE_PRIVATE=1` in `deploy/wrangler.jsonc`, `deploy/worker.mjs` uses constant-time comparison against the `F1CE_SITE_KEY` Cloudflare secret and fails closed (`503`) if the secret is unset.
- **Path traversal & upload hardening:** `web/serve.py`, `deploy/worker.mjs`, and `deploy/upload.py` reject `..`, backslashes, and absolute manifest paths, enforce `X-Content-Type-Options: nosniff`, and cap WebSocket frame sizes (`16 MiB`) and room/inbox limits.
- **Automated OpSec gate:** `tools/verify_invariants.py` (`opsec-no-personal-leaks` and `repo-hygiene-no-disc-or-upstream`, run by `make test`) blocks commits containing:
  - Disc binaries/archives (`.elf`, `.bin`, `.wad`, `.bik`, `.7z`, `.iso`, `.pkg`) or `game/` / `dl/` / `up/`
  - Personal home paths (`/Users/...`, `/home/...`), private/Tailscale SSH hosts, or hardcoded API tokens/private keys
  - Broken `.claude/` worktree gitlinks
- **Credentials location:** Cloudflare and R2 credentials live strictly outside the repository (default `~/.config/cloudflare/credentials.env`, overridden via `FCE_CRED_FILE` or environment variables). `.gitignore` excludes `*.env`, `*.key`, and `deploy/.dev.vars`.
