#!/usr/bin/env python3
"""One idempotent command from build-wasm-web/site to a verified live site.

    python3 deploy/deploy.py [--dry-run] [--build] [--only shell|disc|manifest|all]
                             [--skip-upload] [--skip-worker] [--skip-verify] [--no-browser]
                             [--set-visibility public|private] [--origin URL]
"""
import argparse, contextlib, io, json, os, re, subprocess, sys, time, urllib.error, urllib.parse, urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEPLOY = ROOT / "deploy"
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))
import build_stamp
CRED_FILE = Path(os.environ.get("FCE_CRED_FILE", str(Path.home() / ".config/cloudflare/credentials.env")))
_DEFAULT_KEY = Path.home() / ".config/cloudflare/site.key"
KEY_FILE = Path(os.environ.get("FCE_KEY_FILE", str(_DEFAULT_KEY)))
DEFAULT_SITE, BUILD_DIR, MANIFEST = Path("build-wasm-web/site"), Path("build-wasm-web"), "data_manifest.json"
LOCAL_WRANGLER = DEPLOY / "node_modules/.bin" / ("wrangler.cmd" if os.name == "nt" else "wrangler")
BLOCK, TIMEOUT = 1 << 20, 30
BROWSER = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

# build stamp (tools/build_stamp.py): the commit in the staged page's meta and in the wasm's data
STAMP_PAGE = re.compile(rb'<meta name="fce-build" content="([^"]*)"')
STAMP_WASM = re.compile(rb'fce-build=([0-9a-f]+(?:\+dirty)?|nogit)')
stamp_of = lambda data, rx: (m.group(1).decode() if (m := rx.search(data)) else "none")

QUIET = False
say = lambda line="": None if QUIET else print(line, flush=True)
step = lambda name: say(f"\n== {name}")


def die(msg):
    print(f"\nFAILED: {msg}", flush=True)
    sys.exit(1)


def wrangler_cmd(require=True):
    if require and not LOCAL_WRANGLER.exists():
        die(f"pinned wrangler not found at {LOCAL_WRANGLER}; run: npm --prefix deploy ci")
    return [str(LOCAL_WRANGLER)]


def run(cmd, cwd=None, stdin=None, quiet=False):
    say("  $ " + " ".join(cmd))
    res = subprocess.run(cmd, cwd=cwd, input=stdin, text=True, capture_output=True)
    if not quiet and res.stdout.strip():
        for line in res.stdout.strip().splitlines()[-12:]:
            say(f"    {line}")
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip().splitlines()
        say(f"    exit {res.returncode}: {detail[-1] if detail else 'no output'}")
    return res



def load_env():
    if CRED_FILE.exists():
        for raw in CRED_FILE.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                os.environ.setdefault(k.strip(), v.strip().strip('"').strip("'"))
    for src, dst in (("R2_ACCESS_KEY_ID", "RCLONE_CONFIG_R2_ACCESS_KEY_ID"),
                     ("R2_SECRET_ACCESS_KEY", "RCLONE_CONFIG_R2_SECRET_ACCESS_KEY"),
                     ("R2_ENDPOINT", "RCLONE_CONFIG_R2_ENDPOINT")):
        if os.environ.get(src):
            os.environ.setdefault(dst, os.environ[src])
    os.environ.setdefault("RCLONE_CONFIG_R2_TYPE", "s3")
    os.environ.setdefault("RCLONE_CONFIG_R2_PROVIDER", "Cloudflare")


def cfg_val(key, default):
    m = re.search(rf'"{key}"\s*:\s*"([^"]*)"', (DEPLOY / "wrangler.jsonc").read_text(encoding="utf-8"))
    return m.group(1) if m else default


is_private = lambda: cfg_val("F1CE_PRIVATE", "") not in ("", "0", "false")
site_key = lambda: KEY_FILE.read_text(encoding="utf-8").strip() if KEY_FILE.exists() else ""


