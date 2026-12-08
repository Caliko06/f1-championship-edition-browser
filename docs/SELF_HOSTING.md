# Self-Hosting & Deploying a Fork

You can run FCE locally with `make serve` or deploy your own public or private instance on **Cloudflare Workers + R2 + Durable Objects**.

> **OpSec & Legal reminder:** Never commit credentials, API tokens, private keys, or PS3 disc files into your fork. `make test` enforces this via `tools/verify_invariants.py`.

---

## 1. Local Serving (Zero Cloud Setup)

For local play or LAN testing:
```sh
make build
make serve   # serves build-wasm-web/site/ on http://127.0.0.1:8090/
```

To test the exact Cloudflare Worker code locally without a Cloudflare account:
```sh
node deploy/dev_server.mjs --site build-wasm-web/site --disc game/PS3_GAME --port 8091
# or run the full local proof script:
bash deploy/proof.sh
```

> **HTTPS requirement:** Browsers expose `SharedArrayBuffer` (required for Emscripten pthreads) only on `http://localhost` / `http://127.0.0.1` or **HTTPS** origins sending `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`. If you reverse-proxy `web/serve.py` onto another hostname, terminate TLS in front of it.

---

## 2. Deploying Your Fork to Cloudflare Workers + R2

### Step 1: Choose a manifest profile

Configure your desired disc subset before building:

| Profile | Command | Circuits | Approximate R2 size |
|---|---|---:|---:|
| `chill` *(default)* | `-DF1CE_DATA_MANIFEST=chill` | 8 circuits, English | ~3.0 GiB |
| `lean` | `-DF1CE_DATA_MANIFEST=lean` | 19 circuits, English | ~5.2 GiB |
| `all` | `-DF1CE_DATA_MANIFEST=all` | Full disc (all languages & videos) | ~11.3 GiB |

Rebuild and stage Brotli grid chunks:
```sh
emcmake cmake -S src -B build-wasm-web -G Ninja -DF1CE_HOST=WEB -DCMAKE_BUILD_TYPE=Release -DF1CE_DATA_MANIFEST=chill
make build
make brc
```

### Step 2: Configure Wrangler for your account

Copy the fork template over `deploy/wrangler.jsonc`:
```sh
cp deploy/wrangler.example.jsonc deploy/wrangler.jsonc
```
Edit `deploy/wrangler.jsonc`:
- Set `"name"` to your Worker name.
- Set `"bucket_name"` to your R2 bucket name.
- *(Optional)* Uncomment `"routes"` and set your custom domain on a Cloudflare zone. Ensure **Always Use HTTPS** is enabled on that zone so `http://` redirects to `https://` and `crossOriginIsolated` stays `true`.
- Keep `"F1CE_PRIVATE": "0"` for public access, or set `"1"` for private key-gated access (see §3).

Install the pinned `wrangler` CLI:
```sh
make install-deploy
```

### Step 3: Provide credentials outside the repo

Create `~/.config/cloudflare/credentials.env` (chmod `600`, **never inside the repository**), or export the same variables in your shell:

```sh
CLOUDFLARE_API_TOKEN="<token with Workers Scripts Edit + R2 Admin>"
CLOUDFLARE_ACCOUNT_ID="<your Cloudflare account ID>"
R2_ACCESS_KEY_ID="<R2 S3 API access key>"
R2_SECRET_ACCESS_KEY="<R2 S3 API secret key>"
R2_ENDPOINT="https://<your Cloudflare account ID>.r2.cloudflarestorage.com"
```

*(Override the credential file path with `FCE_CRED_FILE=/path/to/file`.)*

### Step 4: Dry-run, then deploy

Verify your upload plan offline first (no network calls, no writes):
```sh
python3 deploy/deploy.py --dry-run --origin https://<your-domain-or-workers-dev>
```

Deploy everything (creates R2 bucket if missing, precompresses `f1ce*.wasm.br` with round-trip verification, stages `.brc/` chunks, uploads shell -> disc -> manifest in order, deploys the Worker, and runs live HTTP + Range + headless Chrome verification):
```sh
python3 deploy/deploy.py --origin https://<your-domain-or-workers-dev>
```

Common partial deploy flags:
- `--only shell`: re-upload only the WASM/HTML shell and redeploy the Worker (skips untouched disc files).
- `--skip-upload`: redeploy only `deploy/worker.mjs` and Durable Objects.
- `--no-browser`: skip the final headless Chrome check if Chromium is not installed on your deploy box.

---

## 3. Private Access Gate (`F1CE_PRIVATE=1`)

If you want your hosted instance restricted to yourself or friends:
1. Write a strong random passphrase to `~/.config/cloudflare/site.key` (chmod `600`, or set `FCE_KEY_FILE`).
2. Run:
   ```sh
   python3 deploy/deploy.py --set-visibility private --skip-upload --origin https://<your-domain>
   ```
3. Visit `https://<your-domain>/?key=<your-passphrase>` once; the Worker sets an `HttpOnly; Secure; SameSite=Lax` cookie (`f1ce_key`) and redirects to `/`. All unauthenticated requests return `403`.

To reopen publicly:
```sh
python3 deploy/deploy.py --set-visibility public --skip-upload --origin https://<your-domain>
```

---

## 4. Optional Persistent Multiplayer Lobby Host

To keep an open AI+human Grand Prix lobby hosted on your instance:
```sh
URL=https://<your-domain>/ make lobby-host
```
Configure `HOST_NAME` and `AUTO_START_S` via environment variables (see `tools/online_lobby_host.mjs`).
