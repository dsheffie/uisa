#!/usr/bin/env python3
"""sketch.py CONES... -o TABLE [-n TOP] [-j JOBS] [-t SECONDS]: a cheaper uisa sequence for each expression rvopt selected, or a proof there is none.
The sequence is a sketch: every operation, operand and constant is a hole.  CEGIS: fill the holes so a few inputs come
out right, prove it for every input (within the bits that can be set), add the counterexample, repeat.  No solution on
the examples alone means no solution at all.  Cost: one per operation, two for SEL (compare, select).  A constant must
fit the instruction or already be in a register for this expression."""
import argparse, collections, random, resource, time, multiprocessing as mp
import z3
W = 32; BV = lambda v: z3.BitVecVal(v, W); If = z3.If
sx = lambda x, n: z3.SignExt(W - n, z3.Extract(n - 1, 0, x)); b1 = lambda c: If(c, BV(1), BV(0))
def field(x, aa, bb, s): u = (x << (32 - aa - bb)); return (u >> (32 - bb)) if s else z3.LShR(u, 32 - bb)
def count(x): return sum((z3.ZeroExt(31, z3.Extract(i, i, x)) for i in range(1, 32)), z3.ZeroExt(31, z3.Extract(0, 0, x)))
def clz(x):
    r = BV(32)
    for i in range(32): r = If(z3.Extract(i, i, x) == 1, BV(31 - i), r)
    return r
def ctz(x):
    r = BV(32)
    for i in reversed(range(32)): r = If(z3.Extract(i, i, x) == 1, BV(i), r)
    return r
OP = {"ADD": lambda a, b: a + b, "SUB": lambda a, b: a - b, "AND": lambda a, b: a & b, "OR": lambda a, b: a | b, "XOR": lambda a, b: a ^ b,
  "SLL": lambda a, b: a << (b & 31), "SRL": lambda a, b: z3.LShR(a, b & 31), "SRA": lambda a, b: a >> (b & 31), "SLT": lambda a, b: b1(a < b), "SLTU": lambda a, b: b1(z3.ULT(a, b)),
  "MUL": lambda a, b: a * b, "ANDN": lambda a, b: a & ~b, "ORN": lambda a, b: a | ~b, "MIN": lambda a, b: If(a < b, a, b), "MAX": lambda a, b: If(a < b, b, a),
  "MINU": lambda a, b: If(z3.ULT(a, b), a, b), "MAXU": lambda a, b: If(z3.ULT(a, b), b, a), "ROL": z3.RotateLeft, "ROR": z3.RotateRight,
  "SH1": lambda a, b: a + (b << 1), "SH2": lambda a, b: a + (b << 2), "SH3": lambda a, b: a + (b << 3), "CZEQZ": lambda a, b: If(b == 0, BV(0), a), "CZNEZ": lambda a, b: If(b != 0, BV(0), a),
  "REV8": lambda a, b: z3.Concat(*[z3.Extract(i + 7, i, a) for i in (0, 8, 16, 24)]), "SEXT8": lambda a, b: sx(a, 8), "SEXT16": lambda a, b: sx(a, 16),
  "MRG8": lambda a, b: (a & 0xffffff00) | (b & 0xff), "MRG16": lambda a, b: (a & 0xffff0000) | (b & 0xffff), "ADDW": lambda a, b: a + sx(b, 16), "SUBW": lambda a, b: a - sx(b, 16),
  "SH1W": lambda a, b: a + (sx(b, 16) << 1), "SH2W": lambda a, b: a + (sx(b, 16) << 2), "SH3W": lambda a, b: a + (sx(b, 16) << 3),
  "CPOP": lambda a, b: count(a), "CLZ": lambda a, b: clz(a), "CTZ": lambda a, b: ctz(a)}
UN = {"REV8", "SEXT8", "SEXT16", "CPOP", "CLZ", "CTZ"}; RARE = {"MUL", "CPOP", "CLZ", "CTZ"}
COND = [lambda a, b: a == b, lambda a, b: a != b, lambda a, b: a < b, lambda a, b: a >= b, z3.ULT, z3.UGE]
def parse(t):
    p = t.split(";"); L = []
    for x in p[1:]:
        q = x.split(","); L.append((q[0], int(q[1]), int(q[2]), q[3:]))
    return [int(m, 16) for m in p[0].split(",")], L
