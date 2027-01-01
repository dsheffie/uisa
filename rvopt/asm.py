#!/usr/bin/env python3
"""rvopt's assembly to an image for ooo_core -f:  asm.py in.s out.hex"""
import os, re, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import uisa
BASE = 0x1000
INV = {"b.eq": "b.ne", "b.ne": "b.eq", "b.lt": "b.ge", "b.ge": "b.lt", "b.ltu": "b.geu", "b.geu": "b.ltu"}
text, ptr, sps, data, daddr, entry = [], [], [], [], None, None
for l in open(sys.argv[1]):
    l = l.strip()
    if l.startswith(".ptr"): _, a, t = l.split(); ptr.append((int(a, 16), t))
    elif l.startswith((".sp", ".fn", ".cp")): sps.append(l.split())
    elif l.startswith(".entry"): entry = l.split()[1]
    elif l.startswith(".data"): daddr = int(l.split()[1], 16)
    elif daddr is not None: data.append(l)
    elif l.endswith(":"): text.append((None, l[:-1]))
    elif l.startswith("la "):
        d, t = l[3:].split(", "); text += [("lui", d, t), ("addi", d, t)]
    else: text.append(l)
spec = uisa.load()
beq = spec.by_mnemonic["b.eq"]
REACH = spec.imm_info(beq)[1] << (beq.fmt.fields["imm"].width - 1)
n = 0
while True:
    L, pc = {}, BASE
    for t in text:
        if isinstance(t, tuple) and t[0] is None: L[t[1]] = pc
        else: pc += 4
    out, pc, far = [], BASE, False
    for t in text:
        if isinstance(t, tuple) and t[0] is None: out.append(t); continue
        if isinstance(t, str) and t.split()[0] in INV and abs(L[t.split(", ")[2]] - pc) > REACH - 64:
            op, rest = t.split(None, 1); a, b, g = rest.split(", "); n += 1; far = True
            out += ["%s %s, %s, skip%d" % (INV[op], a, b, n), "jal x0, " + g, (None, "skip%d" % n)]
        else: out.append(t)
        pc += 4
    text = out
    if not far: break
assert pc <= daddr, "code runs into the data"
rel, words, lst, pc = {k: v - BASE for k, v in L.items()}, [], [], BASE
for t in text:
    if isinstance(t, tuple) and t[0] is None: lst.append(t[1] + ":"); continue
    if isinstance(t, tuple):
        a = L[t[2]]; t = "lui %s, %d" % (t[1], (a + 0x800) >> 12) if t[0] == "lui" else "addi %s, %s, %d" % (t[1], t[1], ((a & 0xfff) ^ 0x800) - 0x800)
    words.append(spec.assemble_line(t, pc - BASE, rel)); lst.append("%6x: %s" % (pc, t)); pc += 4
for a, t in ptr: data[(a - daddr) // 4] = "%08x" % L[t]
open(sys.argv[2] + ".lst", "w").write("\n".join(lst) + "\n")
open(sys.argv[2] + ".sp", "w").write("".join("%s %s %s\n" % (k, t if k == ".cp" else "%x" % L[t], s) for k, t, s in sps))
with open(sys.argv[2], "w") as f:
    f.write("@%x\n%s\n@%x\n%s\nentry %x\n" % (BASE, "\n".join("%08x" % w for w in words), daddr, "\n".join(data), L[entry]))
print(len(words), "uisa instructions")