def wire_credentials(dry):
    step("credentials")
    needed = ["CLOUDFLARE_API_TOKEN", "RCLONE_CONFIG_R2_ACCESS_KEY_ID",
              "RCLONE_CONFIG_R2_SECRET_ACCESS_KEY", "RCLONE_CONFIG_R2_ENDPOINT"]
    say(f"  source {CRED_FILE}  {'found' if CRED_FILE.exists() else 'MISSING'}")
    for k in needed:
        say(f"  {k:34s} {'set' if os.environ.get(k) else 'MISSING'}")
    say(f"  {KEY_FILE.name:34s} {'set' if site_key() else 'MISSING'}")
    missing = [k for k in needed if not os.environ.get(k)]
    if missing and not dry:
        die("credentials missing: " + ", ".join(missing))


def _wasm_input_mtime():
    newest = 0.0
    for rel in build_stamp.WASM_INPUTS:
        p = ROOT / rel
        if p.is_file():
            newest = max(newest, p.stat().st_mtime)
        elif p.is_dir():
            for child in p.rglob("*"):
                if child.is_file() and "__pycache__" not in child.parts:
                    newest = max(newest, child.stat().st_mtime)
    return newest


def preflight(args, dry=False):
    step("preflight")
    mpath = args.site / MANIFEST
    if not (args.site / "index.html").exists():
        die(f"no page at {args.site}/index.html; run with --build or pass --site")
    if not mpath.exists():
        die(f"no {mpath}; the page cannot start without it")
    files = (json.loads(mpath.read_text(encoding="utf-8")).get("files") or {})
    if not files:
        die(f"{mpath} lists no files")
    newest_src = _wasm_input_mtime()
    shell_files = [p for p in args.site.iterdir() if p.is_file()]
    say(f"  worker            {cfg_val('name', 'fce')}  private={'yes' if is_private() else 'no'}")
    say(f"  bucket            {args.bucket}\n  artifact root     {args.site}")
    say(f"  shell             {len(shell_files)} objects, {sum(p.stat().st_size for p in shell_files) / (1 << 20):.1f} MiB")
    say(f"  disc manifest     {len(files)} files, {sum(files.values()) / (1 << 30):.2f} GiB")
    big_k, big_sz = max(files.items(), key=lambda kv: kv[1])
    say(f"  largest object    {big_k} ({big_sz / (1 << 20):.0f} MiB)")
    for name in ("f1ce.wasm", "f1ce_online.wasm"):
        p = (args.site / name).resolve()
        if p.exists():
            stale = p.stat().st_mtime < newest_src
            say(f"  {name:17s} {p.stat().st_size / (1 << 20):.1f} MiB, {'OLDER than src/ (pass --build)' if stale else 'newer than src/'}")
        elif name == "f1ce_online.wasm":
            say(f"  {name:17s} MISSING from {args.site}")
    eng = build_stamp.engine_stamp(ROOT)
    page = build_stamp.stamp_of_html(args.site / "index.html")
    wasms = {n: build_stamp.stamp_of_wasm(args.site / n) for n in ("f1ce.wasm", "f1ce_online.wasm") if (args.site / n).exists()}
    say(f"  build stamp       page {page}, " + ", ".join(f"{n} {v}" for n, v in wasms.items()) + f"; engine {eng}")
    if {page, *wasms.values()} != {eng}:
        msg = "the staged site is not one build of the engine commit (rebuild: --build)"
        if not dry:
            die(msg)
        say(f"  WARNING           {msg}")
        stamp_note = f"WARN: mismatch vs engine={eng}"
    elif eng.endswith("+dirty"):
        say(f"  WARNING           engine inputs have uncommitted changes ({eng})")
        stamp_note = f"WARN: dirty ({eng})"
    else:
        stamp_note = "ok"
    return files, {"page": page, "wasms": wasms, "engine_head": eng, "note": stamp_note}


def build(args, dry):
    step("build (ninja, incremental)")
    if not (args.build_dir / "build.ninja").exists():
        die(f"{args.build_dir} is not configured; run emcmake configure first")
    if dry:
        return say(f"  would run: ninja -C {args.build_dir}")
    t0 = time.time()
    if run(["ninja", "-C", str(args.build_dir)], cwd=ROOT, quiet=True).returncode != 0:
        die(f"ninja failed ({time.time() - t0:.0f}s)")
    say(f"  built in {time.time() - t0:.0f}s")


