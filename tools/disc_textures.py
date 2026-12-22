#!/usr/bin/env python3
"""Decode the disc's named textures (GTF in the .wad archives) to PNG for UI/art work, in seconds.

    python3 tools/disc_textures.py [--wad offline] [--match REGEX] [--out qa-out/textures] [--sheet]

The game's Lua asks for "Frontend/Textures/X.pct"; the archive holds the same name as .gtf (hash in
up/tools/wad_names.txt), so every texture the frontend can draw with texture()/sprite() is listed here by the path
the Lua uses (minus the extension). PNGs are written upright; in Lua sprite:sts the picture's bottom is t=0.
Writes <out>/<wad>/<path>.png, <out>/<wad>/index.tsv (path w h fmt mips), and with --sheet an index.html contact
sheet (open it, or shoot it: node tools/shot.mjs file://<abs>/index.html sheet.png 2). Output is disc content:
keep it under qa-out/ (git-ignored), never commit it. Formats: DXT1/3/5 and ARGB8 (swizzled or linear).
"""
import argparse
import html
import re
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "src" / "tools"))
from unpack_wad import lzss_decode, read_wad  # noqa: E402
import wad as W  # noqa: E402


def write_png(path: Path, rgba: np.ndarray) -> None:
    rgba = np.ascontiguousarray(rgba[::-1])   # GTF rows run bottom to top
    h, w, _ = rgba.shape
    raw = b"".join(b"\0" + rgba[y].tobytes() for y in range(h))

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def dxt(data: bytes, w: int, h: int, kind: int) -> np.ndarray:
    bw, bh = (w + 3) // 4, (h + 3) // 4
    bs = 8 if kind == 1 else 16
    a = np.frombuffer(data[:bw * bh * bs], dtype=np.uint8).reshape(bh * bw, bs)
    n = len(a)
    cb = a[:, bs - 8:]
    c0 = cb[:, 0].astype(np.uint16) | (cb[:, 1].astype(np.uint16) << 8)
    c1 = cb[:, 2].astype(np.uint16) | (cb[:, 3].astype(np.uint16) << 8)

    def rgb(c):
        return np.stack([((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31], 1).astype(np.int32)
    p0, p1 = rgb(c0), rgb(c1)
    pal = np.zeros((n, 4, 4), np.int32)
    pal[:, :, 3] = 255
    pal[:, 0, :3], pal[:, 1, :3] = p0, p1
    four = (c0 > c1) | (kind != 1)
    pal[:, 2, :3] = np.where(four[:, None], (2 * p0 + p1) // 3, (p0 + p1) // 2)
    pal[:, 3, :3] = np.where(four[:, None], (p0 + 2 * p1) // 3, 0)
    if kind == 1:
        pal[~four, 3, 3] = 0
    bits = (cb[:, 4].astype(np.uint32) | (cb[:, 5].astype(np.uint32) << 8) | (cb[:, 6].astype(np.uint32) << 16)
            | (cb[:, 7].astype(np.uint32) << 24))
    idx = (bits[:, None] >> (2 * np.arange(16))[None, :]) & 3
    px = pal[np.arange(n)[:, None], idx]
    if kind == 3:
        v = a[:, :8].copy().view("<u8")[:, 0]
        px[:, :, 3] = ((v[:, None] >> (4 * np.arange(16, dtype=np.uint64))[None, :]) & 15).astype(np.int32) * 17
    if kind == 5:
        e0, e1 = a[:, 0].astype(np.int32), a[:, 1].astype(np.int32)
        v = np.zeros(n, np.uint64)
        for i in range(6):
            v |= a[:, 2 + i].astype(np.uint64) << np.uint64(8 * i)
        ai = ((v[:, None] >> (3 * np.arange(16, dtype=np.uint64))[None, :]) & 7).astype(np.int32)
        tab = np.zeros((n, 8), np.int32)
        tab[:, 0], tab[:, 1] = e0, e1
        gt = e0 > e1
        for i in range(1, 7):
            tab[:, i + 1] = np.where(gt, ((7 - i) * e0 + i * e1) // 7, 0)
        for i in range(1, 5):
            tab[:, i + 1] = np.where(gt, ((7 - i) * e0 + i * e1) // 7, ((5 - i) * e0 + i * e1) // 5)
        tab[:, 6] = np.where(gt, tab[:, 6], 0)
        tab[:, 7] = np.where(gt, tab[:, 7], 255)
        px[:, :, 3] = tab[np.arange(n)[:, None], ai]
    img = px.reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)
    return img[:h, :w].astype(np.uint8)


def morton(w: int, h: int) -> np.ndarray:
    xs = np.arange(w)[None, :].repeat(h, 0)
    ys = np.arange(h)[:, None].repeat(w, 1)
    idx = np.zeros((h, w), np.int64)
    bx, by, o = w.bit_length() - 1, h.bit_length() - 1, 0
    for i in range(max(bx, by)):
        if i < bx:
            idx |= ((xs >> i) & 1) << o
            o += 1
        if i < by:
            idx |= ((ys >> i) & 1) << o
            o += 1
    return idx


def decode_gtf(d: bytes):
    """GTF -> (rgba HxWx4 as stored, w, h, fmt, mips), or None for formats this tool does not decode."""
    if len(d) < 36 or struct.unpack(">I", d[:4])[0] != 0x90701:
        return None
    off, size = struct.unpack(">II", d[16:24])
    fmt, mips = d[24], d[25]
    w, h = struct.unpack(">HH", d[32:36])
    data, base = d[off:off + size], fmt & 0x9F
    if base in (0x86, 0x87, 0x88):
        return dxt(data, w, h, {0x86: 1, 0x87: 3, 0x88: 5}[base]), w, h, fmt, mips
    if base == 0x85:
        a = np.frombuffer(data[:w * h * 4], dtype=np.uint8).reshape(-1, 4)
        pix = a.reshape(h, w, 4) if fmt & 0x20 else a[morton(w, h)]
        return np.stack([pix[..., 1], pix[..., 2], pix[..., 3], pix[..., 0]], -1), w, h, fmt, mips   # ARGB big-endian
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--wad", default="offline", help="archive name in PS3_GAME/USRDIR (offline, online, a track...)")
    ap.add_argument("--match", default=r"^(frontend/textures|hud/textures|tvoverlays)/",
                    help="regex on the lower-cased texture path (default: everything the menus and HUD draw)")
    ap.add_argument("--out", default="qa-out/textures")
    ap.add_argument("--disc", help="USRDIR (default: game/*/PS3_GAME/USRDIR)")
    ap.add_argument("--sheet", action="store_true", help="also write index.html, a labelled contact sheet")
    a = ap.parse_args()
    usr = Path(a.disc) if a.disc else next(iter(sorted((ROOT / "game").glob("*/PS3_GAME/USRDIR"))), None)
    src = usr / f"{a.wad}.wad" if usr else None
    if not src or not src.is_file():
        print(f"no {a.wad}.wad under {usr or ROOT / 'game'} (stage the disc first: make bootstrap / docs/SELF_HOSTING.md)",
              file=sys.stderr)
        return 2
    names = W.load_names(str(ROOT / "up" / "tools" / "wad_names.txt"))
    want = re.compile(a.match, re.I)
    out = ROOT / a.out / a.wad
    _, _, entries, _ = read_wad(src)
    rows, skipped = [], []
    with open(src, "rb") as f:
        for h, off, size, stored in entries:
            nm = names.get(h)
            if not nm or not nm.lower().endswith(".gtf") or not want.search(nm.lower()):
                continue
            f.seek(off)
            d = f.read(stored)
            if stored != size:
                d = lzss_decode(d, size)
            r = decode_gtf(d)
            if r is None:
                skipped.append(nm)
                continue
            img, w, hh, fmt, mips = r
            p = out / (nm[:-4] + ".png")
            p.parent.mkdir(parents=True, exist_ok=True)
            write_png(p, img)
            rows.append((nm[:-4], w, hh, hex(fmt), mips))
    rows.sort()
    out.mkdir(parents=True, exist_ok=True)
    (out / "index.tsv").write_text("path\tw\th\tfmt\tmips\n" + "".join("\t".join(map(str, r)) + "\n" for r in rows))
    if a.sheet:
        cells = "".join(
            f'<figure><div><img src="{html.escape(r[0])}.png"></div><figcaption>{html.escape(r[0])} {r[1]}x{r[2]}</figcaption></figure>'
            for r in rows)
        (out / "index.html").write_text(
            "<!doctype html><meta charset=utf-8><title>disc textures</title><style>body{margin:0;background:#222;"
            "font:10px ui-monospace,monospace;color:#ddd;display:flex;flex-wrap:wrap;gap:8px;padding:8px}figure{margin:0;"
            "width:156px}figure div{height:96px;background:#6a6f7a;display:flex;align-items:center;justify-content:center}"
            "img{max-width:100%;max-height:100%}figcaption{word-break:break-all;line-height:11px;margin-top:2px}</style>"
            + cells)
    print(f"{len(rows)} textures -> {out.relative_to(ROOT)} (index.tsv{', index.html' if a.sheet else ''})"
          + (f"; {len(skipped)} in formats not decoded: {', '.join(skipped[:4])}{'...' if len(skipped) > 4 else ''}" if skipped else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
