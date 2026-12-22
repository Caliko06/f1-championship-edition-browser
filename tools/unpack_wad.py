#!/usr/bin/env python3
"""Rewrite an F1CE .wad with every LZSS entry stored decoded (S4 design C staging).

    python3 tools/unpack_wad.py <in.wad> <out.wad> [--verify]

The guest's Wad::open (EBOOT 0x4A5D0) only enters the LZSS decompressor (0x41208) when an entry's
`stored` differs from its `size`; when they are equal it memcpys `size` bytes straight out of the
file. So replacing every compressed payload with its decoded bytes removes the second compression
layer, and the file brotli-compresses ~2x better (monaco 0.943 -> 0.611), which the existing grid
(web/serve.py, data_range.cpp) and tools/stage_brc.py already exploit with no runtime change.

Format (src/tools/wad.py, ctor 0x4A8E4, open 0x4A4B8), big endian:
    header  u32 version (1), u32 count
    entries count x { u32 hash, u32 offset, u32 size, u32 stored }
    data    entry i at `offset`, `stored` bytes; stored == size means raw, else LZSS (below)
This tool keeps the header, the entry order and the disc's packing rule (the first payload at
align64(8 + 16 * count), every payload at a 64-byte boundary, gaps a 0..63-byte pad) and the bytes
that follow the last payload (the disc carries a 7..63-byte build stamp there), so the only thing
that changes is `offset`, `size` and `stored` per entry and the payload bytes themselves.
`size` is unchanged, so the guest's read sizes, hashes and entry order are identical.

LZSS (src/runtime/hle_lzss.cpp, 0x41208): flat MSB-first bitstream, one flag bit per token
(1 = 8-bit literal, 0 = 13-bit absolute window position + 4-bit length), copies length + 3 bytes
out of an 8 KiB ring written from position 1 and zero-filled at entry start. A window position wp
names the output index whose byte landed in ring slot (1 + i) & 0x1FFF, so a copy is a plain
back-reference into the output and may overlap (byte-by-byte reads repeat with period n - i).
Decoded here at ~14 MB/s of output in pure Python; bit-identical to src/tools/wad.py lzss_decode.

--verify re-reads <out.wad> and compares each entry's SHA-256 and CRC-32 against the decoded bytes
of the matching entry in <in.wad> (hashed as they are produced, so the input is decoded once).
"""

import hashlib
import os
import struct
import sys
import time
import zlib
from pathlib import Path

ALIGN = 64
MASK = [(1 << i) - 1 for i in range(65)]


