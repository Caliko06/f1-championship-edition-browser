#!/usr/bin/env python3
"""Upload the built page and disc to R2, driven by data_manifest.json (manifest uploaded last).

    python3 deploy/upload.py --dry-run
    python3 deploy/upload.py [--only shell|disc|manifest|all] [--transfers 8]

Disc files listed in the manifest's "brc" also go up as brotli grid chunks, PS3_GAME/<path>.brc/<i> from <site>/brc/
(tools/stage_brc.py), with the disc (--only disc|all), before the manifest that points the browser at them.
"""

import argparse, json, os, shutil, subprocess, sys, tempfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SITE = Path("build-wasm-web/site")
DISC_CANDIDATES = (
    Path("game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME"),
    Path("game/PS3_GAME"),
)
DISC_PREFIX = "PS3_GAME"
SHELL_SUFFIXES = {".html", ".js", ".mjs", ".wasm", ".json", ".css", ".png", ".svg", ".ico", ".br", ".bin",
                  ".jpg", ".webp", ".txt", ".xml", ".webmanifest"}  # + src/wasm/public (SEO, icons)
MANIFEST = "data_manifest.json"
REQUIRED_ENV = ("RCLONE_CONFIG_R2_ACCESS_KEY_ID", "RCLONE_CONFIG_R2_SECRET_ACCESS_KEY", "RCLONE_CONFIG_R2_ENDPOINT")


def default_build_path(relative):
    """Resolve gitignored build/disc paths from main checkout when invoked inside a worktree."""
    local = ROOT / relative
    if local.exists():
        return local
    res = subprocess.run(["git", "-C", str(ROOT), "worktree", "list", "--porcelain"], capture_output=True, text=True)
    if res.returncode != 0:
        return local
    main = next((l[9:] for l in res.stdout.splitlines() if l.startswith("worktree ")), None)
    return Path(main) / relative if main and (Path(main) / relative).exists() else local


def default_disc_path():
    for rel in DISC_CANDIDATES:
        p = default_build_path(rel)
        if p.exists():
            return p
    return default_build_path(DISC_CANDIDATES[0])


def human(n):
    for unit in ("B", "KiB", "MiB", "GiB"):
        if n < 1024 or unit == "GiB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024
    return f"{n:.1f} GiB"


class Plan:
    def __init__(self, name, source, destination, entries, bucket):
        self.name, self.source, self.destination, self.entries, self.bucket = name, source, destination, entries, bucket
        self.bytes = sum(size for _, _, size in entries)
        self.largest = max(entries, key=lambda e: e[2]) if entries else ("-", None, 0)

    @property
    def target(self):
        return f"R2:{self.bucket}/{self.destination}".rstrip("/")

    @property
    def compare_flag(self):
        # Raw disc files are immutable; shell, brotli chunks, and manifest can change content at identical size.
        return "--size-only" if self.name == "disc" else "--checksum"


def check_manifest_path(raw):
    path = PurePosixPath(raw)
    if not path.parts or path.is_absolute() or path.as_posix() != raw or ".." in path.parts or "\\" in raw:
        sys.exit(f"upload: refusing manifest path {raw!r}")
    return path


def disc_entries(manifest, disc, prefix):
    files = manifest.get("files")
    if not isinstance(files, dict) or not files:
        sys.exit("upload: manifest has no files")
    alias = manifest.get("alias") or {}   # an unpacked archive goes up under its served name (tools/stage_unpacked_disc.py)
    entries, bad = [], []
    for raw, size in sorted(files.items()):
        check_manifest_path(raw)
        raw = alias.get(raw, raw)
        path = check_manifest_path(raw)
        if not isinstance(size, int) or size < 0:
            sys.exit(f"upload: manifest size for {raw!r} is not a byte count")
        file = disc / path
        if not file.is_file():
            bad.append(raw)
        elif (actual := file.stat().st_size) != size:
            bad.append(f"{raw}: manifest {size}, disc {actual}")
        else:
            entries.append((f"{prefix}/{raw}", file, size))
    if bad:
        sys.exit(f"upload: {len(bad)} manifest entries do not match {disc} ({', '.join(bad[:3])}); regenerate manifest")
    return entries


def grid_count(size):
    # tools/stage_brc.py grid: [0, 1 MiB), [1, 4 MiB), then 4 MiB steps
    return 0 if size == 0 else 1 if size <= 1 << 20 else (size - 1) // (4 << 20) + 2


def brc_entries(manifest, site, prefix):
    entries, bad = [], []
    alias = manifest.get("alias") or {}
    for guest in manifest.get("brc", []):
        check_manifest_path(guest)
        n = grid_count(manifest["files"][guest])
        raw = alias.get(guest, guest)
        for i in range(n):
            file = site / "brc" / prefix / f"{raw}.brc" / str(i)
            if file.is_file():
                entries.append((f"{prefix}/{raw}.brc/{i}", file, file.stat().st_size))
            else:
                bad.append(f"{raw}.brc/{i}")
    if bad:
        sys.exit(f"upload: {len(bad)} brotli chunks missing under {site / 'brc'} ({', '.join(bad[:3])}); run tools/stage_brc.py")
    return entries


def shell_entries(site):
    entries, page, skipped = [], [], []
    for file in sorted(site.iterdir()):
        if file.name in (MANIFEST, "brc"):
            continue
        if not file.is_file() or (file.is_symlink() and file.resolve().is_dir()) or file.suffix.lower() not in SHELL_SUFFIXES:
            skipped.append(file.name)
            continue
        item = (file.name, file, file.stat().st_size)
        (page if file.name == "index.html" else entries).append(item)
    if skipped:
        print(f"upload: not publishing from the site dir: {', '.join(skipped)}")
    if not page:
        sys.exit(f"upload: {site}/index.html not found; build the web target first")
    return entries, page


