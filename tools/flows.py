#!/usr/bin/env python3
"""Expand 68k opwords into uisa micro-op flows (spec/flows.yaml).

  flows.py show <opword-hex>...         print the flow for each opword
  flows.py check                        expand every opword, assemble every uop
  flows.py report <ophist> [-o out.md]  coverage and uops/instruction for a histogram

A flow's uops are uisa assembly lines. Values that come from extension words
are left as runtime references, `{kind@offset}`, where offset is the byte
offset of the extension word from the instruction's address:

  {d16@k} {d8@k} {abs.W@k} {abs.L@k}   addressing-mode displacements/addresses
  {imm.B@k} {imm.W@k} {imm.L@k}          immediates
  {br.W@k} {br.L@k}                      branch displacement + 2 (relative to the instruction)
  {pc16@k} {pc8@k}                       PC-relative: k + displacement (16-bit, or the brief format's 8-bit)
  {xn@k}                                 index register named by a brief extension word

Bitfield flows (selected by a second-level decode of the bitfield extension
word, see `bitfield:` in flows.yaml) also use:

  {bfb@k}                                offset / 8 from the bitfield extension word
  {bfm1@k}..{bfm4@k} {bfr@k} {bfi@k}     packed field descriptors (memory n bytes,
                                         register, low bits of a register)
  {bfw@k}                                the width operand of a BFI-format op; the
                                         descriptor before it already carries it
  {dx@k}                                 the data register in bits 14:12
  {rn@k}                                 the general register in bits 15:12 (MOVEC)
  {dh@k}                                 the data register in bits 2:0 (MULx.L Dh)
  {fn@k} {fm@k}                          the FP registers in bits 9:7 and 12:10
  {kind@k|bf}                            the reference plus offset / 8
  ...+N                                  any reference plus a constant
"""

import argparse
import collections
import os
import re
import sys

import yaml

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import m68kdec  # noqa: E402
import uisa  # noqa: E402

FLOWS_PATH = os.path.join(HERE, "..", "spec", "flows.yaml")
CC_NAMES = [c.lower() for c in m68kdec.CC]
SIZE_BITS = {"B": 8, "W": 16, "L": 32}
SAMPLE = {"d16": "8", "d8": "4", "abs.W": "64", "abs.L": "64", "imm.B": "5", "imm.W": "5",
          "imm.L": "5", "br.W": "6", "br.L": "6", "pc16": "6", "pc8": "6", "xn": "d1",
          "bfb": "0", "bfm1": "8", "bfm2": "8", "bfm3": "8", "bfm4": "8", "bfr": "8", "bfi": "8",
          "bfw": "8", "dx": "d1", "rn": "a1", "dh": "d2", "fn": "f1", "fm": "f2"}
RUNTIME = re.compile(r"\{([A-Za-z0-9.]+)@(\d+)(?:\|bf)?\}(?:\+\d+)?")
BF_OPS = ["BFTST", "BFEXTU", "BFCHG", "BFEXTS", "BFCLR", "BFFFO", "BFSET", "BFINS"]
BF_MODES = {2: "(An)", 5: "(d16,An)", 6: "(d8,An,Xn)"}
BF_MODE7 = {0: "abs.W", 1: "abs.L", 2: "(d16,PC)", 3: "(d8,PC,Xn)"}


class Flow:
    def __init__(self, kind, uops=(), note=""):
        self.kind, self.uops, self.note = kind, list(uops), note

    @property
    def count(self):
        return len(self.uops)


def load_flows(path=FLOWS_PATH):
    with open(path) as f:
        return yaml.safe_load(f)


def sext8(v):
    return v - 256 if v & 0x80 else v


