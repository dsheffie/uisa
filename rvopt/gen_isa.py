#!/usr/bin/env python3
"""Everything rvopt knows about the instruction set, from spec/uisa.yaml.

The IR's arithmetic is uisa's, so an IR operation's meaning is the `sem` of the
instruction that implements it.  From those expressions this also finds
  - immediate forms: an I-format instruction with the same sem as an R-format one;
  - tiles: instructions that do the work of several (sh1add is a + (b << 1)), as
    trees of the simple operations, for the covering in mach.cc;
  - constant forms: what an instruction does when a source is x0, if that is a
    simple operation with a constant (mrg8 rd, a, x0 is a & ~0xff).

usage: gen_isa.py OUT.inc
"""

import ast
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import uisa  # noqa: E402

# IR operation -> instruction.  The order is ir.hh's, which relies on SH1..SH3 being together.
TWO = [("ADD", "add"), ("SUB", "sub"), ("AND", "and"), ("OR", "or"), ("XOR", "xor"),
       ("SLL", "sll"), ("SRL", "srl"), ("SRA", "sra"), ("SLT", "slt"), ("SLTU", "sltu"),
       ("MUL", "mul"), ("MULH", "mulh"), ("MULHU", "mulhu"), ("DIV", "div"), ("DIVU", "divu"),
       ("REM", "rem"), ("REMU", "remu"), ("ANDN", "andn"), ("ORN", "orn"), ("MIN", "min"),
       ("MAX", "max"), ("MINU", "minu"), ("MAXU", "maxu"), ("ROL", "rol"), ("ROR", "ror"),
       ("SH1", "sh1add"), ("SH2", "sh2add"), ("SH3", "sh3add"), ("CZEQZ", "czeqz"), ("CZNEZ", "cznez"),
       ("MRG8", "mrg8"), ("MRG16", "mrg16"), ("ADDW", "add.w"), ("SH1W", "sh1add.w"),
       ("SH2W", "sh2add.w"), ("SH3W", "sh3add.w"), ("SUBW", "sub.w")]
ONE = [("CLZ", "clz"), ("CTZ", "ctz"), ("CPOP", "cpop"), ("REV8", "rev8"), ("SEXT8", "sext8"), ("SEXT16", "sext16")]
FIELD = [("BFU", "bfextui"), ("BFS", "bfextsi")]
LOADS = ["ld.8u", "ld.8s", "ld.16u", "ld.16s", "ld.32"]            # by memory kind, as M8U.. in ir.hh
STORES = ["st.8", "st.8", "st.16", "st.16", "st.32"]
CONDS = ["eq", "ne", "lt", "ge", "ltu", "geu"]                      # as EQ.. in ir.hh
SELS = ["sel.eq", "sel.ne", "sel.lt", "sel.ge", "sel.cs", "sel.cc"]
OTHERS = ["lui", "jal", "jalr", "halt", "cmp.32", "cmpi.32"]       # written by name in mach.cc and asm.py

BIN = {ast.Add: "ADD", ast.Sub: "SUB", ast.BitAnd: "AND", ast.BitOr: "OR", ast.BitXor: "XOR",
       ast.LShift: "SLL", ast.RShift: "SRL"}
M32 = 0xffffffff


def tree(sem):
    """A sem as a tree: 'a', 'b', a constant, or (op, x[, y]).  None if it uses more than simple operations."""
    m = re.fullmatch(r"r = (.*);", sem)
    if not m or "int32_t)" in m[1].replace("uint32_t)", "") or "?" in m[1]:
        return None
    text = re.sub(r"\b(0x[0-9a-fA-F]+|\d+)u\b", r"\1", m[1].replace("(uint32_t)", ""))

    def walk(n):
        if isinstance(n, ast.Name) and n.id in "ab":
            return n.id
        if isinstance(n, ast.Constant):
            return n.value & M32
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, ast.Invert):
            return fold("XOR", walk(n.operand), M32)
        if isinstance(n, ast.BinOp) and type(n.op) in BIN:
            return fold(BIN[type(n.op)], walk(n.left), walk(n.right))
        if isinstance(n, ast.Call) and n.func.id == "SX" and ast.literal_eval(n.args[1]) in (8, 16):
            return ("SEXT%d" % ast.literal_eval(n.args[1]), walk(n.args[0]))
        raise ValueError
    try:
        return walk(ast.parse(text, mode="eval").body)
    except (ValueError, SyntaxError):
        return None


def fold(op, x, y):
    if isinstance(x, int) and isinstance(y, int):
        return {"ADD": x + y, "SUB": x - y, "AND": x & y, "OR": x | y, "XOR": x ^ y,
                "SLL": x << (y & 31), "SRL": x >> (y & 31)}[op] & M32
    if y == 0 and op != "AND" or x == 0 and op in ("ADD", "OR", "XOR"):
        return x if y == 0 else y
    if op == "AND" and 0 in (x, y) or op in ("SLL", "SRL") and x == 0:
        return 0
    return (op, x, y)


