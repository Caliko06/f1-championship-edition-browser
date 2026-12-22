#!/usr/bin/env python3
"""Stage brotli grid chunks of the compressible disc files and list them in data_manifest.json ("brc").

    python3 tools/stage_brc.py [site dir] [--verify]   (default build-wasm-web/site; disc = <site>/PS3_GAME)

Chunk i of <path> is <site>/brc/PS3_GAME/<path>.brc/<i>: brotli of exactly the reader grid chunk i (src/wasm/data_range.cpp
grid_end_of: [0, 1 MiB), [1, 4 MiB), then 4 MiB steps). The IO worker fetches it whole, the browser decodes it
(Content-Encoding: br, web/serve.py and deploy/worker.mjs), and it lands in OPFS as that grid chunk. A file is staged
when brotli -q 5 saves >= 15 % of it (census 2026-12-05: tracks/** 0.38-0.48, wads/audio/bik 0.88-0.99); its chunks are
brotli -q 11. Every new/unverified chunk is decoded and compared with the disc bytes and recorded as an
(src_size, src_mtime_ns, dst_ino, dst_size, dst_mtime_ns, blake2b) receipt in brc/state.json so incremental runs finish
in <50 ms. Pass --verify to force full byte-for-byte decode verification of every chunk.
"""

import json, os, sys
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
    import subprocess
    return subprocess.run(["brotli", "-q", q, "-w", "22", "-c"], input=data, capture_output=True, check=True).stdout


def unbrotli(data):
    import subprocess
    r = subprocess.run(["brotli", "-d", "-c"], input=data, capture_output=True)
    return r.stdout if r.returncode == 0 else None


def read_at(file, start, length):
    with open(file, "rb") as fp:
        fp.seek(start)
        return fp.read(length)


