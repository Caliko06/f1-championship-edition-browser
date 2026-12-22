#!/usr/bin/env python3
"""Build an S4 design C staging tree from an unpacked PS3_GAME disc (opt-in, no runtime change).

    python3 tools/stage_unpacked_disc.py <disc_ps3_game_dir> <out_ps3_game_dir>
            [--dry-run] [--tracks monaco,silverstone,...] [--verify] [--emit-sizes-json <path>]

Two effects, both confined to <out_ps3_game_dir>:
  * every file that is not a Wad-class archive is mirrored as a symlink to the disc (cheap: the disc is
    ~11 GB and only the archives change), and
  * every Wad-class archive (a `.wad` whose header is `u32 version (1), u32 count` with a valid
    hash/offset/size/stored directory, i.e. what `src/tools/wad.py` opens) is written unpacked by
    `tools/unpack_wad.py` under its served name (served_rel: offline.wad -> offline.u1.wad, the retail file stays
    linked at its own name): each entry stored decoded, so the guest's Wad::open memcpys instead of
    running LZSS. `size` per entry is unchanged, so read sizes, hashes and entry order are identical.

`.wad` files that are not Wad-class archives stay verbatim symlinks. The 0xfc04fce5 files
(audio/grainengine/*: per-car engine sound banks) and the 0xfffb7464 files (audio/com*, commentary
banks) have no version-1 table, so `tools/unpack_wad.py` cannot open them and they must not be
rewritten; they are classified by header magic and reported, never touched.

Caching: <out_ps3_game_dir>/.unpack_state.json keys each unpacked archive by
[src_size, src_mtime_ns]; a re-run whose source size/mtime and output size all still match reuses
the existing file without decoding it again, so staging is instant after the first pass.

--dry-run prints the exact Wad-class census (path, current size, entries, staged size) plus the
verbatim list and writes nothing except the optional --emit-sizes-json report.
--tracks limits unpacking to the listed archive stems (e.g. `monaco,silverstone`); every other
archive is symlinked verbatim, which is how a partial staging passes stays partial.
--emit-sizes-json writes {relpath: staged_bytes}, relpath being USRDIR-relative for files under
USRDIR (the same key space as census/manifest_min.tsv and tools/make_manifest_web.py) and
disc-root-relative otherwise. staged_bytes is the decoded size for an unpacked archive and the
source size for a symlink, i.e. the size the staged tree holds at that path.
"""

import argparse
import json
import os
import struct
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
import unpack_wad  # noqa: E402  (read_wad is the authority on what is Wad-class; align64 is the layout rule)

STATE_NAME = ".unpack_state.json"
STATE_VERSION = 1
ROOT = TOOLS.parent
WAD_CLASS_VERSION = 1


def human(n: int) -> str:
    return f"{n / 1e6:.1f} MB" if n >= 1_000_000 else f"{n} B"


def table(rows) -> None:
    """Print (path, size, note) rows with the path and size columns aligned to their widest cell."""
    if not rows:
        return
    pw = max(len(p) for p, _, _ in rows)
    sw = max(len(s) for _, s, _ in rows)
    for path, size, note in rows:
        print(f"  {path:<{pw}}  {size:>{sw}}  {note}".rstrip())


def is_within(child: Path, parent: Path) -> bool:
    try:
        child.relative_to(parent)
        return True
    except ValueError:
        return False


def served_rel(rel: str) -> str:
    """Where a rewritten disc file is staged and served: an unpacked archive (USRDIR/offline.wad -> USRDIR/offline.u1.wad)
    or a decrypted executable (USRDIR/EBOOT.BIN -> USRDIR/EBOOT.elf, --dump-elf). The retail file
    stays at its own name. A page that loaded the retail manifest before a deploy, or a browser or edge cache entry of
    the retail URL (immutable for a day), keeps reading retail bytes at offsets meant for them, never the unpacked
    layout under the old name. make_manifest_web.py records this as the manifest's "alias" map."""
    stem, _, ext = rel.rpartition(".")
    return f"{stem}.elf" if ext == "BIN" else f"{stem}.u1.{ext}"


