#!/usr/bin/env python3
# Disassembles a front-end Lua script from offline.wad (Lua 5.1-work chunks: 5.0 function layout and
# opcodes plus FORPREP, little-endian, float numbers, debug info stripped). Prints to stdout; nothing is written.
#   python3 tools/luadis.py <offline.wad> <script path substring | 0x<hex offset>>
import re, struct, sys
OPS = ["MOVE", "LOADK", "LOADBOOL", "LOADNIL", "GETUPVAL", "GETGLOBAL", "GETTABLE", "SETGLOBAL", "SETUPVAL", "SETTABLE",
       "NEWTABLE", "SELF", "ADD", "SUB", "MUL", "DIV", "POW", "UNM", "NOT", "CONCAT", "JMP", "EQ", "LT", "LE", "TEST",
       "CALL", "TAILCALL", "RETURN", "FORLOOP", "FORPREP", "TFORLOOP", "TFORPREP", "SETLIST", "SETLISTO", "CLOSE", "CLOSURE"]
wad, want = sys.argv[1], sys.argv[2]
d = open(wad, "rb").read()
if want.lower().startswith("0x"):
    o = int(want, 16)
    if d[o:o + 5] != b"\x1bLua\x51": sys.exit(f"no Lua 5.1 chunk at {want}")
else:
    for m in re.finditer(rb"\x1bLua\x51", d):
        o = m.start(); n = struct.unpack("<I", d[o + 14:o + 18])[0]
        if want in d[o + 18:o + 17 + n].decode("latin1"): break
    else: sys.exit("not found: " + want)
p = o + 14
def u32():
    global p; p += 4; return struct.unpack("<I", d[p - 4:p])[0]
def s():
    global p; n = u32(); p += n; return d[p - n:p - 1].decode("latin1") if n else None
def fn(path):
    global p
    src = s(); line = u32(); p += 4                      # nups, numparams, is_vararg, maxstacksize
    nl = u32(); p += 4 * nl                              # line info (p += u32() would read p first)
    for _ in range(u32()): s(); p += 8                   # locals
    for _ in range(u32()): s()                           # upvalue names
    K = []
    for _ in range(u32()):
        t = d[p]; p += 1
        if t == 4: K.append(repr(s()))
        elif t == 3: K.append(struct.unpack("<f", d[p:p + 4])[0]); p += 4
        elif t == 0: K.append("nil")
        else: K.append(bool(d[p])); p += 1
    for i in range(u32()): fn(path + [i])
    code = [u32() for _ in range(u32())]
    print(f"\n== function {path} line {line}")
    rk = lambda x: f"K[{K[x - 250]}]" if x >= 250 else f"R{x}"
    for pc, ins in enumerate(code):
        op, a, b, c, bx = ins & 63, ins >> 24, (ins >> 15) & 511, (ins >> 6) & 511, (ins >> 6) & 0x3FFFF
        nm = OPS[op] if op < len(OPS) else f"OP{op}"
        if nm in ("LOADK", "GETGLOBAL", "SETGLOBAL"): arg = f"R{a} {K[bx]}"
        elif nm in ("JMP", "FORLOOP", "FORPREP", "TFORPREP"): arg = f"R{a} ->{pc + 1 + bx - 131071}"
        elif nm == "CLOSURE": arg = f"R{a} proto{bx}"
        elif nm in ("GETTABLE", "SELF"): arg = f"R{a} R{b} {rk(c)}"
        elif nm == "SETTABLE": arg = f"R{a} {rk(b)} {rk(c)}"
        elif nm in ("EQ", "LT", "LE", "ADD", "SUB", "MUL", "DIV", "POW"): arg = f"{a} {rk(b)} {rk(c)}"
        else: arg = f"{a} {b} {c}"
        print(f"  {pc:4} {nm:9} {arg}")
fn([])