cost = lambda L: sum(2 if l[0] == "SEL" else 1 for l in L)
def run(L, leaves):
    T = []; v = lambda s: BV(int(s[1:], 16)) if s[0] == "#" else leaves[int(s[1:])] if s[0] == "L" else T[int(s[1:])]
    for o, aa, bb, s in L:
        x = [v(k) for k in s]
        T.append(field(x[0], aa, bb, o == "BFS") if o in ("BFU", "BFS") else If(COND[aa](x[0], x[1]), x[2], x[3]) if o == "SEL" else b1(COND[aa](x[0], x[1])) if o == "BR"
                 else OP[o](x[0], x[1] if len(x) > 1 else x[0]))
    return T[-1]
def pick(h, xs):
    r = xs[-1]
    for i in range(len(xs) - 1): r = If(h == i, xs[i], r)
    return r
class Line:
    def __init__(s, k, ops, nv, npool, br):
        n = lambda x: "%s%d" % (x, k); s.ops, s.br, s.npool = ops, br, npool
        s.op, s.a, s.b, s.c, s.d, s.aa, s.bb = [z3.BitVec(n(x), 6) for x in ("op", "a", "b", "c", "d", "aa", "bb")]; s.imm = z3.BitVec(n("imm"), 32); s.nv = nv
    def legal(s):   # operand numbers: 0..nv-1 values (0 is x0), then register constants, then (b only) the immediate
        n = s.nv + s.npool; L = [z3.ULT(s.a, n), z3.ULT(s.c, n), z3.ULT(s.d, n), z3.ULE(s.b, n)]
        if s.br: return L + [z3.ULT(s.aa, 6), z3.ULT(s.b, n), s.op == 0]
        L.append(z3.ULT(s.op, len(s.ops))); imm = s.b == n; I = s.imm
        fits = {"ADD": z3.And(I >= -8192, I <= 8191), "AND": z3.Or(z3.ULT(I, 16384), I == 0xffff, I == 0xffffff00, I == 0xffff0000), "OR": z3.ULT(I, 16384), "XOR": z3.Or(z3.ULT(I, 16384), I == 0xffffffff)}
        fits["SLT"] = fits["SLTU"] = fits["ADD"]
        for o in ("SLL", "SRL", "SRA", "ROR"): fits[o] = z3.ULT(I, 32)
        for i, o in enumerate(s.ops):
            e = s.op == i
            if o in ("BFU", "BFS"): L.append(z3.Implies(e, z3.And(z3.UGE(s.bb, 1), z3.ULT(s.bb, 32), z3.ULT(s.aa, 32), z3.ULE(s.aa + s.bb, 32), s.b == 0)))
            elif o == "SEL": L.append(z3.Implies(e, z3.And(z3.ULT(s.aa, 6), z3.Or(z3.Not(imm), z3.ULT(I, 64)))))
            elif o in UN: L.append(z3.Implies(e, s.b == 0))
            else: L.append(z3.Implies(z3.And(e, imm), fits.get(o, z3.BoolVal(False))))
        return L
    def value(s, V, pool):
        R = V + pool; a = pick(s.a, R); b = pick(s.b, R + [s.imm]); z = lambda x: z3.ZeroExt(26, x)
        if s.br: return b1(pick(s.aa, [f(a, b) for f in COND]))
        out = []
        for o in s.ops:
            if o in ("BFU", "BFS"): out.append(field(a, z(s.aa), z(s.bb), o == "BFS"))
            elif o == "SEL": out.append(If(pick(s.aa, [f(a, b) for f in COND]), pick(s.c, R), pick(s.d, R)))
            else: out.append(OP[o](a, b))
        return pick(s.op, out)
    def text(s, m, nl, pool):
        e = lambda h: m.eval(h, model_completion=True).as_long()
        def ref(i): return "#0" if i == 0 else "L%d" % (i - 1) if i <= nl else "t%d" % (i - 1 - nl) if i < s.nv else "#%x" % (pool[i - s.nv] if i < s.nv + s.npool else e(s.imm))
        if s.br: return ("BR", e(s.aa), 0, [ref(e(s.a)), ref(e(s.b))])
        o = s.ops[e(s.op)]
        if o in ("BFU", "BFS"): return (o, e(s.aa), e(s.bb), [ref(e(s.a))])
        if o == "SEL": return (o, e(s.aa), 0, [ref(e(s.a)), ref(e(s.b)), ref(e(s.c)), ref(e(s.d))])
        return (o, 0, 0, [ref(e(s.a))] + ([] if o in UN else [ref(e(s.b))]))