def staged_size(entries, blob_len: int, count: int) -> int:
    """Exact output size tools/unpack_wad.py produces: aligned payloads + the disc's trailing bytes."""
    cur = unpack_wad.align64(8 + 16 * count)
    for _, _, size, _ in sorted(entries, key=lambda e: e[1]):
        cur = unpack_wad.align64(cur + size)
    tail = blob_len - max((off + stored for _, off, _, stored in entries), default=0)
    return cur + tail


def wad_magic(path: Path) -> int:
    with open(path, "rb") as f:
        head = f.read(4)
    if len(head) < 4:
        raise ValueError(f"{path}: too short for a wad header ({len(head)} bytes)")
    return struct.unpack(">I", head)[0]


def classify(path: Path, rel: str):
    """Return ("wad", (version, count, entries, blob_len)) or ("verbatim", reason)."""
    if path.suffix.lower() != ".wad":
        return "verbatim", "not a .wad"
    magic = wad_magic(path)
    try:
        version, count, entries, blob_len = unpack_wad.read_wad(path)
    except ValueError:
        # No version-1 hash/offset/size/stored table: the guest's Wad::open cannot read it and neither can
        # unpack_wad, so it must pass through verbatim. The audio banks classify by where the disc puts them.
        if rel.startswith("USRDIR/audio/grainengine/"):
            label = "grainengine sound bank"
        elif rel.startswith(("USRDIR/audio/com/", "USRDIR/audio/com_ts/")):
            label = "commentary bank"
        else:
            label = "UNRECOGNIZED .wad header"
        return "verbatim", f"{label} 0x{magic:08x}"
    if version != WAD_CLASS_VERSION:
        raise ValueError(f"{path}: read_wad accepted version {version}, expected {WAD_CLASS_VERSION}")
    return "wad", (version, count, entries, blob_len)