def ensure_bucket(args, dry):
    step(f"bucket {args.bucket}")
    if dry:
        return say(f"  dry run: would check r2:{args.bucket} and create if absent")
    listing = subprocess.run(["rclone", "lsd", "r2:"], capture_output=True, text=True)
    if listing.returncode == 0 and any(l.split()[-1] == args.bucket for l in listing.stdout.splitlines() if l.split()):
        sz = subprocess.run(["rclone", "size", f"r2:{args.bucket}"], capture_output=True, text=True).stdout.strip().replace("\n", ", ")
        return say(f"  exists: {sz or 'empty'}")
    say(f"  missing: creating {args.bucket}")
    if run(wrangler_cmd() + ["r2", "bucket", "create", args.bucket], cwd=DEPLOY, quiet=True).returncode != 0:
        die(f"could not create bucket {args.bucket}")


def fingerprint(site):
    fp = {p.name: (p.stat().st_size, p.stat().st_mtime_ns)
          for p in sorted(site.iterdir()) if p.name not in ("PS3_GAME", "brc") and p.is_file()}
    brc_dir = site / "brc"
    if brc_dir.is_dir():
        for p in sorted(brc_dir.rglob("*")):
            if p.is_file():
                fp[p.relative_to(site).as_posix()] = (p.stat().st_size, p.stat().st_mtime_ns)
    return fp


def precompress(args, dry):
    # <wasm>.br, brotli -q 11: the Worker serves it to br clients (deploy/worker.mjs acceptsBr). Rebuilt whenever the
    # wasm changed (the .br no longer decodes to it), and round-tripped against the wasm before it can be uploaded.
    step("precompress wasm (brotli -q 11)")
    jobs = []
    for name in ("f1ce.wasm", "f1ce_online.wasm", "shader_seed.bin"):   # deploy/worker.mjs PRECOMPRESSED
        wasm, br = args.site / name, args.site / (name + ".br")
        if not wasm.exists():
            continue
        if dry:
            fresh = br.exists() and br.stat().st_mtime >= wasm.stat().st_mtime
            say(f"  {br.name} ({br.stat().st_size / 1e6:.2f} MB), would verify" if fresh
                else f"  would run: brotli -q 11 -w 24 -f -o {br} {wasm}")
            continue
        if br.exists() and subprocess.run(["brotli", "-d", "-c", str(br)], capture_output=True).stdout == wasm.read_bytes():
            say(f"  {br.name} decodes to {wasm.name} ({br.stat().st_size / 1e6:.2f} MB), kept")
            continue
        tmp = br.with_name(br.name + ".tmp")
        jobs.append((wasm, br, tmp, subprocess.Popen(["brotli", "-q", "11", "-w", "24", "-f", "-o", str(tmp), str(wasm)])))
    for wasm, br, tmp, proc in jobs:
        if proc.wait() != 0:
            tmp.unlink(missing_ok=True)
            die(f"brotli failed on {wasm.name}")
        back = subprocess.run(["brotli", "-d", "-c", str(tmp)], capture_output=True).stdout
        if back != wasm.read_bytes():
            tmp.unlink(missing_ok=True)
            die(f"{br.name} does not decompress to {wasm.name}")
        tmp.replace(br)
        say(f"  {br.name} {br.stat().st_size / 1e6:.2f} MB (from {wasm.stat().st_size / 1e6:.1f} MB), round trip ok")


def stage_brc(args, dry):
    # Brotli grid chunks of the compressible disc files + the manifest's "brc" list (tools/stage_brc.py: incremental,
    # every chunk decoded and compared with the disc). Before the upload, so the manifest never names a missing chunk.
    step("stage brotli disc chunks (tools/stage_brc.py)")
    cmd = [sys.executable, str(ROOT / "tools/stage_brc.py"), str(args.site)]
    if dry:
        return say("  would run: " + " ".join(cmd))
    if run(cmd, cwd=ROOT).returncode != 0:
        die("stage_brc failed")