TMO = 20	# seconds for one expression
def solve(t):
    t0 = time.time(); masks, spec = parse(t); nl = len(masks); br = spec[-1][0] == "BR"; c0 = cost(spec); rnd = random.Random(1)
    pool = sorted({int(x[1:], 16) for l in spec for x in l[3] if x[0] == "#"} - {0}); used = {l[0] for l in spec}
    ops = [o for o in list(OP) + ["BFU", "BFS"] if o not in RARE or o in used]
    if "SEL" in used or "CZEQZ" in used or "CZNEZ" in used: ops.append("SEL")
    X = [z3.BitVec("x%d" % i, W) for i in range(nl)]; inside = [x & ~BV(m) == 0 for x, m in zip(X, masks)]; want = run(spec, X)
    ex = [[rnd.getrandbits(32) & m for m in masks] for _ in range(4)] + [[0] * nl, list(masks)]
    if br:      # an example on each side of the branch
        for v in (0, 1):
            s = z3.Solver(); s.set("timeout", 5000); s.add(inside + [want == v])
            if s.check() == z3.sat: ex.append([s.model().eval(x, model_completion=True).as_long() for x in X])
    for c in range(1, c0):
        for n in range(1, c + 1):       # n lines costing c: c - n of them are SELs
            if c != n and "SEL" not in ops: continue
            lines = [Line(k, ops, 1 + nl + k, len(pool), br and k == n - 1) for k in range(n)]; syn = z3.SolverFor("QF_BV")
            for l in lines: syn.add(l.legal())
            if "SEL" in ops:
                sel = [If(l.op == len(ops) - 1, 1, 0) if not l.br else z3.IntVal(0) for l in lines]
                if c == n: syn.add([l.op != len(ops) - 1 for l in lines if not l.br])
                elif c - n > n - br: continue
                else: syn.add(z3.PbEq([(l.op == len(ops) - 1, 1) for l in lines if not l.br], c - n))
            for k in range(n - 1): syn.add(z3.Or([z3.Or(l.a == 1 + nl + k, l.b == 1 + nl + k, l.c == 1 + nl + k, l.d == 1 + nl + k) for l in lines[k + 1:]]))
            def example(e):
                V = [BV(0)] + [BV(v) for v in e]; P = [BV(p) for p in pool]
                for l in lines: V.append(l.value(V, P))
                syn.add(V[-1] == z3.simplify(run(spec, [BV(v) for v in e])))
            for e in ex: example(e)
            while True:
                left = TMO - (time.time() - t0)
                if left < 0.2: return t, "timeout at cost %d" % c, None, time.time() - t0
                syn.set("timeout", int(1000 * left)); r = syn.check()
                if r == z3.unsat: break
                if r != z3.sat: return t, "timeout at cost %d" % c, None, time.time() - t0
                m = syn.model(); L = [l.text(m, nl, pool) for l in lines]
                v = z3.SolverFor("QF_BV"); v.set("timeout", 10000); v.add(inside + [run(L, X) != want]); r = v.check()
                if r == z3.unsat: return t, "found", L, time.time() - t0
                if r != z3.sat: return t, "proof timeout", None, time.time() - t0
                e = [v.model().eval(x, model_completion=True).as_long() for x in X]; ex.append(e); example(e)
    return t, "minimal", None, time.time() - t0
if __name__ == "__main__":
    p = argparse.ArgumentParser(description="cheaper sequences for the expressions in rvopt --cones files")
    p.add_argument("cones", nargs="+"); p.add_argument("-o", required=True, help="table for rvopt --sketch")
    p.add_argument("-n", type=int, default=150, help="how many expressions, by the work they do")
    p.add_argument("-j", type=int, default=8, help="solvers at once; each may use 2 GB"); p.add_argument("-t", type=int, default=TMO, help="seconds for one expression")
    a = p.parse_args(); TMO = a.t; w = collections.Counter()
    for f in a.cones:
        for l in open(f):
            k, fn, t = l.split(); w[t] += int(k)
    todo = [t for t, k in w.most_common(a.n)]; res = collections.Counter(); wt = collections.Counter()
    with mp.Pool(a.j, initializer=resource.setrlimit, initargs=(resource.RLIMIT_AS, (2 << 30, 2 << 30))) as pool, open(a.o, "w") as f:
        for t, r, L, s in pool.imap_unordered(solve, todo):
            k = r.split(" at")[0]; res[k] += 1; wt[k] += w[t]
            if L:
                x = ";".join("%s,%d,%d,%s" % (o, aa, bb, ",".join(v)) for o, aa, bb, v in L); f.write("%s %s\n" % (t, x)); print("%7d %4.1fs %s\n        => %s" % (w[t], s, t, x))
            elif r != "minimal": print("%7d %s: %s" % (w[t], r, t[:150]))
    print("expressions:", dict(res), "weighted by runs:", dict(wt))