def load_state(out: Path) -> dict:
    state_path = out / STATE_NAME
    if not state_path.is_file():
        return {}
    try:
        blob = json.loads(state_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        print(f"stage: ignoring unreadable {state_path} ({exc}); every archive will be re-unpacked", file=sys.stderr)
        return {}
    if blob.get("version") != STATE_VERSION or not isinstance(blob.get("entries"), dict):
        print(f"stage: {state_path} is version {blob.get('version')}, expected {STATE_VERSION}; rebuilding", file=sys.stderr)
        return {}
    return blob["entries"]


def save_state(out: Path, entries: dict) -> None:
    state_path = out / STATE_NAME
    tmp = state_path.with_name(STATE_NAME + ".tmp")
    tmp.write_text(json.dumps({"version": STATE_VERSION, "entries": entries}, sort_keys=True,
                              separators=(",", ":")) + "\n", encoding="utf-8")
    tmp.replace(state_path)


def link_into(src: Path, dst: Path) -> str:
    """Mirror src at dst as a symlink. Returns 'unchanged' when the right link is already there."""
    if dst.is_symlink():
        if Path(os.readlink(dst)) == src:
            return "unchanged"
        dst.unlink()
    elif dst.exists():
        if dst.is_dir():
            raise ValueError(f"{dst}: a directory is in the way of a symlink")
        dst.unlink()
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.symlink_to(src)
    return "linked"


def main(argv) -> int:
    ap = argparse.ArgumentParser(
        prog="stage_unpacked_disc.py",
        description="Mirror a PS3_GAME disc as symlinks and unpack Wad-class archives (S4 design C).",
    )
    ap.add_argument("disc", type=Path, help="source PS3_GAME directory (read only)")
    ap.add_argument("out", type=Path, help="staging directory to create")
    ap.add_argument("--dry-run", action="store_true", help="report the plan and write nothing")
    ap.add_argument("--tracks", default="", help="archive stems to unpack, e.g. monaco,silverstone")
    ap.add_argument("--verify", action="store_true", help="re-read each new archive and check every entry")
    ap.add_argument("--emit-sizes-json", type=Path, help="write {relpath: staged_bytes}")
    ap.add_argument("--dump-elf", type=Path, help="tools/dump_elf binary: also stage USRDIR/EBOOT.elf and ONLINE.elf, the "
                    "decrypted executables (the runtime takes an ELF in place of the SELF and checks its image hash); "
                    "8.3 + 10.2 MB of incompressible SELF become 2.4 + 3.0 MB of brotli chunks")
    args = ap.parse_args(argv)

    disc = args.disc.resolve()
    out = args.out.resolve()
    if not disc.is_dir():
        print(f"stage: {disc}: not a directory", file=sys.stderr)
        return 2
    if not (disc / "USRDIR").is_dir():
        print(f"stage: {disc}: no USRDIR, this is not a PS3_GAME directory", file=sys.stderr)
        return 2
    if out == disc or is_within(out, disc):
        print(f"stage: {out}: refusing to stage inside the source disc tree ({disc})", file=sys.stderr)
        return 2

    wanted = {t.strip().lower() for t in args.tracks.split(",") if t.strip()}
    wanted = {t[:-4] if t.endswith(".wad") else t for t in wanted}

    files = [p for p in sorted(disc.rglob("*")) if p.is_file() and not p.name.startswith(".")]
    if not files:
        print(f"stage: {disc}: no files found", file=sys.stderr)
        return 2

    wads, verbatim = [], []
    reasons = {}
    for path in files:
        rel = path.relative_to(disc)
        kind, info = classify(path, rel.as_posix())
        if kind == "wad":
            wads.append((rel, path, info))
        else:
            verbatim.append((rel, path))
            if path.suffix.lower() == ".wad":
                reasons[rel] = info

    if wanted:
        stems = {rel.stem.lower() for rel, _, _ in wads}
        unknown = sorted(wanted - stems)
        if unknown:
            print(f"stage: --tracks {','.join(unknown)} match no Wad-class archive; "
                  f"known: {', '.join(sorted(stems))}", file=sys.stderr)
            return 2
        selected = {rel for rel, _, _ in wads if rel.stem.lower() in wanted}
    else:
        selected = {rel for rel, _, _ in wads}

    banks = [rel for rel in reasons]
    kinds = {}
    for rel in banks:
        label = reasons[rel].split(" 0x")[0]
        kinds[label] = kinds.get(label, 0) + 1
    bank_note = ", ".join(f"{n} {label}s" for label, n in sorted(kinds.items())) or "none"
    print(f"disc: {disc}")
    print(f"out:  {out}" + ("  (dry run, nothing written)" if args.dry_run else ""))
    print(f"scan: {len(files)} files = {len(wads)} Wad-class + {len(verbatim)} verbatim "
          f"({len(banks)} non-Wad .wad: {bank_note}; {len(verbatim) - len(banks)} other files)")

    state = {} if args.dry_run else load_state(out)
    new_state = dict(state)
    unpack_totals = [0, 0]          # [source bytes, staged bytes]
    unpack_done = {"unpack": 0, "cached": 0, "skipped": 0}
    sizes = {}
    linked = 0

    if wads:
        pw = max(len(rel.as_posix()) for rel, _, _ in wads)
        print(f"Wad-class ({len(wads)}, {sum(i[3] for _, _, i in wads) / 1e6:.1f} MB on disc):")
        print(f"  {'path':<{pw}}  {'on disc':>10}  {'entries':>7}  {'staged':>10}  action")

        def wad_row(key: str, src: int, entries_n: int, staged_n: int, note: str) -> None:
            print(f"  {key:<{pw}}  {human(src):>10}  {entries_n:>7}  {human(staged_n):>10}  {note}")

    for rel, path, (version, count, entries, blob_len) in wads:
        staged = staged_size(entries, blob_len, count)
        key = rel.as_posix()
        sizes[key] = staged
        stat = path.stat()
        if rel not in selected:
            sizes[key] = stat.st_size
            unpack_done["skipped"] += 1
            wad_row(key, stat.st_size, count, staged, "symlink (outside --tracks)")
            if not args.dry_run and link_into(path, out / rel) == "linked":
                linked += 1
            continue
        entry = state.get(key) or {}
        cached = (
            entry.get("src_size") == stat.st_size
            and entry.get("src_mtime_ns") == stat.st_mtime_ns
            and (out / served_rel(key)).is_file()
            and (out / served_rel(key)).stat().st_size == staged
        )
        if not args.dry_run and link_into(path, out / rel) == "linked":   # the retail archive under its own name
            linked += 1
        if args.dry_run:
            wad_row(key, stat.st_size, count, staged, "unpack" + ("+verify" if args.verify else ""))
            unpack_totals[0] += stat.st_size
            unpack_totals[1] += staged
            unpack_done["unpack"] += 1
            continue
        if cached:
            unpack_done["cached"] += 1
            wad_row(key, stat.st_size, count, staged, "cached")
            continue

        dst = out / served_rel(key)
        dst.parent.mkdir(parents=True, exist_ok=True)
        rc = unpack_wad.main([str(path), str(dst)] + (["--verify"] if args.verify else []))
        if rc != 0:
            print(f"stage: unpack_wad failed on {key} (rc={rc})", file=sys.stderr)
            return 2
        got = dst.stat().st_size
        if got != staged:
            print(f"stage: {key}: unpacked {got} bytes, table says {staged}", file=sys.stderr)
            return 2
        new_state[key] = {"src_size": stat.st_size, "src_mtime_ns": stat.st_mtime_ns, "out_size": got}
        save_state(out, new_state)
        unpack_totals[0] += stat.st_size
        unpack_totals[1] += staged
        unpack_done["unpack"] += 1

    for rel, path in verbatim:
        key = rel.as_posix()
        sizes[key] = path.stat().st_size
        if args.dry_run:
            linked += 1
            continue
        if link_into(path, out / rel) == "linked":
            linked += 1
    if args.dump_elf and not args.dry_run:
        import subprocess
        for stem in ("EBOOT", "ONLINE"):
            key, src = f"USRDIR/{stem}.BIN", disc / "USRDIR" / f"{stem}.BIN"
            if not src.is_file():
                continue
            dst, st = out / served_rel(key), src.stat()
            entry = state.get(key) or {}
            if not (entry.get("src_size") == st.st_size and entry.get("src_mtime_ns") == st.st_mtime_ns and dst.is_file()
                    and dst.stat().st_size == entry.get("out_size")):
                tmp = dst.with_name(dst.name + ".tmp")
                r = subprocess.run([str(args.dump_elf), str(disc), stem, str(tmp)], capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"stage: dump_elf {stem}: {r.stderr.strip() or r.stdout.strip()}", file=sys.stderr)
                    return 2
                tmp.replace(dst)
                new_state[key] = {"src_size": st.st_size, "src_mtime_ns": st.st_mtime_ns, "out_size": dst.stat().st_size}
            sizes[key] = dst.stat().st_size
            print(f"executable: {key} {human(st.st_size)} -> {served_rel(key)} {human(sizes[key])} (decrypted)")

    if reasons:
        print(f"non-Wad-class .wad ({len(reasons)}, symlinked verbatim):")
        table([(rel.as_posix(), human(sizes[rel.as_posix()]), reasons[rel]) for rel in reasons])
    others = [rel for rel, _ in verbatim if rel not in reasons]
    if others:
        print(f"other files ({len(others)}, symlinked verbatim): "
              f"{human(sum(sizes[r.as_posix()] for r in others))}")

    if not args.dry_run:
        save_state(out, new_state)
        stale = sorted(k for k in set(state) - {rel.as_posix() for rel, _, _ in wads if rel in selected} if not k.endswith(".BIN"))
        if stale:
            print(f"stage: {len(stale)} archive(s) left in {STATE_NAME} but no longer staged: {', '.join(stale[:5])}")

    unpack_note = f"{unpack_done['unpack']} unpacked, {unpack_done['cached']} cached, {unpack_done['skipped']} symlinked"
    if args.dry_run:
        print(f"totals: would unpack {unpack_done['unpack']} archives "
              f"({human(unpack_totals[0])} -> {human(unpack_totals[1])}), "
              f"symlink {linked} files; nothing written")
    else:
        print(f"totals: {unpack_note}, {linked} symlink(s) created, {human(unpack_totals[1])} staged")

    if args.emit_sizes_json:
        report = {}
        for key, n in sizes.items():
            if key.startswith("USRDIR/"):
                report[key[len("USRDIR/"):]] = n
            else:
                report[key] = n
        target = args.emit_sizes_json
        tmp = target.with_name(target.name + ".tmp")
        tmp.parent.mkdir(parents=True, exist_ok=True)
        tmp.write_text(json.dumps(report, sort_keys=True, separators=(",", ":")) + "\n", encoding="utf-8")
        tmp.replace(target)
        print(f"sizes: {len(report)} paths -> {target}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, ValueError, struct.error) as exc:
        print(f"stage: {exc}", file=sys.stderr)
        sys.exit(2)
