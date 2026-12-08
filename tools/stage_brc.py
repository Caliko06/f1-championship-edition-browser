#!/usr/bin/env python3
"""Stage brotli grid chunks of the compressible disc files and list them in data_manifest.json ("brc").

    python3 tools/stage_brc.py [site dir]   (default build-wasm-web/site; disc = <site>/PS3_GAME)

Chunk i of <path> is <site>/brc/PS3_GAME/<path>.brc/<i>: brotli of exactly the reader grid chunk i (src/wasm/data_range.cpp
grid_end_of: [0, 1 MiB), [1, 4 MiB), then 4 MiB steps). The IO worker fetches it whole, the browser decodes it
(Content-Encoding: br, web/serve.py and deploy/worker.mjs), and it lands in OPFS as that grid chunk. A file is staged
when brotli -q 5 saves >= 15 % of it (census 2026-12-05: tracks/** 0.38-0.48, wads/audio/bik 0.88-0.99); its chunks are
brotli -q 11. Every chunk is decoded and compared with the disc bytes on every run, so the guest never sees other bytes.
Incremental: state.json remembers each file's -q 5 verdict; verified chunks are kept.
"""

import json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MIB = 1 << 20
GRID, FIRST = 4 * MIB, MIB
MIN_BYTES, MAX_RATIO, QUALITY = 64 * 1024, 0.85, "11"


def grid(size):
    """[(start, length)] of the reader grid over a file of `size` bytes."""
    out, pos = [], 0
    while pos < size:
        end = min(size, FIRST if pos < FIRST else (pos // GRID + 1) * GRID)
        out.append((pos, end - pos))
        pos = end
    return out


def brotli(data, q):
    return subprocess.run(["brotli", "-q", q, "-w", "22", "-c"], input=data, capture_output=True, check=True).stdout


def unbrotli(data):
    r = subprocess.run(["brotli", "-d", "-c"], input=data, capture_output=True)
    return r.stdout if r.returncode == 0 else None


def read_at(file, start, length):
    with open(file, "rb") as fp:
        fp.seek(start)
        return fp.read(length)


def main():
    site = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "build-wasm-web/site").resolve()
    disc, out = site / "PS3_GAME", site / "brc"
    manifest_path = site / "data_manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    state_path = out / "state.json"
    state = json.loads(state_path.read_text()) if state_path.exists() else {}
    out.mkdir(exist_ok=True)
    pool = ThreadPoolExecutor(os.cpu_count() or 8)

    def stamp(path):
        st = (disc / path).stat()
        return [st.st_size, st.st_mtime_ns]

    # 1. Verdict per file (-q 5 over its grid chunks), cached by size + mtime.
    todo = [p for p, size in manifest["files"].items()
            if size >= MIN_BYTES and state.get(p, {}).get("stamp") != stamp(p)]
    jobs = {p: [pool.submit(lambda p=p, s=s, n=n: len(brotli(read_at(disc / p, s, n), "5"))) for s, n in grid(manifest["files"][p])]
            for p in todo}
    for p, futs in jobs.items():
        state[p] = {"stamp": stamp(p), "ratio": round(sum(f.result() for f in futs) / manifest["files"][p], 4)}
    picked = sorted(p for p, size in manifest["files"].items()
                    if size >= MIN_BYTES and state.get(p, {}).get("ratio", 1) <= MAX_RATIO)

    # 2. Chunks: keep the ones that decode to the disc bytes, (re)compress the rest, verify those too.
    def chunk(p, i, s, n):
        dst = out / "PS3_GAME" / f"{p}.brc" / str(i)
        raw = read_at(disc / p, s, n)
        if len(raw) != n:
            raise SystemExit(f"stage_brc: short read {p} @{s}")
        if dst.exists() and unbrotli(dst.read_bytes()) == raw:
            return dst.stat().st_size, False
        enc = brotli(raw, QUALITY)
        if unbrotli(enc) != raw:
            raise SystemExit(f"stage_brc: {p} chunk {i} does not round-trip")
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst.with_name(dst.name + ".tmp")
        tmp.write_bytes(enc)
        tmp.replace(dst)
        return len(enc), True

    futs = [(p, pool.submit(chunk, p, i, s, n)) for p in picked for i, (s, n) in enumerate(grid(manifest["files"][p]))]
    wire, made = 0, 0
    for _, f in futs:
        size, new = f.result()
        wire += size
        made += new
    # Chunk dirs of files no longer picked (or past a shrunk file's last chunk) go away.
    keep = {(p, str(i)) for p in picked for i in range(len(grid(manifest["files"][p])))}
    for d in (out / "PS3_GAME").rglob("*.brc") if (out / "PS3_GAME").exists() else []:
        p = d.relative_to(out / "PS3_GAME").as_posix()[:-4]
        for c in d.iterdir():
            if (p, c.name) not in keep:
                c.unlink()
        if not any(d.iterdir()):
            d.rmdir()

    tmp_state = state_path.with_name(state_path.name + ".tmp")
    tmp_state.write_text(json.dumps(state, sort_keys=True, indent=0) + "\n", encoding="utf-8")
    tmp_state.replace(state_path)
    manifest["brc"] = picked
    tmp_manifest = manifest_path.with_name(manifest_path.name + ".tmp")
    tmp_manifest.write_text(json.dumps(manifest, sort_keys=True, separators=(",", ":")) + "\n", encoding="utf-8")
    tmp_manifest.replace(manifest_path)
    raw = sum(manifest["files"][p] for p in picked)
    print(f"stage_brc: {len(picked)} files, {len(futs)} chunks ({made} new), {raw / 1e6:.1f} MB -> {wire / 1e6:.1f} MB "
          f"({wire / max(raw, 1):.3f}), all decode to the disc bytes")


if __name__ == "__main__":
    main()
