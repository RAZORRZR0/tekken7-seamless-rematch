# Shortest unique byte signature for addresses in TekkenGame-Win64-Shipping.exe .text.
# Wildcards rel32 branch targets and RIP-relative displacements, so signatures survive relinking.
# Requires: pip install capstone numpy
# usage: python siggen.py <exe> name=VA [name=VA ...]
#   VA = code address (pattern covers it; prints the offset of VA inside the pattern)
#   name=@VA = a global: anchored on the first instruction that references it RIP-relatively
import re, struct, sys, capstone
from capstone import x86

pe = open(sys.argv[1], "rb").read()
lfanew = struct.unpack_from("<I", pe, 0x3C)[0]
nsec = struct.unpack_from("<H", pe, lfanew + 6)[0]
opt = struct.unpack_from("<H", pe, lfanew + 20)[0]
BASE = struct.unpack_from("<Q", pe, lfanew + 24 + 24)[0]
for i in range(nsec):
    s = lfanew + 24 + opt + 40 * i
    if pe[s:s + 8].rstrip(b"\0") == b".text":
        vsize, rva, rsize, raw = struct.unpack_from("<IIII", pe, s + 8)
text = pe[raw:raw + min(vsize, rsize)]
TVA = BASE + rva
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); md.detail = True

def insn_at(va):
    o = va - TVA
    return next(md.disasm(text[o:o + 16], va), None)

def masked(i):  # (bytes, mask) with relocatable operands wildcarded
    b, m = bytearray(i.bytes), ["x"] * i.size
    wild = []
    if i.disp_offset and any(op.type == x86.X86_OP_MEM and op.mem.base == x86.X86_REG_RIP for op in i.operands):
        wild.append((i.disp_offset, i.disp_size))
    if i.imm_offset and i.group(capstone.CS_GRP_JUMP) | i.group(capstone.CS_GRP_CALL) and i.size >= 5:
        wild.append((i.imm_offset, i.imm_size))
    for o, n in wild:
        for k in range(o, o + n): m[k] = "?"
    return bytes(b), m

def count(b, m):
    rx = b"".join(b"." if c == "?" else re.escape(bytes([x])) for x, c in zip(b, m))
    return sum(1 for _ in zip(range(2), re.finditer(rx, text, re.DOTALL)))

def sig_from(start, need_end, maxlen=64):
    b, m, va = b"", [], start
    while len(b) < maxlen:
        i = insn_at(va)
        if not i: return None
        ib, im = masked(i); b += ib; m += im; va += i.size
        if va >= need_end and m.count("x") >= 8 and count(b, m) == 1: return b, m
    return None

def boundaries_before(va, back=48):  # earlier starts whose disassembly lands exactly on va
    for k in range(1, back):
        s, ok = va - k, False
        for i in md.disasm(text[s - TVA:va - TVA + 1], s):
            if i.address == va: ok = True; break
            if i.address > va: break
        if ok: yield s

def find_refs(g):  # every instruction referencing global g RIP-relatively (no immediate after disp)
    import numpy as np
    a = np.frombuffer(text, dtype=np.uint8)
    d = (a[:-3].astype(np.int64) | a[1:-2].astype(np.int64) << 8 | a[2:-1].astype(np.int64) << 16 | a[3:].astype(np.int64) << 24)
    d = np.where(d >= 1 << 31, d - (1 << 32), d)
    for p in np.nonzero(TVA + np.arange(len(d)) + 4 + d == g)[0]:
        for st in range(p - 4, p):
            j = insn_at(TVA + st)
            if j and j.disp_offset == p - st and j.size == p - st + 4: yield j.address; break

def fmt(b, m): return " ".join("?" if c == "?" else f"{x:02X}" for x, c in zip(b, m))

for arg in sys.argv[2:]:
    name, v = arg.split("=")
    glob = v.startswith("@")
    va = int(v.lstrip("@"), 16)
    r = None
    for anchor in (find_refs(va) if glob else [va]):
        r, start = sig_from(anchor, anchor + 1), anchor
        if not r:
            for s in boundaries_before(anchor):
                r = sig_from(s, anchor + 1, 96)
                if r: start = s; break
        if r: break
    if not r: print(f"{name}: no unique signature"); continue
    b, m = r
    extra = ""
    if glob:
        i = insn_at(anchor)
        extra = f"  global: disp at +{anchor - start + i.disp_offset}, insn end +{anchor - start + i.size}"
    print(f'{name}: "{fmt(b, m)}"  target at +{anchor - start}{extra}')