def upload(args, dry):
    step(f"upload ({args.only}: shell -> disc -> manifest, manifest last)")
    cmd = [sys.executable, str(DEPLOY / "upload.py"), "--site", str(args.site),
           "--bucket", args.bucket, "--only", args.only, "--transfers", str(args.transfers)]
    disc = args.site / "PS3_GAME"
    if disc.exists():
        cmd += ["--disc", str(disc.resolve())]
    if dry:
        say("  would run: " + " ".join(cmd))
        if str(DEPLOY) not in sys.path:
            sys.path.insert(0, str(DEPLOY))
        import upload as upload_mod
        manifest_path = args.site / MANIFEST
        u_disc = disc.resolve() if disc.exists() else upload_mod.default_disc_path()
        for path, what in ((args.site, "site directory"), (u_disc, "disc directory"), (manifest_path, "manifest")):
            if not path.exists():
                die(f"upload dry-run failed: upload: {what} not found: {path}")
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            die(f"upload dry-run failed: cannot read {manifest_path}: {error}")
        u_args = argparse.Namespace(
            site=args.site, disc=u_disc, manifest=manifest_path,
            bucket=args.bucket, only=args.only, transfers=args.transfers,
            verify=True, dry_run=True,
        )
        buf = io.StringIO()
        try:
            with contextlib.redirect_stdout(buf):
                plans = upload_mod.plan_all(u_args, manifest, manifest_path)
                upload_mod.print_plan(plans, u_args, manifest_path)
                print("\ndry run: nothing was uploaded, nothing was deployed")
        except SystemExit as exc:
            die(f"upload dry-run failed: {exc}")
        say("\n".join("  | " + l for l in buf.getvalue().splitlines() if l.strip()))
        return sum(len(p.entries) for p in plans), sum(p.bytes for p in plans)
    before = fingerprint(args.site)
    if run(cmd, cwd=ROOT, quiet=True).returncode != 0:
        die("upload failed")
    after = fingerprint(args.site)
    moved = sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))
    if moved:
        die(f"the artifact changed during the upload ({', '.join(moved)}); let the build settle and re-run deploy.py")
    return None


def default_origin():
    if os.environ.get("FCE_DEPLOY_ORIGIN"):
        return os.environ["FCE_DEPLOY_ORIGIN"].rstrip("/")
    pat = cfg_val("pattern", "")
    if pat:
        return ("https://" + pat.lstrip("/").rstrip("/*")) if not pat.startswith("http") else pat.rstrip("/")
    return "https://play.example.com"


def deploy_worker(dry):
    step(f"worker {cfg_val('name', 'fce')}")
    if dry:
        st = "installed" if LOCAL_WRANGLER.exists() else "MISSING (run: npm --prefix deploy ci)"
        say(f"  would run: {' '.join(wrangler_cmd(False))} deploy   (in deploy/; {st})")
        return None
    res = run(wrangler_cmd() + ["deploy"], cwd=DEPLOY, quiet=True)
    if res.returncode != 0:
        die("wrangler deploy failed")
    out = res.stdout + res.stderr
    custom_host = cfg_val("pattern", "")
    for line in out.splitlines():
        if "workers.dev" in line or (custom_host and custom_host in line):
            say(f"  {line.strip()}")
    urls = re.findall(r"https://[\w.-]+\.workers\.dev", out)
    return urls[0].rstrip("/") if urls else None


def ensure_secret(dry):
    step("site key secret")
    if not is_private():
        return say("  worker is public: no key needed")
    key = site_key()
    if not key:
        die(f"worker is private but {KEY_FILE} is missing; write it or pass --set-visibility public")
    if dry:
        return say(f"  would check `{' '.join(wrangler_cmd(False))} secret list` and put F1CE_SITE_KEY if absent")
    w = wrangler_cmd()
    listed = subprocess.run(w + ["secret", "list"], cwd=DEPLOY, capture_output=True, text=True)
    if "F1CE_SITE_KEY" in (listed.stdout + listed.stderr):
        return say("  F1CE_SITE_KEY present: not rewritten")
    if run(w + ["secret", "put", "F1CE_SITE_KEY"], cwd=DEPLOY, stdin=key, quiet=True).returncode != 0:
        die("could not write F1CE_SITE_KEY")
    say("  F1CE_SITE_KEY written from the key file")