class Expander:
    def __init__(self, flows=None):
        self.fp_conds = [c["name"] for c in uisa.load().fp_conds]
        self.f = flows or load_flows()
        self.t = self.f["temps"]
        self.millicode = set(self.f["millicode"])

    # --- operand roles ------------------------------------------------------
    def roles(self, op, ins):
        """Return (src, dst) as (mode name, reg number) pairs, or None."""
        lo, hi = op & 7, (op >> 9) & 7
        line, m = op >> 12, ins.mnem
        if m in ("ILLEGAL", "LINE-A", "LINE-F", "EXG"):    # a fault uop, or {Rx}/{Ry}
            return None, None

        def lo_ea():
            return (ins.src or ins.dst, lo)
        if line in (1, 2, 3):
            return (ins.src, lo), (ins.dst, hi)
        if line == 7:
            return ("#q", None), ("Dn", hi)
        if line == 0:
            if m in ("BTST", "BCHG", "BCLR", "BSET") and ins.src == "Dn":
                return ("Dn", hi), (ins.dst, lo)
            return ("#imm", None), (ins.dst, lo)
        if line == 4:
            if m in ("LEA", "CHK"):
                return (ins.src, lo), (ins.dst, hi)
            if m in ("TST", "PEA", "JSR", "JMP"):
                return (ins.src, lo), None
            if m in ("LINK", "UNLK"):
                return None, None
            if m in ("EXT", "EXTB", "SWAP"):
                return None, ("Dn", lo)
            return None, (ins.dst, lo) if ins.dst else None
        if line == 5:
            if m.startswith("DB"):
                return None, ("Dn", lo)
            if m in ("ADDQ", "SUBQ"):
                return ("#q", None), (ins.dst, lo)
            return None, (ins.dst, lo)
        if line in (8, 9, 0xB, 0xC, 0xD):
            if m == "CMPM":                     # CMPM (Ay)+,(Ax)+
                return ("(An)+", lo), ("(An)+", hi)
            if m in ("ADDX", "SUBX", "ABCD", "SBCD"):   # Ry,Rx: Dy,Dx or -(Ay),-(Ax)
                return (ins.src, lo), (ins.dst, hi)
            opm = (op >> 6) & 7
            if opm in (4, 5, 6) and m not in ("DIVS", "MULS"):
                return ("Dn", hi), (ins.dst, lo)
            return (ins.src, lo), (ins.dst, hi)
        if line == 0xE:
            if ins.src is None:
                return None, (ins.dst, lo)
            return ((ins.src, hi) if ins.src == "Dn" else ("#q", None)), ("Dn", lo)
        return None, None

    # --- operations -----------------------------------------------------------
    def op_key(self, op, ins):
        m = ins.mnem
        if m in ("ILLEGAL", "LINE-A", "LINE-F"):
            return m
        if op >> 12 == 6:
            return "BRA" if m == "BRA" else "BSR" if m == "BSR" else "Bcc"
        if m.startswith("DB"):
            return "DBF" if m == "DBF" else "DBcc"
        if op >> 12 == 5 and (op >> 6) & 3 == 3 and not m.startswith("TRAP"):
            return "Scc"
        if m.startswith("TRAP") and m not in ("TRAP", "TRAPV"):
            return "TRAPcc"
        if m == "MOVE" and ("SR" in (ins.src, ins.dst) or "CCR" in (ins.src, ins.dst) or "USP" in (ins.src, ins.dst)):
            return "MOVE to/from SR, CCR, USP"
        if m in ("ORI", "ANDI", "EORI") and ins.dst in ("CCR", "SR"):
            return "ORI/ANDI/EORI to CCR, SR"
        return m

    def ext_layout(self, src, dst, size):
        """Byte offsets of each operand's extension words."""
        off, out = 2, {}
        for role, ea in (("src", src), ("dst", dst)):
            if not ea:
                continue
            mode = ea[0]
            out[role] = off
            if mode in ("#imm",):
                off += 4 if size == "L" else 2
            elif mode in ("(d16,An)", "(d16,PC)", "abs.W", "(d8,An,Xn)", "(d8,PC,Xn)"):
                off += 2
            elif mode == "abs.L":
                off += 4
        return out

    def fragment(self, role, ea, size, at, scratch, ext_off):
        """Return (pre, value_or_None, base, disp, post, is_mem) for an operand."""
        mode, r = ea
        spec = self.f["ea_modes"].get(mode)
        if spec is None:
            raise KeyError("no addressing-mode fragment for %s" % mode)
        nbytes = SIZE_BITS.get(size or "L", 32) // 8
        inc = 2 if (nbytes == 1 and r == 7) else nbytes

        def sub(s):
            s = s.replace("{r}", str(r)).replace("{inc}", str(inc)).replace("{at}", at).replace("{s}", scratch)
            s = s.replace("{d16}", "{d16@%d}" % ext_off).replace("{d8}", "{d8@%d}" % ext_off)
            s = s.replace("{abs}", "{%s@%d}" % (mode, ext_off)).replace("{pcd8}", "{pc8@%d}" % ext_off)
            s = s.replace("{pcd}", "{pc16@%d}" % ext_off)
            s = s.replace("d1", "{xn@%d}" % ext_off) if "Xn" in mode else s
            return s
        if "reg" in spec:
            return [], sub(spec["reg"]), None, None, [], False
        if spec.get("imm"):
            return [], None, None, None, [], False
        pre = [sub(x) for x in spec.get("pre", [])]
        post = [sub(x) for x in spec.get("post", [])]
        return pre, None, sub(spec["base"]), sub(str(spec["disp"])), post, True

    def expand(self, op):
        try:
            return self._expand(op)
        except KeyError as e:
            return Flow("unmapped", note=str(e).strip("'\""))

    def _expand(self, op):
        ins = m68kdec.decode(op)
        key = self.op_key(op, ins)
        if op & 0xFFE0 == 0xF600:
            return self.move16_abs(op)
        if key in self.millicode or key.split(".")[0] in self.millicode:
            return Flow("millicode", note=key)
        spec = self.f["ops"].get(key)
        if spec is None:
            return Flow("unmapped", note=key)
        if spec.get("sequencer"):
            n = self.f["params"]["movem_regs"]
            return Flow("sequencer", ["(movem: %d loads/stores + An update)" % n] * (n + 1), spec.get("note", ""))
        tmpl = dict(self.f["templates"].get(spec.get("template"), {}))
        tmpl.update({k: v for k, v in spec.items() if isinstance(v, list)})

        size = ins.size if ins.size in SIZE_BITS else ("L" if ins.size in (None, "S") else ins.size)
        if key in ("BTST", "BCHG", "BCLR", "BSET"):
            size = "L" if ins.dst == "Dn" else "B"
        if key in ("ASL", "ASR", "LSL", "LSR", "ROL", "ROR", "ROXL", "ROXR") and ins.src is None:
            size = "W"
        w = SIZE_BITS[size]
        src, dst = self.roles(op, ins)
        # addressing-mode legality is the decoder's (m68kdec._legal): an
        # opword that reaches here has modes its operation allows
        if (src and src[0] is None) or (dst and dst[0] is None):
            raise AssertionError("%04x: the decoder passed an invalid addressing mode" % op)
        lay = self.ext_layout(src, dst, size)
        uops, post = [], []
        b = {"{w}": str(w), "{g}": spec.get("g", ""), "{T}": self.t["t4"],
             "{len}": str(m68kdec.length(op)[0]), "{A}": "a%d" % (op & 7), "{X}": "d%d" % ((op >> 9) & 7),
             # EXG: opmode 01000 Dx,Dy; 01001 Ax,Ay; 10001 Dx,Ay
             "{Rx}": "%s%d" % ("a" if op & 0xf8 == 0x48 else "d", (op >> 9) & 7),
             "{Ry}": "%s%d" % ("d" if op & 0xf8 == 0x40 else "a", op & 7)}
        q = (op >> 9) & 7 or 8
        if op >> 12 == 7:
            q = sext8(op & 0xFF)
        b["{q}"] = str(q)
        if key in ("Bcc", "DBF") or op >> 12 == 5:
            b["{cc}"] = CC_NAMES[(op >> 8) & 15]
            b["{ncc}"] = CC_NAMES[(op >> 8) & 15 ^ 1]
        if op >> 12 == 6:
            d = op & 0xFF
            b["{disp_br}"] = "{br.W@2}" if d == 0 else "{br.L@2}" if d == 0xFF else str(2 + sext8(d))
        if key == "FBcc":
            b["{fcc}"] = self.fp_conds[op & 31]
            b["{disp_br}"] = "{br.L@2}" if op & 0x40 else "{br.W@2}"
        if key in ("DBF", "DBcc"):
            b["{disp_br}"] = "{br.W@2}"
        if key == "LINK":
            b["{imm}"] = "{imm.%s@2}" % ("W" if ins.size == "W" else "L")
        if key == "RTD":
            b["{imm}"] = "{imm.W@2}"

        imm_src = False
        S = D = None
        dst_mem = None
        if src:
            if src[0] in ("#imm", "#q"):
                imm_src = True
                if src[0] == "#imm":
                    b["{imm}"] = "{imm.%s@%d}" % (size, lay["src"]) if key not in ("BTST", "BCHG", "BCLR", "BSET") else "{imm.W@2}"
                else:
                    b["{imm}"] = str(q)
            else:
                pre, val, base, disp, p2, mem = self.fragment("src", src, size, self.t["t2"], self.t["t3"], lay.get("src", 2))
                uops += pre
                post += p2
                if spec.get("src") == "addr":
                    b["{base}"], b["{disp}"] = base, disp
                    needs_ea = any("{EA}" in line for v in tmpl.values() for line in v)
                    if disp == "0" or not needs_ea:
                        b["{EA}"] = base
                    else:
                        uops.append("addi %s, %s, %s" % (self.t["t2"], base, disp))
                        b["{EA}"] = self.t["t2"]
                elif mem:
                    S = self.t["t0"]
                    uops.append(self.load(size, S, base, disp))
                else:
                    S = val
                # the 68k updates a (An)+ source before computing the
                # destination address, which matters when both use one An
                uops += post
                post = []
        wb_store = None
        if dst:
            pre, val, base, disp, p2, mem = self.fragment("dst", dst, size, self.t["t3"], self.t["t2"], lay.get("dst", 2))
            if dst[0] in ("-(An)", "(An)+") and spec.get("dst") == "write":
                # fold the address update into a writeback store
                inc = (p2 or pre)[0].rsplit(",", 1)[1].strip()
                wb_store = ("pre" if dst[0] == "-(An)" else "post", inc)
                pre, p2 = [], []
            uops += pre
            post = p2 + post
            if mem:
                D = self.t["t1"]
                dst_mem = (base, disp)
                if spec.get("dst") in ("rmw", "read"):
                    uops.append(self.load(size, D, base, disp))
            elif dst[0] == "#imm":               # BTST Dn,#imm
                D = self.t["t1"]
                uops.append("addi %s, x0, {imm.%s@%d}" % (D, size, lay["dst"]))
            else:
                D = val
        if S is not None:
            b["{S}"] = S
        if D is not None:
            b["{D}"] = D

        dkind = "none" if not dst else ("mem" if dst_mem else "an" if dst[0] == "An" else "reg")
        cands = []
        for imm in ((True, False) if imm_src else (False,)):
            pfx = "imm_" if imm else ""
            if w == 32:
                cands.append(pfx + dkind + "32")
            cands.append(pfx + dkind)
            cands.append(pfx + "any")
        if b.get("{base}") == "a7" and "a7base" in tmpl:
            # the address is A7 itself, which the template moves before using it
            cands.insert(0, "a7base")
        if b.get("{A}") == "a7" and "a7reg" in tmpl:
            cands.insert(0, "a7reg")
        body = next((tmpl[c] for c in cands if c in tmpl), None)
        if body is None:
            return Flow("unmapped", note="%s: no template for %s" % (key, "/".join(cands)))
        if imm_src and "{S}" not in b and any("{S}" in line for line in body):
            # an immediate source without an immediate template: materialize it
            uops.append("addi %s, x0, %s" % (self.t["t0"], b["{imm}"]))
            b["{S}"] = self.t["t0"]
        for line in body:
            for k, v in b.items():
                if v is not None:
                    line = line.replace(k, v)
            uops.append(line)
        if dst_mem and spec.get("dst") in ("rmw", "write"):
            what = spec.get("store", "D")
            val = {"S": b.get("{S}"), "D": D, "x0": "x0"}[what]
            if wb_store:
                uops.append("st.%d.%s.gd %s, %s(%s)" % (w, wb_store[0], val, wb_store[1], dst_mem[0]))
            else:
                uops.append("st.%d.gd %s, %s(%s)" % (w, val, dst_mem[1], dst_mem[0]))
        uops += post
        uops = self.peephole(uops)
        return Flow("pla", uops)

    # --- bitfields: second-level decode on the extension word ---------------
    def bf_variants(self, op):
        """Flows for a bitfield opword with immediate offset and width, keyed by
        n = bytes the field touches (1-4), plus "long" (a whole long at a byte
        boundary); a register operand has one flow, returned for every n.
        A None flow (one_byte) uses millicode.
        None if the opword always uses millicode."""
        if op & 0xF8C0 != 0xE8C0:
            return None
        name = BF_OPS[(op >> 8) & 7]
        spec = self.f["bitfield"]["ops"][name]
        mode, r = (op >> 3) & 7, op & 7
        write = spec.get("write", False)
        t = self.t
        b = {"{F}": t["t1"], "{T}": t["t4"], "{Dx}": "{dx@2}", "{bfi}": "{bfi@2}, {bfw@2}"}
        if mode == 0:
            b.update({"{V}": "d%d" % r, "{bf}": "{bfr@2}, {bfw@2}", "{bfd}": "{bfr@2}"})
            fl = Flow("pla", self.peephole([self.subst(x, b) for x in spec["body"]]))
            out = {n: fl for n in (1, 2, 3, 4)}
            out["long"] = Flow("pla", [self.subst(x, b) for x in spec["long"]]) if "long" in spec else fl
            return out
        if spec.get("reg_only"):
            return None
        mname = BF_MODES.get(mode) or (BF_MODE7.get(r) if mode == 7 else None)
        if mname is None or (write and "PC" in mname):
            return None
        pre, _, base, disp, _, _ = self.fragment("dst", (mname, r), "L", t["t2"], t["t3"], 4)
        m = RUNTIME.match(disp)
        disp = "{bfb@2}" if disp == "0" else disp[:-1] + "|bf}"
        out = {}
        for n in (1, 2, 3, 4):
            if n > 1 and spec.get("one_byte"):
                out[n] = out["long"] = None
                continue
            b2 = dict(b, **{"{V}": t["t0"], "{bf}": "{bfm%d@2}, {bfw@2}" % n, "{base}": base,
                            "{disp}": disp, "{disp2}": disp + "+2"})
            lines = list(pre) + self.f["bitfield"]["load"][n] + spec["body"]
            if write:
                lines += self.f["bitfield"]["store"][n]
            out[n] = Flow("pla", self.peephole([self.subst(x, b2) for x in lines]))
            if n == 4:
                body = spec.get("long")
                out["long"] = Flow("pla", self.peephole([self.subst(x, b2) for x in list(pre) + self.f["bitfield"]["load"][4] + body])) if body else out[4]
        return out

    def movec_variants(self, op):
        """Flows for MOVEC (4e7a read, 4e7b write) in supervisor state with M = 0,
        keyed by the 16-way control-register index; None where millicode runs."""
        if op not in (0x4E7A, 0x4E7B):
            return None
        mc = self.f["movec"]
        rw = "write" if op & 1 else "read"
        out = {}
        for v, csr in enumerate(mc["regs"]):
            if csr is None:
                out[v] = None
            elif csr == "isp":
                out[v] = Flow("pla", [self.subst(x, {"{Rn}": "{rn@2}"}) for x in mc["active_" + rw]])
            else:
                out[v] = Flow("pla", [self.subst(x, {"{Rn}": "{rn@2}", "{csr}": csr}) for x in mc[rw]])
        return out

    def sr_variants(self, op):
        """Supervisor-state (M = 0) flows for MOVE SR,Dn (40c0-40c7) and
        MOVE #imm,SR (46fc: [S stays 1, S goes to 0])."""
        sr = self.f["sr"]
        b = {"{T}": self.t["t4"], "{Dn}": "d%d" % (op & 7)}
        def fl(key):
            return Flow("pla", [self.subst(x, b) for x in sr[key]])
        if op & 0xFFF8 == 0x40C0:
            return [fl("from_sr")]
        if op == 0x46FC:
            return [fl("imm"), fl("imm_user")]
        return None

    def long_src(self, op):
        """(uops, S) loading the 32-bit source of a MULx.L/DIVx.L opword, whose
        operand extension words follow the extension word at offset 4; None
        for an invalid source."""
        src = (m68kdec.decode(op).src, op & 7)
        if src[0] is None or src[0] == "An":
            return None
        t = self.t
        if src[0] == "#imm":
            return ["addi %s, x0, {imm.L@4}" % t["t0"]], t["t0"]
        fpre, val, base, disp, post, mem = self.fragment("src", src, "L", t["t2"], t["t3"], 4)
        if mem:
            return fpre + [self.load("L", t["t0"], base, disp)] + post, t["t0"]
        return [], val

    def mull_variants(self, op):
        """MULU.L/MULS.L flows indexed by extension bits 11:10 (u32, u64, s32, s64)."""
        if op & 0xFFC0 != 0x4C00:
            return None
        ls = self.long_src(op)
        if not ls:
            return None
        pre, S = ls
        b = {"{Dl}": "{dx@2}", "{Dh}": "{dh@2}", "{S}": S}
        m = self.f["mull"]
        imm = op & 0x3F == 0x3C
        b["{imm}"] = "{imm.L@4}"
        out = []
        for k in ("u32", "u64", "s32", "s64"):
            fold = imm and k + "i" in m
            body = [self.subst(x, b) for x in m[k + "i" if fold else k]]
            out.append(Flow("pla", self.peephole(body if fold else pre + body)))
        return out

    def divl_variants(self, op):
        """DIVU.L/DIVS.L flows indexed by extension bits 11:10 (signed, 64-bit
        dividend) plus 4 when Dr = Dq; None entries (64-bit dividend) use millicode."""
        if op & 0xFFC0 != 0x4C40:
            return None
        ls = self.long_src(op)
        if not ls:
            return None
        pre, S = ls
        b = {"{Dq}": "{dx@2}", "{Dr}": "{dh@2}", "{S}": S}
        d = self.f["divl"]
        def fl(k):
            return Flow("pla", self.peephole(pre + [self.subst(x, b) for x in d[k]]))
        return [fl("u32"), None, fl("s32"), None, fl("u32q"), None, fl("s32q"), None]

    MOVES_MODES = ("(An)", "(An)+", "-(An)", "(d16,An)", "(d8,An,Xn)", "abs.W", "abs.L")

    def moves_variants(self, op):
        """MOVES flows in supervisor state: [load into Dn, load into An, store]."""
        if op & 0xFF00 != 0x0E00 or (op >> 6) & 3 == 3:
            return None
        ins = m68kdec.decode(op)
        if ins.mnem != "MOVES" or ins.dst not in self.MOVES_MODES:
            return None
        size, w = ins.size, {"B": 8, "W": 16, "L": 32}[ins.size]
        t = self.t
        pre, _, base, disp, post, _ = self.fragment("dst", (ins.dst, op & 7), size, t["t2"], t["t3"], 4)
        mem = "%s(%s)" % (disp, base)
        ld = "%s.ga %s, %s" % ({"B": "ld.8u", "W": "ld.16u", "L": "ld.32"}[size], t["t0"], mem)
        m = self.f["moves"]
        out = []
        for key in ("load_dn", "load_an"):
            body = [self.subst(x, {"{Rn}": "{rn@2}", "{V}": t["t0"]}) for x in m[key][size]]
            out.append(Flow("pla", self.peephole(pre + [ld] + post + body)))
        if ins.dst in ("(An)+", "-(An)"):   # Rn may be that An: store its old value
            out.append(Flow("pla", ["add %s, {rn@2}, x0" % t["t1"]] + pre + ["st.%d.ga %s, %s" % (w, t["t1"], mem)] + post))
        else:
            out.append(Flow("pla", pre + ["st.%d.ga {rn@2}, %s" % (w, mem)] + post))
        return out

    def cas_variants(self, op):
        """CAS Dc,Du,<ea>: one flow around the cas uop for a memory-alterable
        <ea>; other modes have none (millicode raises the illegal instruction)."""
        if op & 0xF9C0 != 0x08C0 or (op >> 9) & 3 == 0:
            return None
        ins = m68kdec.decode(op)
        if ins.mnem != "CAS" or ins.dst not in self.MOVES_MODES:
            return None
        size, w = ins.size, {"B": 8, "W": 16, "L": 32}[ins.size]
        t = self.t
        pre, _, base, disp, post, _ = self.fragment("dst", (ins.dst, op & 7), size, t["t2"], t["t3"], 4)
        c = self.f["cas"]
        b = {"{Dc}": "{dh@2}", "{Du}": "{dx@2}", "{V}": t["t0"]}
        swap = [self.subst(x, b) for x in c["swap"]]
        body = [self.subst(x, b) for x in c[size]]
        cas = "cas.%d.gd %s, {dh@2}, %s(%s)" % (w, t["t0"], disp, base)
        return [Flow("pla", self.peephole(swap + pre + [cas] + post + body))]

    def move16_abs(self, op):
        """MOVE16 with an absolute address (f600-f61f): k = bits 4:3 is 0
        (Ay)+,(xxx).L, 1 (xxx).L,(Ay)+, 2 (Ay),(xxx).L, 3 (xxx).L,(Ay)."""
        m = self.f["move16"]
        ay, k = "a%d" % (op & 7), (op >> 3) & 3
        b = {"{Ay}": ay, "{abs}": "{abs.L@2}", "{R}": ay}
        body = m["abs_src" if k & 1 else "abs_dst"] + ([m["bump"]] if k < 2 else [])
        return Flow("pla", [self.subst(x, b) for x in body])

    def move16_variants(self, op):
        """MOVE16 (Ax)+,(Ay)+ (f620-f627): [Ay != Ax, Ay = Ax]."""
        if op & 0xFFF8 != 0xF620:
            return None
        m = self.f["move16"]
        ax = "a%d" % (op & 7)
        b = {"{Ax}": ax, "{Ay}": "{rn@2}"}
        cp = [self.subst(x, b) for x in m["postinc"]]
        return [Flow("pla", cp + [self.subst(m["bump"], {"{R}": ax}), self.subst(m["bump"], {"{R}": "{rn@2}"})]),
                Flow("pla", cp + [self.subst(m["bump"], {"{R}": ax})])]

    FPU_MODES = ("Dn", "(An)", "(An)+", "-(An)", "(d16,An)", "(d8,An,Xn)", "abs.W", "abs.L", "(d16,PC)", "(d8,PC,Xn)", "#imm")

    def fpu_variants(self, op):
        """FPU-gen flows by {class 2 (a source, not a store), format}: a source
        is 8 + the format, a store the format; register to register is 7,
        FMOVECR 15."""
        if op & 0xFFC0 != 0xF200:
            return None
        src = (m68kdec.decode(op).dst, op & 7)
        if src[0] not in self.FPU_MODES:
            return None
        t, m = self.t, self.f["fpu"]
        # an extended operand's third word is in x26: with the address in x30, a
        # post-indexed address's index still has a free temp (of x27-x30)
        b = {"{V}": t["t0"], "{W}": t["t1"], "{T}": "x26", "{FPn}": "{fn@2}", "{FPm}": "{fm@2}", "{Dn}": "d%d" % (op & 7)}
        out = [None] * 16
        def put(k, uops):
            out[k] = Flow("pla", [self.subst(x, b) for x in uops])
        if src[0] == "Dn":
            for k, f in enumerate(m["formats"]):
                if f in m["dn"]:
                    cvt = [x if m["dn"][f] else x.replace("{V}", "{Dn}") for x in m["cvt"][f]]
                    put(8 + k, m["dn"][f] + cvt + [m["op_mem"]])
                    put(k, m["out"][f] + [m["out_dn"][f], "fexc"])
            put(7, [m["op_reg"]])
            put(15, m["movecr"])
            return out
        if src[0] == "#imm":
            for k, f in enumerate(m["formats"]):
                if f in m["imm"]:
                    put(8 + k, m["imm"][f] + m["cvt"][f] + [m["op_mem"]])
            return out
        for k, f in enumerate(m["formats"]):
            if f == "P":
                continue
            n = m["size"][f]
            pre, _, base, disp, post, _ = self.fragment("src", src, {1: "B", 2: "W"}.get(n, "L"), t["t2"], t["t3"], 4)
            if n > 4:      # the size a -(An) / (An)+ steps by
                pre = [re.sub(r"(a\d, a\d, -)4$", r"\g<1>%d" % n, x) for x in pre]
                post = [re.sub(r"(a\d, a\d, )4$", r"\g<1>%d" % n, x) for x in post]
            def at(o):
                return "%s(%s)" % (disp if o == 0 else str(o) if disp == "0" else "%s+%d" % (disp, o), base)
            regs = ["{V}", "{W}", "{T}"][:max(1, n // 4)]
            ld = {1: "ld.8s", 2: "ld.16s"}.get(n, "ld.32")
            put(8 + k, pre + ["%s.gd %s, %s" % (ld, r, at(4 * i)) for i, r in enumerate(regs)] + m["cvt"][f] + [m["op_mem"]] + post)
            if "PC" not in src[0]:
                if f == "D" and src[0] in ("(An)+", "-(An)"):
                    # (6 uops: the stores step An themselves, 4 bytes each)
                    st = ["st.32.post.gd {V}, 4(a%d)", "st.32.post.gd {W}, 4(a%d)"] if src[0] == "(An)+" else \
                         ["st.32.pre.gd {W}, -4(a%d)", "st.32.pre.gd {V}, -4(a%d)"]
                    put(k, m["out"][f] + ["fexc"] + [x % (op & 7) for x in st])
                    continue
                put(k, m["out"][f] + pre + ["st.%d.gd %s, %s" % (min(32, 8 * n), r, at(4 * i)) for i, r in enumerate(regs)] +
                    ["fexc"] + post)
        return out

    def xsel_variants(self, op):
        """Second-level-decode flows of an opword as a list indexed by variant
        (None where millicode runs), or None if the opword has none."""
        bf = self.bf_variants(op)
        if bf:
            return [bf[k] for k in (1, 2, 3, 4, "long")]
        mv = self.movec_variants(op)
        if mv:
            return [mv[k] for k in range(16)]
        return (self.sr_variants(op) or self.mull_variants(op) or self.divl_variants(op) or self.moves_variants(op)
                or self.cas_variants(op) or self.move16_variants(op) or self.fpu_variants(op))

    @staticmethod
    def subst(line, b):
        for k, v in b.items():
            line = line.replace(k, v)
        return line

    @staticmethod
    def load(size, dst, base, disp):
        return "%s.gd %s, %s(%s)" % ({"B": "ld.8u", "W": "ld.16u", "L": "ld.32"}[size], dst, disp, base)

    PRODUCERS = re.compile(r"(ld\.\S+|gpcaddi|addi|(?:add|sub|sh[123]add)(?:\.w)?|sext16|zext16) ")

    @classmethod
    def peephole(cls, uops):
        """Fold a register copy into the uop that produced its source.

        `addi R, B, 0` is first rewritten as `add R, B, x0`; then when a temp
        T is written by the previous uop and only feeds `add R, T, x0`, the
        producer writes R directly.
        """
        uops = cls.pop_load([re.sub(r"^addi (\S+), (\S+), 0$", r"add \1, \2, x0", u) for u in uops])
        out = []
        for k, u in enumerate(uops):
            m = re.match(r"add (\S+), (\S+), x0$", u)
            if m and m.group(2).startswith("x") and m.group(2) != "x0" and out and \
                    cls.PRODUCERS.match(out[-1]) and out[-1].split()[1] == m.group(2) + "," and \
                    not any(re.search(r"\b%s\b" % m.group(2), x) for x in uops[k + 1:]):
                out[-1] = out[-1].replace(" %s," % m.group(2), " %s," % m.group(1), 1)
                continue
            out.append(u)
        return cls.flag_store(cls.flag_load(out))

    @staticmethod
    def pop_load(uops):
        """MOVEA (An)+,An and MOVEA.W: the load writes the register itself.

        `ld.N T, 0(B)` [`addi B, B, k`] then `add R, T, x0` (or `sext16 R, T`
        of a word) is `ld.N R` (`ld.16s R`) [`addi`]; with R = B the loaded
        value replaces the update, which goes.
        """
        out = list(uops)
        for k in range(1, len(out)):
            m = re.match(r"(?:add (\S+), (x\d+), x0|sext16 (\S+), (x\d+))$", out[k])
            R, T = (m.group(1) or m.group(3), m.group(2) or m.group(4)) if m else (None, "x0")
            if T == "x0" or R[0] != "a" or any(re.search(r"\b%s\b" % T, x) for x in out[k + 1:]):
                continue
            u = re.match(r"addi (a\d), \1, ", out[k - 1])
            j = k - 2 if u else k - 1
            lm = re.match(r"ld\.(16u|32)\.(\w+) %s, (.*)$" % T, out[j]) if j >= 0 else None
            if not lm or (lm.group(1) == "16u") != bool(m.group(3)):
                continue
            out[j] = "ld.%s.%s %s, %s" % ("16s" if m.group(3) else "32", lm.group(2), R, lm.group(3))
            del out[k]
            if u and u.group(1) == R:
                del out[k - 1]
            break
        return out

    @classmethod
    def flag_store(cls, uops):
        """Fold MOVE's flag-setting copy into the store behind it (st.N.f).

        `mov.32 x0, V` (`mov.Nz x0, V`) ... `st.N V, ...` becomes `st.N.f V,
        ...` when only flagless base ops that leave V alone lie between.  The
        writeback stores have no flag form: they become the store and its
        `addi`, which the core folds again (docs/FE68K.md S7) -- but not a
        push of the base itself (MOVE.L A7,-(A7)), whose data is the old base.
        """
        out = list(uops)
        k = 0
        while k < len(out):
            m = re.match(r"mov\.(8|16|32)(z?) x0, (\S+)$", out[k])
            w = "8|16|32" if m and m.group(3) == "x0" else m and m.group(1)   # (CLR: x0 at any size)
            j = k + 1
            while m and j < len(out) and cls.FLAGLESS.match(out[j]) and out[j].split()[1] != m.group(3) + ",":
                j += 1
            sm = re.match(r"st\.(%s)(\.pre|\.post)?\.(gd|gp|ga|h) %s, (.*)\((\S+)\)$" % (w, re.escape(m.group(3))),
                          out[j]) if m and j < len(out) else None
            if not sm or (sm.group(2) == ".pre" and sm.group(5) == m.group(3)):
                k += 1
                continue
            st = "st.%s.f.%s %s, %%s(%s)" % (sm.group(1), sm.group(3), m.group(3), sm.group(5))
            up = "addi %s, %s, %s" % (sm.group(5), sm.group(5), sm.group(4))
            out[j:j + 1] = [up, st % "0"] if sm.group(2) == ".pre" else [st % "0", up] if sm.group(2) else [st % sm.group(4)]
            del out[k]
        return out

    # uops that neither write nor read the flags, which a fold may cross
    FLAGLESS = re.compile(r"(addi|(?:add|sub|sh[123]add)(?:\.w)?|sext16|zext16|gpcaddi) ")

    @classmethod
    def flag_load(cls, uops):
        """Fold MOVE's flag-setting copy into its load (ld.N.f).

        `ld.32.<sp> T, ...` ... `mov.32 R, T` (flags: N, Z of T; V, C cleared)
        becomes `ld.32.f.<sp> ...` when only flagless base ops lie between:
        with R = x0 (a memory destination, TST) the load keeps T; with R a
        register that nothing between touches, and T unused after the mov,
        the load writes R directly.  The byte and word forms are the same:
        `mov.N R, T` writes R's low bits (ld.N.f), and with R = x0, as
        `mov.Nz x0, T`, only the flags (ld.Nu.f).
        """
        out = list(uops)
        k = 0
        while k < len(out):
            m = re.match(r"mov\.(8|16|32)(z?) (\S+), (x\d+)$", out[k])
            if not m or m.group(4) == "x0" or (m.group(2) and m.group(3) != "x0"):
                k += 1
                continue
            N, R, T = m.group(1), m.group(3), m.group(4)
            U = N if N == "32" else N + "u"
            j = k - 1
            while j >= 0 and cls.FLAGLESS.match(out[j]) and out[j].split()[1] != T + ",":
                j -= 1
            lm = re.match(r"ld\.%s\.(gd|gp|ga|h) %s, (.*)$" % (U, re.escape(T)), out[j]) if j >= 0 else None
            if not lm:
                k += 1
                continue
            mid = out[j + 1:k]
            if R == "x0":
                out[j] = "ld.%s.f.%s %s, %s" % (U, lm.group(1), T, lm.group(2))
            elif not any(re.search(r"\b%s\b" % re.escape(R), x) for x in mid) and \
                    not any(re.search(r"\b%s\b" % re.escape(T), x) for x in out[k + 1:]):
                out[j] = "ld.%s.f.%s %s, %s" % (N, lm.group(1), R, lm.group(2))
            else:
                k += 1
                continue
            del out[k]
        return out


def concretize(line):
    return RUNTIME.sub(lambda m: SAMPLE[m.group(1)], line)


def check(spec, flow):
    """Assemble each uop. PLA uops carry full-width immediates, so an
    immediate that only overflows the millicode encoding is not an error."""
    errs = []
    for u in flow.uops:
        try:
            spec.assemble_line(concretize(u))
        except Exception as e:  # noqa: BLE001
            if "out of range" not in str(e):
                errs.append("%s: %s" % (u, e))
    return errs


def labeled_variants(ex, op):
    """The second-level-decode flows of an opword, as (label, flow, compact)
    in display order; compact flows (MOVEC) print on one line."""
    out = []
    vs = ex.bf_variants(op) or {}
    for n, v in vs.items():
        if v is None or n in (2, 3, 4) and v is vs[1] or (n == "long" and v is vs[1 if op & 0x38 == 0 else 4]):
            continue
        what = "whole long" if n == "long" else ("register" if op & 0x38 == 0 else "field in %d byte%s" % (n, "s" if n > 1 else ""))
        out.append(("immediate offset/width, %s" % what, v, False))
    for n, v in enumerate(ex.mull_variants(op) or []):
        out.append((("unsigned 32", "unsigned 64", "signed 32", "signed 64")[n], v, False))
    for n, v in enumerate(ex.moves_variants(op) or []):
        out.append(("S = 1, %s" % ("<ea>,Dn", "<ea>,An", "Rn,<ea>")[n], v, False))
    for v in ex.cas_variants(op) or []:
        out.append(("memory-alterable <ea>", v, False))
    for n, v in enumerate(ex.move16_variants(op) or []):
        out.append((("Ay != Ax", "Ay = Ax")[n], v, False))
    for n, v in enumerate(ex.divl_variants(op) or []):
        if v:
            out.append(("%s 32-bit dividend%s" % ("signed" if n & 2 else "unsigned", ", quotient only" if n & 4 else ""), v, False))
    for n, v in enumerate(ex.fpu_variants(op) or []):
        if v:
            f = ex.f["fpu"]["formats"]
            out.append(("FPm,FPn" if n == 7 else "FMOVECR" if n == 15 else "<ea>.%s,FPn" % f[n - 8] if n > 7 else "FPn,<ea>.%s" % f[n], v, False))
    for n, v in enumerate(ex.sr_variants(op) or []):
        what = ("; new S = 1", "; new S = 0")[n] if op == 0x46FC else ""
        out.append(("S = 1, M = 0%s" % what, v, False))
    mv = ex.movec_variants(op) or {}
    for n, v in mv.items():
        if v:
            out.append(("%s (S = 1, M = 0)" % ex.f["movec"]["regs"][n], v, True))
    return out


def cmd_show(a):
    ex, spec = Expander(), uisa.load()
    for h in a.ops:
        op = int(h, 16)
        fl = ex.expand(op)
        print("%04x  %-28s %s (%d uops)%s" % (op, m68kdec.decode(op).form(), fl.kind, fl.count, ("  " + fl.note) if fl.note else ""))
        for u in fl.uops:
            print("        " + u)
        for e in check(spec, fl) if fl.kind == "pla" else []:
            print("   !! " + e)
        for label, v, compact in labeled_variants(ex, op):
            if compact:
                print("      %s: %s" % (label, "; ".join(v.uops)))
            else:
                print("      %s: %d uops" % (label, v.count))
                for u in v.uops:
                    print("          " + u)
            for e in check(spec, v):
                print("   !! " + e)

def cmd_check(a):
    ex, spec = Expander(), uisa.load()
    kinds, bad, errs = collections.Counter(), collections.Counter(), {}
    for op in range(65536):
        fl = ex.expand(op)
        kinds[fl.kind] += 1
        e = check(spec, fl) if fl.kind == "pla" else []
        for v in ex.xsel_variants(op) or []:
            e += check(spec, v) if v else []
        if True:
            if e:
                form = m68kdec.decode(op).form()
                bad[form] += 1
                errs.setdefault(form, (op, e))
    print("opwords by flow kind: " + ", ".join("%s %d" % kv for kv in kinds.most_common()))
    print("forms with uops that do not assemble: %d" % len(bad))
    for form, (op, e) in list(errs.items())[:a.max]:
        print("  %04x %s: %s" % (op, form, e[0]))
    return 1 if bad else 0


def cmd_report(a):
    ex = Expander()
    hist = {}
    with open(a.ophist) as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            op, u, s = line.split()
            hist[int(op, 16)] = int(u) + int(s)
    total = sum(hist.values())
    by_kind = collections.Counter()
    uop_weight = 0
    pla_insns = 0
    seq_insns = 0
    by_count = collections.Counter()
    forms = collections.defaultdict(lambda: [0, None, None])
    for op, c in hist.items():
        fl = ex.expand(op)
        by_kind[fl.kind] += c
        if fl.kind in ("pla", "sequencer"):
            uop_weight += c * fl.count
            pla_insns += c
            if fl.kind == "sequencer":
                seq_insns += c
            by_count[min(fl.count, 6)] += c
        f = forms[m68kdec.decode(op).form()]
        f[0] += c
        if f[2] is None or c > hist[f[2]]:
            f[1], f[2] = fl, op       # show the form's most frequent opword
    out = ["# PLA flow coverage", "",
           "Histogram `%s`: %d instructions." % (os.path.basename(a.ophist), total), "",
           "| Flow kind | % of instructions |", "|---|---|"]
    for k in ("pla", "sequencer", "millicode", "unmapped"):
        out.append("| %s | %.2f |" % (k, 100.0 * by_kind[k] / total))
    out += ["", "PLA and sequencer flows average **%.2f uops per 68k instruction** (MOVEM counted as %d registers)." %
            (uop_weight / max(1, pla_insns), ex.f["params"]["movem_regs"]), "",
            "| Uops | % of PLA instructions |", "|---|---|"]
    for n in sorted(by_count):
        out.append("| %s | %.2f |" % ("6+" if n == 6 else n, 100.0 * by_count[n] / max(1, pla_insns)))
    out += ["", "## Top forms", "", "| Form | % | Kind | Uops | Flow |", "|---|---|---|---|---|"]
    for form, (c, fl, op) in sorted(forms.items(), key=lambda kv: -kv[1][0])[:a.top]:
        flow = "<br>".join("`%s`" % u for u in fl.uops) if fl.kind == "pla" else fl.note
        out.append("| `%s` | %.2f | %s | %s | %s |" % (form, 100.0 * c / total, fl.kind,
                                                      fl.count if fl.kind != "millicode" else "", flow))
    unm = collections.Counter()
    for form, (c, fl, op) in forms.items():
        if fl.kind == "unmapped":
            unm[(form, fl.note)] += c
    if unm:
        out += ["", "## Unmapped (worklist)", "", "| Form | % | Why |", "|---|---|---|"]
        for (form, note), c in unm.most_common(40):
            out.append("| `%s` | %.3f | %s |" % (form, 100.0 * c / total, note))
    text = "\n".join(out) + "\n"
    if a.out:
        with open(a.out, "w") as f:
            f.write(text)
    else:
        print(text)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("show")
    s.add_argument("ops", nargs="+")
    c = sub.add_parser("check")
    c.add_argument("--max", type=int, default=30)
    r = sub.add_parser("report")
    r.add_argument("ophist")
    r.add_argument("-o", "--out")
    r.add_argument("--top", type=int, default=60)
    a = ap.parse_args()
    sys.exit({"show": cmd_show, "check": cmd_check, "report": cmd_report}[a.cmd](a) or 0)


if __name__ == "__main__":
    main()
