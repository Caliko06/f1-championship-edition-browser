#!/usr/bin/env python3
"""Write the browser's data_manifest.json from the unpacked PS3_GAME disc."""

import argparse, csv, json
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
DISC_CANDIDATES = (
    ROOT / "game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME",
    ROOT / "game/PS3_GAME",
)
DEFAULT_DISC = next((p for p in DISC_CANDIDATES if (p / "PARAM.SFO").is_file()), DISC_CANDIDATES[1])
CHILL_TRACKS = frozenset({"bahrain", "monaco", "silverstone", "monza", "suzuka", "brazil", "canada", "melbourne"})
CORE_WADS = frozenset({"offline.wad", "online.wad", "stream.wad", "update.wad"})


def disc_rows(disc):
    usr = disc / "USRDIR"
    return [{"path": f.relative_to(usr).as_posix(), "bytes": f.stat().st_size}
            for f in sorted(usr.rglob("*")) if f.is_file() and not f.name.startswith(".")]


def lean_rows(disc):
    # intro.bik (49,826,608 B, 31.06 s, 1280x720 29.97) stays: the guest Bink player decodes it at 30 fps and the attract
    # loop at Press Start plays it (docs/re/video.md). The 19 circuit intros (3,585 MB) stay out; an unserved .bik falls
    # back to singlmov.bik in runtime/fs.cpp.
    return [
        r for r in disc_rows(disc)
        if not r["path"].startswith("movies/ntsc/")
        and not (r["path"].startswith("movies/720p/") and r["path"].endswith("43.bik"))
        and not ((r["path"].startswith("audio/com/") or r["path"].startswith("audio/com_ts/")) and "gbr06." not in r["path"])
    ]


def chill_rows(disc):
    out = []
    for r in lean_rows(disc):
        p = r["path"]
        if p.startswith("tracks/"):
            tr = p.split("/", 2)[1]
            if tr != "crowds" and tr not in CHILL_TRACKS:
                continue
        elif "/" not in p and p.endswith(".wad") and p not in CORE_WADS and p[:-4] not in CHILL_TRACKS:
            continue
        out.append(r)
    return out


def build_index(manifest, disc):
    files = {"PARAM.SFO": (disc / "PARAM.SFO").stat().st_size}
    key = str(manifest)
    if key == "all": rows = disc_rows(disc)
    elif key == "lean": rows = lean_rows(disc)
    elif key == "chill": rows = chill_rows(disc)
    else:
        with manifest.open(encoding="utf-8", newline="") as src:
            rows = list(csv.DictReader(src, delimiter="\t"))

    for row in rows:
        raw = row["path"]
        path = PurePosixPath(raw)
        if not path.parts or path.is_absolute() or path.as_posix() != raw or ".." in path.parts or "\\" in raw:
            raise ValueError(f"invalid USRDIR path: {raw}")
        name, size = f"USRDIR/{raw}", int(row["bytes"])
        file = disc / name
        if name in files or not file.is_file() or file.stat().st_size != size:
            raise ValueError(f"duplicate or disc size mismatch: {name} ({size} bytes)")
        files[name] = size

    seen = {}
    for file in files:
        parts = PurePosixPath(file).parts
        for i in range(1, len(parts) + 1):
            node = "/".join(parts[:i])
            entry = (node, i == len(parts))
            if seen.setdefault(node.lower(), entry) != entry:
                raise ValueError(f"case or file/directory collision: {node}")
    return {"files": files}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--disc", type=Path, default=DEFAULT_DISC)
    p.add_argument("--manifest", type=Path, default=ROOT / "census/manifest_min.tsv")
    args = p.parse_args()
    try:
        index = build_index(args.manifest, args.disc)
        if args.output.is_file() and (args.output.parent / "brc").is_dir():
            prev = json.loads(args.output.read_text(encoding="utf-8"))
            if isinstance(prev.get("brc"), list):
                brc = [p for p in prev["brc"] if p in index["files"]]
                if brc:
                    index["brc"] = brc
        args.output.write_text(json.dumps(index, sort_keys=True, separators=(",", ":")) + "\n", encoding="utf-8")
    except (OSError, ValueError, KeyError) as error:
        p.exit(1, f"{p.prog}: {error}\n")


if __name__ == "__main__":
    main()