def set_visibility(vis, dry):
    val = "1" if vis == "private" else "0"
    cfg = DEPLOY / "wrangler.jsonc"
    text = cfg.read_text(encoding="utf-8")
    updated = re.sub(r'("F1CE_PRIVATE"\s*:\s*")[^"]*(")', rf"\g<1>{val}\g<2>", text, count=1)
    if updated == text:
        return say(f"  already {vis}")
    say(f"  wrangler.jsonc: F1CE_PRIVATE={val}")
    if not dry:
        cfg.write_text(updated, encoding="utf-8")


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **k):
        return None


def fetch(url, method="GET", headers=None, cookie=None, follow=True, limit=None):
    req = urllib.request.Request(url, method=method, headers={"User-Agent": BROWSER, "Accept": "*/*", **(headers or {})})
    if cookie:
        req.add_header("Cookie", cookie)
    opener = urllib.request.build_opener() if follow else urllib.request.build_opener(NoRedirect())
    try:
        with opener.open(req, timeout=TIMEOUT) as r:
            return r.status, {k.lower(): v for k, v in r.headers.items()}, (b"" if method == "HEAD" else r.read(limit))
    except urllib.error.HTTPError as e:
        return e.code, {k.lower(): v for k, v in e.headers.items()}, (b"" if method == "HEAD" else e.read(4096))
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        return 0, {}, str(e).encode()


def browser_checks(origin):
    out = ROOT / "qa-out/deploy-live/isolation.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    say(f"\n  browser: {origin}/ (headless Chrome, shot.mjs, 8s)")
    try:
        res = subprocess.run(["node", str(ROOT / "tools/shot.mjs"), origin + "/", str(out), "8"],
                             capture_output=True, text=True, timeout=240)
    except (OSError, subprocess.TimeoutExpired) as err:
        return [("browser: ran", False, str(err))]
    facts, parse_err = {}, None
    for line in (l.strip() for l in res.stdout.splitlines()):
        if line.startswith("{") and '"crossOriginIsolated"' in line:
            try:
                facts = json.loads(line)
            except ValueError as err:
                parse_err = str(err)
    errors = [l for l in res.stdout.splitlines() if "[pageerror]" in l or "[reqfail]" in l]
    if parse_err:
        errors.append(f"bad facts JSON: {parse_err}")
    return [
        ("browser: crossOriginIsolated", facts.get("crossOriginIsolated") is True, str(facts.get("crossOriginIsolated", "no facts"))),
        ("browser: SharedArrayBuffer", facts.get("sab") is True, str(facts.get("sab"))),
        ("browser: WebGL2 context", facts.get("webgl2") is True, str(facts.get("webgl2"))),
        ("browser: no page errors", not errors, f"{len(errors)} error(s)" + (f": {errors[0][:60]}" if errors else "")),
    ]