def lzss_decode(src: bytes, size: int) -> bytes:
    data = bytes(src) + bytes(8)          # padding: the last fetch may over-read by 2 bytes
    last = len(src)
    out = bytearray()
    append = out.append
    ip = 0
    buf = 0
    nb = 0
    n = 0
    used = 0
    mask = MASK
    while n < size:
        if nb < 18:
            chunk = (data[ip] << 16) | (data[ip + 1] << 8) | data[ip + 2]
            ip += 3
            buf = (buf << 24) | chunk
            nb += 24
        if buf >> (nb - 1) & 1:                       # literal
            nb -= 1
            append(buf >> (nb - 8) & 0xFF)
            nb -= 8
            n += 1
            used += 9
        else:                                          # back-reference
            wp = buf >> (nb - 14) & 0x1FFF
            ln = (buf >> (nb - 18) & 0xF) + 3
            nb -= 18
            used += 18
            i = n - 1 - ((n - wp) & 0x1FFF)            # output index held in ring slot wp
            if i >= 0:
                end = i + ln
                if end <= n:
                    out += out[i:end]
                else:                                  # overlap: the copy repeats with period n - i
                    pat = out[i:n]
                    out += (pat * (ln // len(pat) + 1))[:ln]
            elif -i >= ln:                             # ring slots never written yet read as zero
                out += bytes(ln)
            else:
                out += bytes(-i) + out[:ln + i]
            n += ln
        buf &= mask[nb]
    if used > 8 * last:
        raise ValueError(f"truncated LZSS stream: {size} bytes need {used // 8 + 1} input bytes, {last} available")
    del out[size:]
    return bytes(out)


def align64(v: int) -> int:
    return (v + ALIGN - 1) // ALIGN * ALIGN


def read_wad(path: Path):
    blob_len = path.stat().st_size
    with open(path, "rb") as f:
        head = f.read(8)
        if len(head) < 8:
            raise ValueError(f"{path}: too short for a wad header ({len(head)} bytes)")
        version, count = struct.unpack(">II", head)
        if version != 1:
            raise ValueError(f"{path}: version 0x{version:08x}, not a Wad-class archive (only version 1 has the "
                             f"hash/offset/size/stored table); audio grainengine .wad files are sound banks")
        table = f.read(16 * count)
    if len(table) != 16 * count:
        raise ValueError(f"{path}: truncated directory ({len(table)} of {16 * count} bytes)")
    entries = [struct.unpack_from(">IIII", table, 16 * i) for i in range(count)]
    header_end = 8 + 16 * count
    for h, off, size, stored in entries:
        if off < header_end:
            raise ValueError(f"{path}: entry {h:08x} offset {off} inside the {header_end}-byte header")
        if off + stored > blob_len:
            raise ValueError(f"{path}: entry {h:08x} runs to {off + stored}, past the file's {blob_len} bytes")
        if stored == 0 and size != 0:
            raise ValueError(f"{path}: entry {h:08x} has size {size} but no payload")
    return version, count, entries, blob_len


def main(argv) -> int:
    flags = [a for a in argv if a.startswith("--")]
    args = [a for a in argv if not a.startswith("--")]
    if len(args) != 2 or any(f != "--verify" for f in flags):
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        print("usage: python3 tools/unpack_wad.py <in.wad> <out.wad> [--verify]", file=sys.stderr)
        return 1
    verify = "--verify" in flags
    src, dst = Path(args[0]), Path(args[1])
    started = time.time()

    version, count, entries, blob_len = read_wad(src)

    # Layout: payloads in disc order, each 64-byte aligned, after the header padded the same way.
    order = sorted(range(count), key=lambda i: entries[i][1])
    new_off = [0] * count
    cur = align64(8 + 16 * count)
    for i in order:
        new_off[i] = cur
        cur = align64(cur + entries[i][2])
    tail_at = cur          # whatever follows the last payload on the disc (a build stamp) is kept verbatim

    # Table: same order, rewritten offsets, size == stored (this is what makes 0x4A5D0 memcpy).
    table = bytearray()
    for i, (h, _, size, _) in enumerate(entries):
        table += struct.pack(">IIII", h, new_off[i], size, size)
    header = struct.pack(">II", version, count) + bytes(table)
    header += bytes(align64(len(header)) - len(header))

    hashes = []
    compressed = 0
    tmp = dst.with_name(dst.name + ".tmp")
    tail = b""
    with open(src, "rb") as fi, open(tmp, "wb") as fo:
        if entries:
            fi.seek(max(off + stored for _, off, _, stored in entries))
            tail = fi.read()
        fo.write(header)
        for i in order:
            _, off, size, stored = entries[i]
            fi.seek(off)
            payload = fi.read(stored)
            if stored != size:
                payload = lzss_decode(payload, size)
                compressed += 1
            if len(payload) != size:
                raise ValueError(f"{src}: entry {entries[i][0]:08x} decoded {len(payload)} of {size} bytes")
            hashes.append((hashlib.sha256(payload).digest(), zlib.crc32(payload)))
            fo.write(payload)
            fo.write(bytes(align64(len(payload)) - len(payload)))
        assert fo.tell() == tail_at
        fo.write(tail)
        fo.truncate()
    tmp.replace(dst)
    elapsed = time.time() - started

    line = (f"unpack_wad: {count} entries ({compressed} lzss, {count - compressed} raw) "
            f"{blob_len / 1e6:.2f} MB -> {dst.stat().st_size / 1e6:.2f} MB "
            + (f"x{dst.stat().st_size / blob_len:.3f} " if blob_len >= 1024 else "")
            + f"{elapsed:.1f}s")

    if verify:
        checked = 0
        out_len = dst.stat().st_size
        with open(dst, "rb") as fo:
            got_v, got_n = struct.unpack(">II", fo.read(8))
            if (got_v, got_n) != (version, count):
                raise SystemExit(f"unpack_wad: verify failed: header {got_v},{got_n} != {version},{count}")
            got = [struct.unpack(">IIII", fo.read(16)) for _ in range(count)]
            for i, (h, off, size, stored) in enumerate(got):
                if h != entries[i][0] or stored != size:
                    raise SystemExit(f"unpack_wad: verify failed: entry {i} hash/stored = {h:08x}/{stored}")
                if off + size > out_len or off % ALIGN:
                    raise SystemExit(f"unpack_wad: verify failed: entry {i} offset {off} outside/misaligned")
                fo.seek(off)
                back = fo.read(size)
                want_sha, want_crc = hashes[i]
                if len(back) != size or hashlib.sha256(back).digest() != want_sha or zlib.crc32(back) != want_crc:
                    raise SystemExit(f"unpack_wad: verify failed: entry {i} ({h:08x}) does not match the decoded input")
                checked += 1
        line += f", verified {checked}/{count} sha256+crc32"
    print(line)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except ValueError as exc:
        print(f"unpack_wad: {exc}", file=sys.stderr)
        sys.exit(2)