def with_zero(t, src):
    """The tree with a source replaced by x0."""
    if t == src:
        return 0
    if not isinstance(t, tuple):
        return t
    if len(t) == 2:
        x = with_zero(t[1], src)
        return 0 if x == 0 else (t[0], x)
    return fold(t[0], with_zero(t[1], src), with_zero(t[2], src))


def size(t):
    return 1 + sum(size(x) for x in t[1:]) if isinstance(t, tuple) else 0


def prefix(t):
    """A tree as tokens for the matcher: operations, LEAF_A, LEAF_B, and K for a constant in `k`."""
    if t in ("a", "b"):
        return ["LEAF_" + t.upper()], []
    if isinstance(t, int):
        return ["LEAF_K"], [t]
    tok, ks = [t[0]], []
    for x in t[1:]:
        a, b = prefix(x)
        tok += a
        ks += b
    return tok, ks


def main(out):
    spec = uisa.load()
    v = {x.mnemonic: x for x in spec.variants}
    need = [m for _, m in TWO + ONE + FIELD] + ["b." + c for c in CONDS] + SELS + OTHERS
    need += [m + s for m in LOADS + STORES for s in (".h", ".post.h")]
    missing = sorted({m for m in need if m not in v})
    assert not missing, "rvopt needs instructions the spec does not have: %s" % " ".join(missing)

    def sem(m):
        return v[m].attrs["sem"]

    def rng(m):
        x = v[m]
        signed, scale = spec.imm_info(x)
        w = x.fmt.fields["imm"].width
        lo, hi = (-(1 << (w - 1)), (1 << (w - 1)) - 1) if signed else (0, (1 << w) - 1)
        return lo * scale, min(hi, x.imm_max if x.imm_max is not None else hi) * scale

    f = ["/* Generated by rvopt/gen_isa.py from spec/uisa.yaml.  Do not edit. */", "#ifdef ISA_EVAL"]
    for op, m in TWO + ONE + FIELD:
        f.append("    case %s: %s break;" % (op, sem(m)))
    f += ["#endif", "#ifdef ISA_TABLES",
          "static const std::map<int, const char*> ISA_NAME = {%s};" %
          ", ".join('{%s, "%s"}' % x for x in TWO + ONE + FIELD)]

    f.append("static const std::map<int, isa_imm_t> ISA_IMM = {")
    for op, m in TWO:
        for x in spec.variants:
            if x.fmt.name == "I" and "rs1" in x.operands and x.attrs.get("unit") == "alu" and x.attrs.get("sem") == sem(m):
                f.append('  {%s, {"%s", %d, %d}},' % ((op, x.mnemonic) + rng(x.mnemonic)))
    f.append("};")

    alu = [x for x in spec.variants if x.fmt.name == "R" and list(x.operands) in (["rd", "rs1", "rs2"], ["rd", "rs1"])
           and x.attrs.get("unit") == "alu" and "sem" in x.attrs and tree(x.attrs["sem"]) is not None]
    ir = {m: op for op, m in TWO}
    f.append("static const std::vector<isa_const_t> ISA_CONST = {	/* mnemonic rd, rs1, rs2: z is where x0 goes */")
    seen = set()
    for x in alu:
        t = tree(x.attrs["sem"])
        for src, z in (("b", 2), ("a", 1)) if "rs2" in x.operands else ((None, 0),):
            c = with_zero(t, src) if src else t
            if isinstance(c, tuple) and len(c) == 3 and isinstance(c[1], str) and isinstance(c[2], int) and (c[0], c[2]) not in seen:
                seen.add((c[0], c[2]))
                f.append('  {%s, 0x%xu, "%s", %d},' % (c[0], c[2], x.mnemonic, z))
    f += ["};", "static const std::vector<isa_tile_t> ISA_TILES = {	/* largest first */"]
    tiles = [(ir[x.mnemonic], tree(x.attrs["sem"])) for x in alu if x.mnemonic in ir]
    for op, t in sorted((x for x in tiles if size(x[1]) > 1), key=lambda x: -size(x[1])):
        tok, ks = prefix(t)
        f.append("  {%s, {%s}, {%s}}," % (op, ", ".join(tok), ", ".join("0x%xu" % k for k in ks)))
    f.append("};")

    def mem(name, ms, suffix):
        f.append("static const isa_imm_t %s[] = {%s};" % (name, ", ".join('{"%s", %d, %d}' % ((m + suffix,) + rng(m + suffix)) for m in ms)))
    mem("ISA_LD", LOADS, ".h")
    mem("ISA_ST", STORES, ".h")
    mem("ISA_LDPOST", LOADS, ".post.h")
    mem("ISA_STPOST", STORES, ".post.h")
    f.append("static const char *ISA_BR[] = {%s};" % ", ".join('"b.%s"' % c for c in CONDS))
    f.append("static const char *ISA_SEL[] = {%s};" % ", ".join('"%s"' % c for c in SELS))
    f.append("static const isa_imm_t ISA_CMPI = {\"cmpi.32\", %d, %d};" % rng("cmpi.32"))
    f.append("#endif")
    with open(out, "w") as fp:
        fp.write("\n".join(f) + "\n")


if __name__ == "__main__":
    main(sys.argv[1])