def verify(origin, args, files, failures, browser=True):
    checks, private, cookie = [], is_private(), ""
    add = lambda name, ok, detail: checks.append((name, bool(ok), detail))

    st, h, _ = fetch(origin.replace("https://", "http://", 1) + "/", follow=False)
    add("edge: http is a redirect to https", st in (301, 308) and h.get("location", "").startswith("https://"), f"{st} -> {h.get('location', '-')}")
    if private:
        st, _, _ = fetch(origin + "/", follow=False)
        add("gate: no cookie is 403", st == 403, str(st))
        st, _, _ = fetch(origin + "/?key=wrong", follow=False)
        add("gate: wrong key is 403", st == 403, str(st))
        st, h, _ = fetch(origin + "/?key=" + urllib.parse.quote(site_key(), safe=""), follow=False)
        m = re.search(r"(f1ce_key=[^;]+)", h.get("set-cookie", ""))
        cookie = m.group(1) if m else ""
        add("gate: right key is 302 + cookie", st == 302 and bool(cookie), f"{st} {cookie[:9]}...")

    st, h, page = fetch(origin + "/", cookie=cookie, limit=65536)
    live_build, local_build = stamp_of(page, STAMP_PAGE), build_stamp.stamp_of_html(args.site / "index.html")
    add("build: live page is the local build", live_build == local_build, f"{live_build} / {local_build}")
    add("page: 200 text/html", st == 200 and "text/html" in h.get("content-type", ""), f"{st} {h.get('content-type', '-')}")
    add("page: COOP/COEP allow threads",
        h.get("cross-origin-opener-policy") == "same-origin" and h.get("cross-origin-embedder-policy") == "require-corp",
        f"COOP={h.get('cross-origin-opener-policy', '-')} COEP={h.get('cross-origin-embedder-policy', '-')}")

    st, _, body = fetch(origin + "/" + MANIFEST, cookie=cookie, limit=1 << 22)
    try:
        remote_manifest = json.loads(body) if st == 200 else {}
    except ValueError:
        remote_manifest = {}
    remote = remote_manifest.get("files") or {}
    manifest_alias = remote_manifest.get("alias") or {}
    add("manifest: served and complete", st == 200 and len(remote) == len(files) and sum(remote.values()) == sum(files.values()),
        f"{st} {len(remote)}/{len(files)} files")

    for label, name, req in (("wasm", "f1ce.wasm", True), ("online wasm", "f1ce_online.wasm", False)):
        p = (args.site / name).resolve()
        if req or p.exists():
            st, h, _ = fetch(f"{origin}/{name}", method="HEAD", cookie=cookie)
            add(f"{label}: HEAD matches local size",
                st == 200 and h.get("content-type") == "application/wasm"
                and int(h.get("content-length", "0")) == p.stat().st_size and h.get("accept-ranges") == "bytes",
                f"{st} {h.get('content-length', '-')}/{p.stat().st_size}")

    for name in ("f1ce.wasm", "f1ce_online.wasm", "shader_seed.bin"):
        p = (args.site / name).resolve()
        if (args.site / (name + ".br")).exists():
            st, h, body = fetch(f"{origin}/{name}", cookie=cookie, headers={"Accept-Encoding": "br"})
            back = subprocess.run(["brotli", "-d", "-c"], input=body, capture_output=True).stdout if st == 200 else b""
            wasm_stamp = stamp_of(back, STAMP_WASM) if name.endswith(".wasm") else local_build
            add(f"{name}: br answer decodes to the local file",
                st == 200 and h.get("content-encoding") == "br" and back == p.read_bytes() and wasm_stamp == local_build,
                f"{st} {h.get('content-encoding', '-')} {len(body)}B on the wire, build {wasm_stamp}")

    st, _, body = fetch(origin + "/room", cookie=cookie)
    add("room: /room answers 426 websocket only", st == 426 and b"websocket" in body.lower(), f"{st} {body.decode('utf-8', 'replace').strip()[:40]}")
    st, h, body = fetch(origin + "/room/info", cookie=cookie)
    add("room: /room/info answers 200 JSON", st == 200 and "application/json" in h.get("content-type", "") and b'"online"' in body,
        f"{st} {body.decode('utf-8', 'replace')[:60]}")

    key, size = max(files.items(), key=lambda kv: kv[1])
    key = manifest_alias.get(key, key)   # an unpacked archive is served under its own name
    url = origin + "/PS3_GAME/" + "/".join(urllib.parse.quote(part) for part in key.split("/"))
    off, end = (size // 2 // BLOCK) * BLOCK, min((size // 2 // BLOCK) * BLOCK + BLOCK - 1, size - 1)
    st, h, body = fetch(url, headers={"Range": f"bytes={off}-{end}"}, cookie=cookie)
    add("range: exact 206 block inside the largest object",
        st == 206 and len(body) == end - off + 1 and h.get("content-range") == f"bytes {off}-{end}/{size}",
        f"{st} {h.get('content-range', '-')} {len(body)}B")
    st, h, _ = fetch(url, headers={"Range": f"bytes={size}-"}, cookie=cookie)
    add("range: past the end is 416 */size", st == 416 and h.get("content-range") == f"bytes */{size}", f"{st} {h.get('content-range', '-')}")
    st, h, _ = fetch(url, method="HEAD", cookie=cookie)
    add("disc: HEAD 200 with immutable cache", st == 200 and "immutable" in h.get("cache-control", ""), f"{st} {h.get('cache-control', '-')}")
    st, _, _ = fetch(origin + "/does-not-exist.bin", cookie=cookie)
    add("404: missing object", st == 404, str(st))
    st, _, _ = fetch(origin + "/perf", method="POST", cookie=cookie, headers={"content-type": "text/plain"})
    add("telemetry: POST /perf is 204", st == 204, str(st))
    if browser:
        checks.extend(browser_checks(origin))

    say(f"\n  {origin}")
    for name, ok, detail in checks:
        say(f"  {'ok  ' if ok else 'FAIL'} {name:46s} {detail}")
        if not ok:
            failures.append(f"{origin} {name}: {detail}")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--site", type=Path, default=None)
    p.add_argument("--build-dir", type=Path, default=BUILD_DIR)
    p.add_argument("--bucket", default=None)
    p.add_argument("--only", choices=("all", "shell", "disc", "manifest"), default="all")
    p.add_argument("--transfers", type=int, default=8)
    p.add_argument("--build", action="store_true")
    p.add_argument("--skip-upload", action="store_true")
    p.add_argument("--skip-worker", action="store_true")
    p.add_argument("--skip-verify", action="store_true")
    p.add_argument("--no-browser", action="store_true")
    p.add_argument("--set-visibility", choices=("private", "public"))
    p.add_argument("--origin", default=None)
    p.add_argument("--timeout", type=int, default=30)
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("-q", "--quiet", action="store_true")
    args = p.parse_args()

    args.site = args.site or DEFAULT_SITE
    if not args.site.is_absolute():
        args.site = ROOT / args.site
    load_env()
    args.origin = (args.origin or default_origin()).rstrip("/")
    args.bucket = args.bucket or cfg_val("bucket_name", "fce")
    global TIMEOUT, QUIET
    TIMEOUT = args.timeout
    QUIET = bool(args.quiet and args.dry_run)

    if args.set_visibility:
        step("visibility")
        set_visibility(args.set_visibility, args.dry_run)
        if not args.dry_run:
            args.skip_verify = False
    wire_credentials(args.dry_run)
    if args.build:
        build(args, args.dry_run)
    files, stamp_info = preflight(args, dry=args.dry_run)
    ensure_bucket(args, args.dry_run)
    upload_summary = None
    if not args.skip_upload:
        if args.only in ("all", "shell"):
            precompress(args, args.dry_run)
        if args.only in ("all", "disc", "manifest"):
            stage_brc(args, args.dry_run)
        upload_summary = upload(args, args.dry_run)
    workers_dev = None
    if not args.skip_worker:
        workers_dev = deploy_worker(args.dry_run)
        ensure_secret(args.dry_run)

    failures = []
    if not args.skip_verify:
        if args.dry_run:
            step("verify (dry run)")
            say("  would run live acceptance checks against " + args.origin)
        else:
            step("verify live")
            verify(args.origin, args, files, failures, browser=not args.no_browser)
            if workers_dev and workers_dev != args.origin.rstrip("/"):
                verify(workers_dev, args, files, failures, browser=False)
    if failures:
        say("\n" + "\n".join(f"  - {l}" for l in failures))
        die(f"{len(failures)} live check(s) failed")
    if not args.dry_run and not args.skip_verify:
        receipt_path = ROOT / "qa-out/deploy-live/report.json"
        receipt_path.parent.mkdir(parents=True, exist_ok=True)
        receipt = {
            "deployedAt": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "origin": args.origin,
            "stamp": stamp_info["page"],
            "head": build_stamp.repo_head(ROOT),
            "wasms": {
                n: (args.site / n).resolve().stat().st_size
                for n in ("f1ce.wasm", "f1ce_online.wasm")
                if (args.site / n).exists()
            },
            "ok": True,
        }
        tmp = receipt_path.with_suffix(".tmp")
        tmp.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
        tmp.replace(receipt_path)
    if args.dry_run and args.quiet:
        n_files, total_bytes = upload_summary if upload_summary is not None else (len(files), sum(files.values()))
        print(
            f"PASS deploy dry-run: {n_files} files ({total_bytes / (1 << 30):.2f} GiB), "
            f"stamp={stamp_info['page']} ({stamp_info['note']})",
            flush=True,
        )
        return
    say("\ndone. " + ("dry run: nothing changed." if args.dry_run else
                      "uploaded and deployed; live verification skipped." if args.skip_verify else "deployment verified live."))


if __name__ == "__main__":
    main()