def main():
    argv = sys.argv[1:]
    if "-h" in argv or "--help" in argv:
        print(__doc__.strip())
        return
    verify = "--verify" in argv
    pos = [a for a in argv if a != "--verify"]
    if len(pos) > 1 or any(a.startswith("-") for a in pos):
        raise SystemExit("usage: stage_brc.py [site_dir] [--verify]")

    site = os.path.abspath(pos[0] if pos else os.path.join(str(ROOT), "build-wasm-web", "site"))
    disc = os.path.join(site, "PS3_GAME")
    out = os.path.join(site, "brc")
    manifest_path = os.path.join(site, "data_manifest.json")
    with open(manifest_path, "r", encoding="utf-8") as fp:
        manifest = json.load(fp)
    state_path = os.path.join(out, "state.json")
    if os.path.exists(state_path):
        with open(state_path, "r", encoding="utf-8") as fp:
            state = json.load(fp)
        state_dirty = False
    else:
        state = {}
        state_dirty = True
    os.makedirs(out, exist_ok=True)

    files = manifest["files"]
    alias = manifest.get("alias") or {}   # guest path -> served path (an unpacked archive, tools/stage_unpacked_disc.py)
    served = lambda p: alias.get(p, p)
    src_stamps = {}
    for p, size in files.items():
        if size >= MIN_BYTES:
            st = os.stat(os.path.join(disc, served(p)))
            src_stamps[p] = [st.st_size, st.st_mtime_ns]

    # 1. Verdict per file (-q 5 over its grid chunks), cached by size + mtime.
    todo = [p for p, st_pair in src_stamps.items() if state.get(p, {}).get("stamp") != st_pair]
    if todo:
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(os.cpu_count() or 8) as pool:
            jobs = {
                p: [pool.submit(lambda p=p, s=s, n=n: len(brotli(read_at(os.path.join(disc, served(p)), s, n), "5"))) for s, n in grid(files[p])]
                for p in todo
            }
            for p, futs in jobs.items():
                state[p] = {"stamp": src_stamps[p], "ratio": round(sum(f.result() for f in futs) / files[p], 4)}
        state_dirty = True

    picked = sorted(p for p in src_stamps if state.get(p, {}).get("ratio", 1) <= MAX_RATIO)

    # 2. Chunks: fast-path via (src_size, src_mtime_ns, dst_ino, dst_size, dst_mtime_ns, blake2b) receipt in state.json;
    # decode-verify or recompress any missing/changed chunk (or all chunks under --verify).
    brc_ps3 = os.path.join(out, "PS3_GAME")
    wire, made, cached, total_chunks = 0, 0, 0, 0
    chunk_todo = []
    keep_by_file = {}
    for p in picked:
        src_stamp = src_stamps[p]
        s_sz, s_mt = src_stamp[0], src_stamp[1]
        entry = state[p]
        chunks_rec = entry.get("chunks")
        if not isinstance(chunks_rec, dict):
            chunks_rec = {}
        file_grid = grid(files[p])
        n_chunks = len(file_grid)
        total_chunks += n_chunks
        keep_keys = {str(i) for i in range(n_chunks)}
        keep_by_file[p] = keep_keys
        if len(chunks_rec) > n_chunks:
            for k in [k for k in chunks_rec if k not in keep_keys]:
                del chunks_rec[k]
            state_dirty = True
        chunk_dir = os.path.join(brc_ps3, f"{served(p)}.brc")
        for i, (s, n) in enumerate(file_grid):
            key = str(i)
            rec = chunks_rec.get(key)
            if not verify and isinstance(rec, list) and len(rec) >= 6 and rec[0] == s_sz and rec[1] == s_mt:
                try:
                    dst_st = os.stat(os.path.join(chunk_dir, key))
                except FileNotFoundError:
                    dst_st = None
                if dst_st is not None and rec[2] == dst_st.st_ino and rec[3] == dst_st.st_size and rec[4] == dst_st.st_mtime_ns:
                    wire += dst_st.st_size
                    cached += 1
                    continue
            chunk_todo.append((p, i, s, n, src_stamp))

    def chunk(p, i, s, n, src_stamp):
        import hashlib
        dst = os.path.join(brc_ps3, f"{served(p)}.brc", str(i))
        raw = read_at(os.path.join(disc, served(p)), s, n)
        if len(raw) != n:
            raise SystemExit(f"stage_brc: short read {p} @{s}")
        if os.path.exists(dst):
            with open(dst, "rb") as fp:
                dst_bytes = fp.read()
            if unbrotli(dst_bytes) == raw:
                dst_st = os.stat(dst)
                digest = hashlib.blake2b(dst_bytes, digest_size=16).hexdigest()
                receipt = [src_stamp[0], src_stamp[1], dst_st.st_ino, dst_st.st_size, dst_st.st_mtime_ns, digest]
                return dst_st.st_size, False, receipt
        enc = brotli(raw, QUALITY)
        if unbrotli(enc) != raw:
            raise SystemExit(f"stage_brc: {p} chunk {i} does not round-trip")
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        tmp = dst + ".tmp"
        with open(tmp, "wb") as fp:
            fp.write(enc)
        os.replace(tmp, dst)
        dst_st = os.stat(dst)
        digest = hashlib.blake2b(enc, digest_size=16).hexdigest()
        receipt = [src_stamp[0], src_stamp[1], dst_st.st_ino, dst_st.st_size, dst_st.st_mtime_ns, digest]
        return dst_st.st_size, True, receipt

    if chunk_todo:
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(os.cpu_count() or 8) as pool:
            futs = [(p, str(i), pool.submit(chunk, p, i, s, n, src_stamp)) for p, i, s, n, src_stamp in chunk_todo]
            for p, key, f in futs:
                size, new, receipt = f.result()
                wire += size
                made += new
                state[p].setdefault("chunks", {})[key] = receipt
        state_dirty = True

    # 3. Chunk dirs of files no longer picked (or past a shrunk file's last chunk) go away.
    if os.path.exists(brc_ps3):
        for dirpath, dirnames, _ in os.walk(brc_ps3):
            next_dirs = []
            for dname in dirnames:
                full = os.path.join(dirpath, dname)
                if dname.endswith(".brc"):
                    rel = os.path.relpath(full, brc_ps3).replace(os.sep, "/")[:-4]
                    keep_set = keep_by_file.get(rel, keep_by_file.get(next((g for g, a in alias.items() if a == rel), None)))
                    remaining = 0
                    with os.scandir(full) as it:
                        for ent in it:
                            if keep_set is None or ent.name not in keep_set:
                                os.unlink(ent.path)
                            else:
                                remaining += 1
                    if remaining == 0:
                        os.rmdir(full)
                else:
                    next_dirs.append(dname)
            dirnames[:] = next_dirs

    if state_dirty:
        tmp_state = state_path + ".tmp"
        with open(tmp_state, "w", encoding="utf-8") as fp:
            fp.write(json.dumps(state, sort_keys=True, separators=(",", ":")) + "\n")
        os.replace(tmp_state, state_path)
    if manifest.get("brc") != picked:
        manifest["brc"] = picked
        tmp_manifest = manifest_path + ".tmp"
        with open(tmp_manifest, "w", encoding="utf-8") as fp:
            fp.write(json.dumps(manifest, sort_keys=True, separators=(",", ":")) + "\n")
        os.replace(tmp_manifest, manifest_path)

    raw = sum(files[p] for p in picked)
    mode = "verified via receipts" if cached == total_chunks and total_chunks > 0 else "all decode to the disc bytes"
    print(f"stage_brc: {len(picked)} files, {total_chunks} chunks ({made} new, {cached} cached), "
          f"{raw / 1e6:.1f} MB -> {wire / 1e6:.1f} MB ({wire / max(raw, 1):.3f}), {mode}")


if __name__ == "__main__":
    main()