def plan_all(args, manifest, manifest_path):
    plans = []
    page = None
    if args.only in ("all", "shell"):
        shell, page = shell_entries(args.site)
        if shell:
            plans.append(Plan("shell", args.site, "", shell, args.bucket))
    if args.only in ("all", "disc"):
        plans.append(Plan("disc", args.disc, DISC_PREFIX, disc_entries(manifest, args.disc, DISC_PREFIX), args.bucket))
    if args.only in ("all", "disc", "manifest") and manifest.get("brc"):
        plans.append(Plan("brc", args.site / "brc", "", brc_entries(manifest, args.site, DISC_PREFIX), args.bucket))
    if args.only in ("all", "manifest"):
        plans.append(Plan("manifest", manifest_path.parent, "", [(MANIFEST, manifest_path, manifest_path.stat().st_size)], args.bucket))
    # Upload index.html last so f1ce*.wasm(.br) and data_manifest.json are already live before browsers see ?v=<new>.
    if page:
        plans.append(Plan("page", args.site, "", page, args.bucket))
    return plans


def print_plan(plans, args, manifest_path):
    print(f"bucket R2:{args.bucket}  endpoint {os.environ.get('RCLONE_CONFIG_R2_ENDPOINT', '<unset>')}")
    print(f"manifest {manifest_path} ({human(manifest_path.stat().st_size)})\n")
    for p in plans:
        key, _, size = p.largest
        print(f"{p.name:9s} {len(p.entries):4d} objects  {human(p.bytes):>10s}  largest {key} {human(size)}")
    print(f"{'total':9s} {sum(len(p.entries) for p in plans):4d} objects  {human(sum(p.bytes for p in plans)):>10s}\n")
    for p in plans:
        print(f"  rclone copy {p.source} {p.target} --files-from <{len(p.entries)} paths> {p.compare_flag} --no-traverse")


def upload_plan(plan, args, scratch):
    listfile = Path(scratch) / f"{plan.name}.txt"
    listfile.write_text("\n".join(sorted(path.relative_to(plan.source).as_posix() for _, path, _ in plan.entries)) + "\n")
    print(f"\nupload: {plan.name}: {len(plan.entries)} objects, {human(plan.bytes)} -> {plan.target}")
    cmd = [
        "rclone", "copy", str(plan.source), plan.target, "--files-from", str(listfile),
        plan.compare_flag, "--no-traverse", "--copy-links",
        "--transfers", str(args.transfers), "--checkers", str(max(4, args.transfers)),
        "--stats", "15s", "--stats-one-line", "-v",
    ]
    if (rc := subprocess.run(cmd).returncode) != 0:
        sys.exit(f"upload: rclone copy for {plan.name} failed with {rc}")
    if args.verify:
        check = ["rclone", "check", str(plan.source), plan.target, "--files-from", str(listfile),
                 plan.compare_flag, "--one-way", "--copy-links"]
        if subprocess.run(check).returncode != 0:
            sys.exit(f"upload: rclone check for {plan.name} found differences")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--site", type=Path, default=None)
    p.add_argument("--disc", type=Path, default=None)
    p.add_argument("--manifest", type=Path, default=None)
    p.add_argument("--bucket", default="fce")
    p.add_argument("--only", choices=("all", "shell", "disc", "manifest"), default="all")
    p.add_argument("--transfers", type=int, default=4)
    p.add_argument("--verify", dest="verify", action="store_true", default=True)
    p.add_argument("--no-verify", dest="verify", action="store_false")
    p.add_argument("--dry-run", action="store_true")
    args = p.parse_args()
    args.site = args.site or default_build_path(DEFAULT_SITE)
    site_disc = args.site / "PS3_GAME"
    args.disc = args.disc or (site_disc.resolve() if (site_disc / "PARAM.SFO").is_file() else default_disc_path())

    manifest_path = args.manifest or args.site / MANIFEST
    for path, what in ((args.site, "site directory"), (args.disc, "disc directory"), (manifest_path, "manifest")):
        if not path.exists():
            sys.exit(f"upload: {what} not found: {path}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        sys.exit(f"upload: cannot read {manifest_path}: {error}")

    plans = plan_all(args, manifest, manifest_path)
    if not args.dry_run:
        if not shutil.which("rclone"):
            sys.exit("upload: rclone not found; install it or use --dry-run")
        missing = [k for k in REQUIRED_ENV if not os.environ.get(k)]
        if missing:
            sys.exit(f"upload: credentials missing ({', '.join(missing)}); load ~/.config/cloudflare/credentials.env")
        ver = subprocess.run(["rclone", "version"], capture_output=True, text=True).stdout.splitlines()
        print(f"upload: {ver[0] if ver else 'rclone'}")

    print_plan(plans, args, manifest_path)
    if args.dry_run:
        print("\ndry run: nothing was uploaded, nothing was deployed")
        return

    with tempfile.TemporaryDirectory(prefix="fce-upload-") as scratch:
        for plan in plans:
            upload_plan(plan, args, scratch)
    print(f"\nupload: done, {sum(len(p.entries) for p in plans)} objects, {human(sum(p.bytes for p in plans))}")


if __name__ == "__main__":
    main()
