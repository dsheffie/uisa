/* 68k code to IR.  The registers take the places the RISC-V ABI gives theirs, so that everything
 * after this file sees one calling convention:
 *
 *   d0 a0 d1 a1    x10-x13  clobbered by calls; d0, a0 and d1 carry results
 *   d2-d7 a2-a6    x8 x9 x18-x26  kept by calls
 *   a7             x2       in a callee it points at the return address's word, which stays empty:
 *                           the address itself is in x1, as for any uisa call
 *
 * The condition codes are values like any other, made only when something reads them: each block
 * remembers what set them last, and compares and branches use that directly. */
#include <cassert>
#include <cstring>
#include "ir.hh"

enum kind_t {
  MOVE, MOVEA, MOVEQ, MOVEM, LEA, PEA, CLR, TST, ADDI, SUBI, CMPI, ADDA, SUBA, CMPA, ADDXD, SUBXD, NEG, NEGX, NOT,
  ANDI, ORI, EORI, EXT, EXTB, SWAP, EXG, MULW, MULL, DIVW, DIVL, SHIFT, BIT, BITF, SCC, DBCC, BCC, BSR, JSR, JMPM, RTS,
  LINK, UNLK, NOPK, BKPT, BAD
};
enum {DREG, AREG, IND, POST, PRE, DISP, INDEX, ABS, PCREL, IMM, NOEA};

struct ea_t {
  int m = NOEA, r = 0;
  int32_t d = 0;				/* displacement, address or immediate */
  int xn = -1, sc = 0;			/* index register 0-15, log2 scale */
  bool xw = false, nobase = false;
  int ind = 0;				/* 1: memory indirect, indexed before; 2: after */
  int32_t od = 0;
  uint32_t at = 0;			/* where d is in the code, for its relocation */
};

struct in68_t {
  kind_t k = BAD;
  int sz = 4, aux = 0, cc = 0;
  bool sgn = false, tomem = false;
  ea_t s, d;
  uint32_t w2 = 0, t = 0, len = 2;	/* second word; branch target */
};

struct dec68_t {
  const prog_t &p;
  uint32_t pc, at;
  dec68_t(const prog_t &p, uint32_t pc) : p(p), pc(pc), at(pc) {}
  uint32_t u16() {
    at += 2;
    return p.mem[at - 2] << 8 | p.mem[at - 1];
  }
  uint32_t u32() {
    const uint32_t h = u16();
    return h << 16 | u16();
  }
  ea_t ea(int m, int r, int sz) {
    ea_t e;
    e.r = r + (m == 1 or (m > 1 and m < 7) ? 8 : 0);
    const uint32_t base = at;
    if(m < 5) {
      static const int mm[] = {DREG, AREG, IND, POST, PRE};
      e.m = mm[m];
    }
    else if(m == 5) {
      e.m = DISP;
      e.d = static_cast<int16_t>(u16());
    }
    else if(m == 6 or (m == 7 and r == 3)) {
      e.m = INDEX;
      const uint32_t x = u16();
      e.xn = x >> 12;
      e.xw = not(x & 0x800);
      e.sc = (x >> 9) & 3;
      if(x & 0x100) {
        e.nobase = x & 0x80;
        if(x & 0x40) {
          e.xn = -1;
        }
        const int bs = (x >> 4) & 3, is = x & 7;
        e.at = at;
        e.d = bs == 3 ? u32() : bs == 2 ? static_cast<int16_t>(u16()) : 0;
        e.ind = is == 0 ? 0 : is < 4 ? 1 : 2;
        e.od = (is & 3) == 3 ? u32() : (is & 3) == 2 ? static_cast<int16_t>(u16()) : 0;
      }
      else {
        e.d = static_cast<int8_t>(x);
      }
      if(m == 7) {
        e.d += e.nobase ? 0 : base;
        e.nobase = true;
      }
    }
    else if(r == 0) {
      e.m = ABS;
      e.d = static_cast<int16_t>(u16());
    }
    else if(r == 1) {
      e.m = ABS;
      e.at = at;
      e.d = u32();
    }
    else if(r == 2) {
      e.m = PCREL;
      e.d = base + static_cast<int16_t>(u16());
    }
    else if(r == 4) {
      e.m = IMM;
      e.at = at;
      e.d = sz == 4 ? u32() : sz == 2 ? static_cast<int16_t>(u16()) : static_cast<int8_t>(u16());
    }
    return e;
  }
  static ea_t reg(int r) {
    ea_t e;
    e.m = r < 8 ? DREG : AREG;
    e.r = r;
    return e;
  }
  static ea_t imm(int32_t v) {
    ea_t e;
    e.m = IMM;
    e.d = v;
    return e;
  }
  in68_t decode();
};

in68_t dec68_t::decode() {
  in68_t i;
  const uint32_t w = u16();
  const int m = (w >> 3) & 7, r = w & 7, h = (w >> 9) & 7, opm = (w >> 6) & 7;
  static const int sizes[] = {1, 2, 4, 0};
  const int ss = sizes[opm & 3];
  auto two = [&](kind_t k, int sz) {		/* <ea>,Dn or Dn,<ea> */
    i.k = k;
    i.sz = sz;
    if(opm & 4) {
      i.s = reg(h);
      i.d = ea(m, r, sz);
    }
    else {
      i.s = ea(m, r, sz);
      i.d = reg(h);
    }
  };
  switch(w >> 12)
    {
    case 0: {
      static const kind_t ks[] = {ORI, ANDI, SUBI, ADDI, BAD, EORI, CMPI, BAD};
      if((w & 0x100) or h == 4) {
        if((w & 0x100) and m == 1) {		/* MOVEP */
          break;
        }
        i.k = BIT;
        i.aux = opm & 3;
        i.s = w & 0x100 ? reg(h) : imm(u16());
        i.sz = m == 0 ? 4 : 1;
        i.d = ea(m, r, 1);
      }
      else if(ss and not(m == 7 and r == 4)) {
        i.k = ks[h];
        i.sz = ss;
        i.s = ea(7, 4, ss);
        i.d = ea(m, r, ss);
      }
      break;
    }
    case 1: case 2: case 3:
      i.sz = (w >> 12) == 1 ? 1 : (w >> 12) == 2 ? 4 : 2;
      i.s = ea(m, r, i.sz);
      i.d = ea(opm, h, i.sz);
      i.k = opm == 1 ? MOVEA : MOVE;
      break;
    case 4:
      if(w == 0x4e71) {
        i.k = NOPK;
      }
      else if(w == 0x4e75) {
        i.k = RTS;
      }
      else if((w & 0xfff8) == 0x4848) {
        i.k = BKPT;
      }
      else if((w & 0xfff8) == 0x4e50 or (w & 0xfff8) == 0x4808) {
        i.k = LINK;
        i.s = imm(w & 0x200 ? static_cast<int16_t>(u16()) : u32());
        i.d = reg(8 + r);
      }
      else if((w & 0xfff8) == 0x4e58) {
        i.k = UNLK;
        i.d = reg(8 + r);
      }
      else if((w & 0xffc0) == 0x4e80 or (w & 0xffc0) == 0x4ec0) {
        i.k = w & 0x40 ? JMPM : JSR;
        i.s = ea(m, r, 4);
      }
      else if((w & 0xf1c0) == 0x41c0) {
        i.k = (w & 0xfff8) == 0x49c0 ? EXTB : LEA;
        i.s = i.k == EXTB ? i.s : ea(m, r, 4);
        i.d = reg(i.k == EXTB ? r : 8 + h);
      }
      else if((w & 0xfff8) == 0x4840) {
        i.k = SWAP;
        i.d = reg(r);
      }
      else if((w & 0xffc0) == 0x4840) {
        i.k = PEA;
        i.s = ea(m, r, 4);
      }
      else if((w & 0xffb8) == 0x4880) {
        i.k = EXT;
        i.sz = w & 0x40 ? 4 : 2;
        i.d = reg(r);
      }
      else if((w & 0xfb80) == 0x4880) {
        i.k = MOVEM;
        i.sz = w & 0x40 ? 4 : 2;
        i.w2 = u16();
        i.tomem = not(w & 0x400);
        i.d = ea(m, r, i.sz);
      }
      else if((w & 0xff80) == 0x4c00) {
        i.w2 = u16();
        i.k = w & 0x40 ? DIVL : MULL;
        i.sgn = i.w2 & 0x800;
        i.s = ea(m, r, 4);
      }
      else if(ss and not(w & 0x100) and (h <= 3 or h == 5)) {
        static const kind_t ks[] = {NEGX, CLR, NEG, NOT, BAD, TST};
        i.k = ks[h];
        i.sz = ss;
        i.d = ea(m, r, ss);
      }
      break;
    case 5:
      i.cc = (w >> 8) & 15;
      if(ss) {
        const int q = h ? h : 8;
        i.sz = ss;
        i.s = imm(q);
        i.d = ea(m, r, ss);
        i.k = m == 1 ? (w & 0x100 ? SUBA : ADDA) : w & 0x100 ? SUBI : ADDI;
        i.sz = m == 1 ? 4 : ss;
      }
      else if(m == 1) {
        i.k = DBCC;
        i.d = reg(r);
        i.t = at + static_cast<int16_t>(u16());
      }
      else if(not(m == 7 and r > 1)) {
        i.k = SCC;
        i.sz = 1;
        i.d = ea(m, r, 1);
      }
      break;
    case 6: {
      const uint32_t base = at;
      const int8_t b = w;
      i.cc = (w >> 8) & 15;
      i.t = base + (b == 0 ? static_cast<int16_t>(u16()) : b == -1 ? static_cast<int32_t>(u32()) : b);
      i.k = i.cc == 1 ? BSR : BCC;
      break;
    }
    case 7:
      i.k = MOVEQ;
      i.s = imm(static_cast<int8_t>(w));
      i.d = reg(h);
      break;
    case 8: case 12:
      if((opm & 3) == 3) {
        i.k = (w >> 12) == 8 ? DIVW : MULW;
        i.sgn = opm == 7;
        i.s = ea(m, r, 2);
        i.d = reg(h);
      }
      else if((opm & 4) and m < 2) {
        if((w >> 12) == 12 and (opm == 5 or (opm == 6 and m == 1))) {
          i.k = EXG;
          i.s = reg(h + (opm == 5 and m == 1 ? 8 : 0));
          i.d = reg(r + (m == 1 ? 8 : 0));
        }
      }
      else {
        two((w >> 12) == 8 ? ORI : ANDI, ss);
      }
      break;
    case 9: case 13: case 11: {
      const int l = w >> 12;
      if((opm & 3) == 3) {
        i.k = l == 9 ? SUBA : l == 13 ? ADDA : CMPA;
        i.sz = opm == 7 ? 4 : 2;
        i.s = ea(m, r, i.sz);
        i.d = reg(8 + h);
      }
      else if(l == 11 and (opm & 4)) {
        if(m == 1) {				/* CMPM */
          i.k = CMPI;
          i.sz = ss;
          i.s = ea(3, r, ss);
          i.d = ea(3, h, ss);
        }
        else {
          two(EORI, ss);
        }
      }
      else if((opm & 4) and m < 2) {
        if(m == 0) {
          i.k = l == 9 ? SUBXD : ADDXD;
          i.sz = ss;
          i.s = reg(r);
          i.d = reg(h);
        }
      }
      else {
        two(l == 9 ? SUBI : l == 13 ? ADDI : CMPI, ss);
      }
      break;
    }
    case 14:
      if((opm & 3) != 3) {
        i.k = SHIFT;
        i.sz = ss;
        i.aux = ((w >> 3) & 3) * 2 + (opm >> 2);	/* as/ls/rox/ro, right/left */
        i.s = w & 0x20 ? reg(h) : imm(h ? h : 8);
        i.d = reg(r);
      }
      else if(w & 0x800) {
        i.k = BITF;
        i.aux = (w >> 8) & 7;
        i.w2 = u16();
        i.d = ea(m, r, 4);
      }
      else {
        i.k = SHIFT;
        i.sz = 2;
        i.aux = h * 2 + (opm >> 2);
        i.s = imm(1);
        i.d = ea(m, r, 2);
      }
      if(i.k == SHIFT and (i.aux >> 1) == 2) {	/* ROXd */
        i.k = BAD;
      }
      break;
    default: break;
    }
  i.len = at - pc;
  return i;
}

static const int place[16] = {10, 12, 8, 9, 18, 19, 20, 21, 11, 13, 22, 23, 24, 25, 26, 2};	/* d0-d7 a0-a7 */
enum {X = 16, N, Z, V, C, NVARS};
static const int SPR = 15;

/* what the condition codes describe */
struct cc_t {
  enum {NONE, LOGIC, SUBF, ADDF, GEN} k = NONE;
  ins_t *a = nullptr, *b = nullptr, *r = nullptr;	/* sign-extended from sz: r = a - b, or a + b */
  ins_t *f[4] = {nullptr, nullptr, nullptr, nullptr};	/* GEN: N Z V C, each 0 or 1 */
  int sz = 4;
};

/* where a7 is, from the function's start, and a6 if it holds a frame pointer */
struct depth_t {
  static const int UNKNOWN = 1 << 30;
  int sp = 0, fp = UNKNOWN;
  bool operator<(const depth_t &o) const { return sp != o.sp ? sp < o.sp : fp < o.fp; }
  void step(const in68_t &i) {
    auto up = [&](int n) { sp += sp == UNKNOWN ? 0 : n; };
    auto ea = [&](const ea_t &e, int n) {
      if(e.r == 15 and (e.m == POST or e.m == PRE)) {
        up(e.m == POST ? n : -n);
      }
    };
    if(i.k == MOVEM) {
      ea(i.d, i.sz * __builtin_popcount(i.w2));
      if(not(i.tomem) and (i.w2 & 0x4000)) {
        fp = UNKNOWN;
      }
      return;
    }
    ea(i.s, std::max(i.sz, 2));
    ea(i.d, std::max(i.sz, 2));
    if(i.k == PEA) {
      up(-4);
    }
    else if(i.k == LINK) {
      up(-4);
      fp = i.d.r == 14 ? sp : UNKNOWN;
      up(i.s.d);
    }
    else if(i.k == UNLK) {
      sp = i.d.r == 14 and fp != UNKNOWN ? fp + 4 : UNKNOWN;
      fp = UNKNOWN;
    }
    else if(i.d.m == AREG and i.d.r == 15 and i.k != CMPA) {
      const bool lea = i.k == LEA and i.s.r == 15 and i.s.m == DISP;
      if((i.k == ADDA or i.k == SUBA) and i.s.m == IMM) {
        up(i.k == ADDA ? i.s.d : -i.s.d);
      }
      else if(lea) {
        up(i.s.d);
      }
      else {
        sp = UNKNOWN;
      }
    }
    else if(i.d.m == AREG and i.d.r == 14 and i.k != CMPA) {
      fp = UNKNOWN;
    }
  }
};

struct bb_t {
  depth_t d0, d1;				/* at its start and end */
  blk_t *b = nullptr;
  uint32_t lo = 0;
  std::vector<std::pair<uint32_t, in68_t>> in;
  std::vector<uint32_t> succs;
  std::vector<bb_t*> preds;
  ins_t *cur[NVARS] = {nullptr};
  cc_t cc;
  bool done = false;
};

/* the function a call or jump goes to, if the code says; 0 if not */
static uint32_t goes_to(const in68_t &i) {
  return i.k == BSR or i.k == BCC ? i.t : (i.k == JSR or i.k == JMPM) and (i.s.m == ABS or i.s.m == PCREL) ? i.s.d : 0;
}

struct lift68_t {
  prog_t &p;
  fn_t *f;
  uint32_t hi;
  std::map<uint32_t, bb_t*> bbs;		/* by address; more copies of a block, and ones with no address, have keys above */
  std::map<std::pair<uint32_t, depth_t>, uint32_t> keys;	/* a block for each stack depth it's reached with */
  uint32_t key(uint32_t a, const depth_t &d) const {
    auto q = keys.find({a, d});
    return q == keys.end() ? a : q->second;
  }
  bb_t *c = nullptr;
  bool late = false;				/* the block has its terminator already */
  uint32_t pc = 0;
  std::vector<std::pair<bb_t*, int>> open;	/* phis to fill in */
  std::map<uint32_t, std::vector<uint32_t>> tabs;	/* jump through a table: where to, by index */
  std::vector<bb_t*> more;			/* blocks of compares such a jump became */
  std::map<std::pair<bb_t*, int>, ins_t*> phis;
  lift68_t(prog_t &p, fn_t *f, uint32_t hi) : p(p), f(f), hi(hi) {}

  ins_t *add(ins_t *i) {
    i->blk = c->b;
    i->pc = pc;
    c->b->ins.insert(late ? c->b->ins.end() - 1 : c->b->ins.end(), i);
    return i;
  }
  ins_t *k(uint32_t v) { return add(new ins_t(CONST, {}, v)); }
  ins_t *op(op_t o, ins_t *a) { return add(new ins_t(o, {a})); }
  ins_t *op(op_t o, ins_t *a, ins_t *b) { return add(new ins_t(o, {a, b})); }
  ins_t *op(op_t o, ins_t *a, uint32_t b) { return op(o, a, k(b)); }
  ins_t *sel(int cond, ins_t *a, ins_t *b, ins_t *t, ins_t *e) {
    ins_t *i = new ins_t(SEL, {a, b, t, e});
    i->aa = cond;
    return add(i);
  }
  ins_t *field(op_t o, ins_t *a, int lo, int n) {
    ins_t *i = new ins_t(o, {a});
    i->aa = lo;
    i->bb = n;
    return add(i);
  }
  ins_t *isz(ins_t *a) { return op(SLTU, a, 1); }
  ins_t *isneg(ins_t *a) { return op(SRL, a, 31); }
  ins_t *sx(ins_t *a, int sz) { return sz == 4 ? a : op(sz == 1 ? SEXT8 : SEXT16, a); }
  ins_t *zx(ins_t *a, int sz) { return sz == 4 ? a : field(BFU, a, 0, 8 * sz); }

  /* ---- variables ---- */
  ins_t *get(int v) {
    if(v >= N and c->cc.k != cc_t::NONE) {
      return flag(v - N);
    }
    if(c->cur[v] == nullptr) {
      c->cur[v] = start(c, v);
    }
    return c->cur[v];
  }
  ins_t *start(bb_t *b, int v) {		/* its value at the start of a block */
    ins_t *&q = phis[{b, v}];
    if(q == nullptr) {
      q = new ins_t(PHI);
      q->blk = b->b;
      b->b->ins.insert(b->b->ins.begin(), q);
      open.push_back({b, v});
    }
    return q;
  }
  void set(int v, ins_t *x) { c->cur[v] = x; }

  /* ---- condition codes ---- */
  ins_t *flag(int n) {				/* 0..3: N Z V C */
    cc_t &q = c->cc;
    if(q.f[n]) {
      return q.f[n];
    }
    const int sh = 32 - 8 * q.sz;
    auto up = [&](ins_t *x) { return sh ? op(SLL, x, sh) : x; };
    ins_t *o = nullptr;
    if(n == 0) {
      o = isneg(q.r);
    }
    else if(n == 1) {
      o = isz(q.r);
    }
    else if(q.k == cc_t::LOGIC) {
      o = k(0);
    }
    else if(n == 3) {
      o = q.k == cc_t::SUBF ? op(SLTU, q.a, q.b) : op(SLTU, up(q.r), up(q.a));
    }
    else if(q.k == cc_t::SUBF) {
      o = isneg(op(AND, op(XOR, q.a, q.b), op(XOR, q.a, q.r)));
    }
    else {
      o = isneg(op(AND, op(XOR, q.r, q.a), op(XOR, q.r, q.b)));
    }
    return q.f[n] = o;
  }
  void logic(ins_t *r) {
    c->cc = cc_t();
    c->cc.k = cc_t::LOGIC;
    c->cc.r = r;
  }
  void arith(bool sub, ins_t *a, ins_t *b, ins_t *r, int sz, bool x) {
    c->cc = cc_t();
    c->cc.k = sub ? cc_t::SUBF : cc_t::ADDF;
    c->cc.a = a;
    c->cc.b = b;
    c->cc.r = r;
    c->cc.sz = sz;
    if(x) {
      set(X, flag(3));
    }
  }
  void flags(ins_t *n, ins_t *z, ins_t *v, ins_t *cy) {
    c->cc = cc_t();
    c->cc.k = cc_t::GEN;
    c->cc.f[0] = n;
    c->cc.f[1] = z;
    c->cc.f[2] = v;
    c->cc.f[3] = cy;
  }
  struct test_t { int cond; ins_t *a, *b; };
  test_t test(int cc) {
    const bool inv = cc & 1;
    auto yes = [&](int cond, ins_t *a, ins_t *b) { return test_t{cond ^ static_cast<int>(inv), a, b}; };	/* conditions pair up */
    const cc_t &q = c->cc;
    const int c2 = cc >> 1;			/* T HI CC NE VC PL GE GT, each with its opposite */
    if(c2 == 0) {
      return yes(EQ, k(0), k(0));
    }
    if(q.k == cc_t::SUBF or q.k == cc_t::LOGIC) {
      const bool l = q.k == cc_t::LOGIC;
      ins_t *a = l ? q.r : q.a, *b = l ? k(0) : q.b;
      switch(c2)
        {
        case 1: return yes(LTU, b, a);
        case 2: return yes(GEU, a, b);
        case 3: return yes(NE, a, b);
        case 5: return yes(GE, q.r, k(0));
        case 6: return yes(GE, a, b);
        case 7: return yes(LT, b, a);
        default: break;
        }
    }
    if(c2 == 3 and q.r) {
      return yes(NE, q.r, k(0));
    }
    if(c2 == 5 and q.r) {
      return yes(GE, q.r, k(0));
    }
    switch(c2)
      {
      case 1: return yes(EQ, op(OR, get(C), get(Z)), k(0));
      case 2: return yes(EQ, get(C), k(0));
      case 3: return yes(EQ, get(Z), k(0));
      case 4: return yes(EQ, get(V), k(0));
      case 5: return yes(EQ, get(N), k(0));
      case 6: return yes(EQ, op(XOR, get(N), get(V)), k(0));
      default: return yes(EQ, op(OR, get(Z), op(XOR, get(N), get(V))), k(0));
      }
  }

  /* ---- operands ---- */
  ins_t *konst(uint32_t v, uint32_t at) {
    auto r = p.code_lo.find(at);
    return at and r != p.code_lo.end() and r->second == v ? add(new ins_t(FADDR, {}, v)) : k(v);
  }
  struct loc_t { ins_t *base = nullptr; int32_t d = 0; };
  int pieces(int sz) const {
    auto q = p.split.find(pc);
    return q == p.split.end() ? sz : std::min(sz, q->second);
  }
  ins_t *load(const loc_t &l, int sz, bool sgn) {
    const int n = pieces(sz);
    if(n < sz) {
      ins_t *v = nullptr;
      for(int o = 0; o < sz; o += n) {
        ins_t *i = new ins_t(LOAD, {l.base}, l.d + o);
        i->aa = n == 2 ? M16U : o == 0 and sz == 2 and sgn ? M8S : M8U;
        add(i);
        v = v ? op(OR, op(SLL, v, 8 * n), i) : i;
      }
      return v;
    }
    ins_t *i = new ins_t(LOAD, {l.base}, l.d);
    i->aa = sz == 4 ? M32 : sz == 2 ? (sgn ? M16S : M16U) : sgn ? M8S : M8U;
    return add(i);
  }
  void store(const loc_t &l, int sz, ins_t *v) {
    const int n = pieces(sz);
    if(n < sz) {
      for(int o = 0; o < sz; o += n) {
        const int sh = 8 * (sz - n - o);
        ins_t *i = new ins_t(STORE, {l.base, sh ? op(SRL, v, sh) : v}, l.d + o);
        i->aa = n == 2 ? M16U : M8U;
        add(i);
      }
      return;
    }
    ins_t *i = new ins_t(STORE, {l.base, v}, l.d);
    i->aa = sz == 4 ? M32 : sz == 2 ? M16U : M8U;
    add(i);
  }
  loc_t fit(ins_t *b, int32_t d) {
    if(d >= -2048 and d < 2032) {
      return {b, d};
    }
    return {op(ADD, b, d), 0};
  }
  loc_t where(const ea_t &e, int sz) {
    const int step = sz == 1 and e.r == 8 + 7 ? 2 : sz;
    ins_t *x = nullptr;
    switch(e.m)
      {
      case IND: return {get(e.r), 0};
      case POST:
        x = get(e.r);
        set(e.r, op(ADD, x, step));
        return {x, 0};
      case PRE:
        x = op(ADD, get(e.r), -step);
        set(e.r, x);
        return {x, 0};
      case DISP: return fit(get(e.r), e.d);
      case INDEX: {
        ins_t *n = e.xn < 0 ? nullptr : e.xw ? op(SEXT16, get(e.xn)) : get(e.xn);
        static const op_t sh[] = {ADD, SH1, SH2, SH3};
        ins_t *b = e.nobase ? konst(e.d, e.at) : get(e.r);
        const int32_t d = e.nobase ? 0 : e.d;
        if(n and e.ind != 2) {
          b = op(sh[e.sc], b, n);
        }
        loc_t l = fit(b, d);
        if(e.ind) {
          b = load(l, 4, false);
          if(n and e.ind == 2) {
            b = op(sh[e.sc], b, n);
          }
          l = fit(b, e.od);
        }
        return l;
      }
      default: {
        ins_t *b = e.m == PCREL and p.funcs.count(e.d) ? add(new ins_t(FADDR, {}, static_cast<uint32_t>(e.d))) : konst(e.d, e.at);
        return {b, 0};
      }
      }
  }
  ins_t *address(const ea_t &e) {
    const loc_t l = where(e, 4);
    return l.d ? op(ADD, l.base, l.d) : l.base;
  }
  /* a source operand, sign-extended unless the caller only wants its low part */
  ins_t *value(const ea_t &e, int sz, bool sgn = true) {
    if(e.m == DREG or e.m == AREG) {
      return sgn ? sx(get(e.r), sz) : get(e.r);
    }
    if(e.m == IMM) {
      return konst(e.d, e.at);
    }
    return load(where(e, sz), sz, sgn);
  }
  void put(int r, int sz, ins_t *v) { set(r, sz == 4 ? v : op(sz == 1 ? MRG8 : MRG16, get(r), v)); }
  /* read, change, write */
  void update(const ea_t &e, int sz, const std::function<ins_t*(ins_t*)> &fn) {
    if(e.m == DREG) {
      put(e.r, sz, fn(sx(get(e.r), sz)));
      return;
    }
    const loc_t l = where(e, sz);
    store(l, sz, fn(load(l, sz, true)));
  }
  void write(const ea_t &e, int sz, ins_t *v) {
    if(e.m == DREG) {
      put(e.r, sz, v);
    }
    else {
      store(where(e, sz), sz, v);
    }
  }
  void push(ins_t *v) {
    set(SPR, op(ADD, get(SPR), -4));
    store({get(SPR), 0}, 4, v);
  }

  /* ---- control ---- */
  void end(ins_t *t) { add(t); }
  void call(ins_t *target, uint32_t addr, bool tail) {
    ins_t *und = add(new ins_t(UNDEF));
    std::vector<ins_t*> s = {get(0), get(8), get(1), get(9), und, und, und, und};
    s.push_back(tail ? get(SPR) : op(ADD, get(SPR), -4));
    if(target) {
      s.push_back(target);
    }
    ins_t *q = add(new ins_t(CALL, s, addr));
    set(0, add(new ins_t(PROJ, {q}, 10)));
    set(8, add(new ins_t(PROJ, {q}, 11)));
    set(1, add(new ins_t(PROJ, {q}, 12)));
    set(9, und);
    set(X, und);
    flags(und, und, und, und);
  }
  void ret() {
    std::vector<ins_t*> s = {get(0), get(8), get(1), start_reg(1), get(SPR)};
    for(int r : {2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14}) {
      s.push_back(get(r));
    }
    s.push_back(start_reg(27));
    end(new ins_t(RET, s));
  }
  ins_t *start_reg(int n) {
    ins_t *&q = f->params[n];
    if(q == nullptr) {
      q = new ins_t(PARAM, {}, n);
      q->blk = f->entry();
      f->entry()->ins.insert(f->entry()->ins.begin(), q);
    }
    return q;
  }
  void stop(const char *why) {		/* fine as long as it never runs */
    if(g_opt.verbose) {
      printf("  %s: %x: %s\n", f->name.c_str(), pc, why);
    }
    ins_t *u = add(new ins_t(UNDEF));
    end(new ins_t(HALT, {u, u, u}, 1));
  }
  void branch(const test_t &t, uint32_t yes, uint32_t no) {
    ins_t *i = new ins_t(BR, {t.a, t.b});
    i->aa = t.cond;
    end(i);
    c->succs = {key(yes, c->d1), key(no, c->d1)};
  }

  void shift(const in68_t &i);
  void bitfield(const in68_t &i);
  void divide(const in68_t &i);
  void movem(const in68_t &i);
  void insn(const in68_t &i);
  bool dead_end(const in68_t &i) const { return (i.k == BSR or i.k == JSR) and p.funcs.count(goes_to(i)) and not(p.returns.count(goes_to(i))); }
  bool inside(uint32_t a) const { return a >= f->addr and a < hi; }
  void leave(uint32_t t);			/* a jump to another function */
  void go();
};

void lift68_t::leave(uint32_t t) {
  if(p.funcs.count(t)) {
    call(nullptr, t, true);
    ret();
  }
  else {
    stop("jump into the middle of something");
  }
}

void lift68_t::shift(const in68_t &i) {
  const int sz = i.sz, bits = 8 * sz;
  const bool left = i.aux & 1, arith = (i.aux >> 1) == 0, rot = (i.aux >> 1) == 3;
  ins_t *n = i.s.m == IMM ? nullptr : field(BFU, get(i.s.r), 0, 6);
  const int q = i.s.d;
  update(i.d, sz, [&](ins_t *a) {
      ins_t *u = zx(a, sz), *r, *cy;
      if(rot) {
        ins_t *m = n ? op(AND, n, bits - 1) : nullptr;
        const int w = q & (bits - 1);
        if(sz == 4) {
          r = n ? op(left ? ROL : ROR, a, n) : op(ROR, a, left ? (32 - w) & 31 : w);
        }
        else {
          ins_t *l, *h;
          if(n) {
            ins_t *o = op(SUB, k(bits), m);
            l = op(SLL, u, left ? m : o);
            h = op(SRL, u, left ? o : m);
          }
          else {
            l = op(SLL, u, left ? w : (bits - w) & 31);
            h = op(SRL, u, left ? (bits - w) & 31 : w);
          }
          r = sx(op(OR, l, h), sz);
        }
        cy = left ? op(AND, r, 1) : isneg(r);
        cy = n ? sel(EQ, n, k(0), k(0), cy) : cy;
        flags(isneg(r), isz(r), k(0), cy);
        return r;
      }
      ins_t *v = k(0);
      if(n == nullptr) {
        r = sx(op(left ? SLL : arith ? SRA : SRL, left ? a : arith ? a : u, q), sz);
        cy = left ? (q <= bits ? field(BFU, a, bits - q, 1) : k(0)) : q <= bits ? field(BFU, a, q - 1, 1) : arith ? isneg(a) : k(0);
        if(left and arith) {			/* the sign changed on the way */
          ins_t *top = op(SRA, a, std::max(0, bits - 1 - q));
          v = op(SLTU, k(1), op(ADD, top, 1));
        }
        set(X, cy);
      }
      else {
        ins_t *big = op(SLTU, n, 32);		/* 0: everything shifted out */
        if(not(left) and arith) {
          r = op(SRA, a, op(MINU, n, 31));
          cy = op(AND, op(SRA, a, op(MINU, op(ADD, n, -1), 31)), 1);
        }
        else {
          r = sx(sel(NE, big, k(0), op(left ? SLL : SRL, left ? a : u, n), k(0)), sz);
          ins_t *m = left ? op(SUB, k(bits), n) : op(ADD, n, -1);
          cy = sel(LTU, m, k(32), op(AND, op(SRL, u, m), 1), k(0));
        }
        if(left and arith) {
          ins_t *back = sel(NE, big, k(0), op(SRA, r, n), k(0));
          v = op(SLTU, k(0), op(XOR, back, a));
        }
        set(X, sel(EQ, n, k(0), get(X), cy));
        cy = sel(EQ, n, k(0), k(0), cy);
      }
      flags(isneg(r), isz(r), v, cy);
      c->cc.r = r;
      return r;
    });
}

void lift68_t::bitfield(const in68_t &i) {
  const int off = (i.w2 >> 6) & 31, n = ((i.w2 - 1) & 31) + 1, dn = (i.w2 >> 12) & 7;
  if((i.w2 & 0x820) or i.aux == 5 or (i.d.m == DREG and off + n > 32)) {	/* not constant, BFFFO, or around the end */
    stop("bit field");
    return;
  }
  const int lo = i.d.m == DREG ? 32 - off - n : 0;
  ins_t *w = nullptr;				/* the field in the low bits of w, from bit at */
  loc_t l;
  int at = lo, n0 = off / 8, nb = (off % 8 + n + 7) / 8;
  if(i.d.m == DREG) {
    w = get(i.d.r);
  }
  else {
    l = where(i.d, 1);
    l = fit(l.base, l.d + n0);
    at = 8 * nb - off % 8 - n;
    if(nb > 4) {
      stop("bit field over five bytes");
      return;
    }
    for(int b = 0; b < nb; b++) {
      ins_t *x = load({l.base, l.d + b}, 1, false);
      w = w ? op(OR, op(SLL, w, 8), x) : x;
    }
  }
  ins_t *s = n == 32 ? w : field(BFS, w, at, n);
  const uint32_t mask = (n == 32 ? ~0U : (1U << n) - 1) << at;
  ins_t *nw = nullptr;
  switch(i.aux)
    {
    case 0: break;
    case 1: set(dn, n == 32 ? w : field(BFU, w, at, n)); break;
    case 2: nw = op(XOR, w, mask); break;
    case 3: set(dn, s); break;
    case 4: nw = op(AND, w, ~mask); break;
    case 6: nw = op(OR, w, mask); break;
    default: {
      ins_t *v = get(dn);
      s = n == 32 ? v : field(BFS, v, 0, n);
      nw = op(OR, op(AND, w, ~mask), op(AND, at ? op(SLL, v, at) : v, mask));
      break;
    }
    }
  if(nw and i.d.m == DREG) {
    set(i.d.r, nw);
  }
  else if(nw) {
    for(int b = 0; b < nb; b++) {
      const int sh = 8 * (nb - 1 - b);
      store({l.base, l.d + b}, 1, sh ? op(SRL, nw, sh) : nw);
    }
  }
  logic(s);
}

void lift68_t::divide(const in68_t &i) {		/* dividing by zero doesn't trap */
  if(i.k == DIVW) {
    ins_t *a = get(i.d.r), *b = value(i.s, 2);
    b = i.sgn ? b : zx(b, 2);
    ins_t *q = op(i.sgn ? DIV : DIVU, a, b), *r = op(i.sgn ? REM : REMU, a, b);
    ins_t *fits = i.sgn ? sx(q, 2) : zx(q, 2), *all = op(MRG16, op(SLL, r, 16), q);
    set(i.d.r, sel(EQ, q, fits, all, a));
    ins_t *s = sx(q, 2);
    flags(isneg(s), isz(s), op(SLTU, k(0), op(XOR, q, fits)), k(0));
    return;
  }
  const int dq = (i.w2 >> 12) & 7, dr = i.w2 & 7;
  if(i.w2 & 0x400) {
    stop("64-bit dividend");
    return;
  }
  ins_t *a = get(dq), *b = value(i.s, 4), *q = op(i.sgn ? DIV : DIVU, a, b);
  ins_t *over = i.sgn ? op(OR, op(XOR, a, 0x80000000U), op(XOR, b, ~0U)) : nullptr;	/* 0: overflow, nothing changes */
  if(dr != dq) {
    ins_t *r = op(i.sgn ? REM : REMU, a, b);
    set(dr, over ? sel(NE, over, k(0), r, get(dr)) : r);
  }
  set(dq, q);
  flags(isneg(q), isz(q), over ? isz(over) : k(0), k(0));
  c->cc.r = q;
}

void lift68_t::movem(const in68_t &i) {
  const int sz = i.sz;
  if(i.d.m == PRE) {				/* the mask is the other way round */
    ins_t *b = get(i.d.r);
    int n = 0;
    std::vector<std::pair<int, ins_t*>> v;
    for(int r = 15; r >= 0; r--) {
      if((i.w2 >> (15 - r)) & 1) {
        n += sz;
        v.push_back({n, get(r)});		/* the base itself goes out as it was, less one step */
        if(r == i.d.r) {
          v.back().second = op(ADD, b, -sz);
        }
      }
    }
    b = op(ADD, b, -n);
    for(auto &x : v) {
      store({b, n - x.first}, sz, x.second);
    }
    set(i.d.r, b);
    return;
  }
  loc_t l = i.d.m == POST ? loc_t{get(i.d.r), 0} : where(i.d, sz);
  int n = 0;
  std::vector<std::pair<int, ins_t*>> got;
  for(int r = 0; r < 16; r++) {
    if((i.w2 >> r) & 1) {
      if(i.tomem) {
        store({l.base, l.d + n}, sz, get(r));
      }
      else {
        got.push_back({r, load({l.base, l.d + n}, sz, true)});
      }
      n += sz;
    }
  }
  for(auto &x : got) {
    set(x.first, x.second);
  }
  if(i.d.m == POST) {
    set(i.d.r, op(ADD, l.base, n));
  }
}

void lift68_t::insn(const in68_t &i) {
  const int sz = i.sz;
  switch(i.k)
    {
    case MOVE: {
      ins_t *v = value(i.s, sz);
      write(i.d, sz, v);
      logic(v);
      break;
    }
    case MOVEA: set(i.d.r, value(i.s, sz)); break;
    case MOVEQ: set(i.d.r, k(i.s.d)); logic(get(i.d.r)); break;
    case MOVEM: movem(i); break;
    case LEA: set(i.d.r, address(i.s)); break;
    case PEA: push(address(i.s)); break;
    case CLR: {
      ins_t *z = k(0);
      write(i.d, sz, z);
      logic(z);
      break;
    }
    case TST: logic(value(i.d, sz)); break;
    case ADDI: case SUBI: {
      const bool sub = i.k == SUBI;
      ins_t *b = value(i.s, sz);
      update(i.d, sz, [&](ins_t *a) {
          ins_t *r = sx(op(sub ? SUB : ADD, a, b), sz);
          arith(sub, a, b, r, sz, true);
          return r;
        });
      break;
    }
    case CMPI: case CMPA: {
      const int dz = i.k == CMPA ? 4 : sz;
      ins_t *b = value(i.s, sz), *a = value(i.d, dz);
      arith(true, a, b, op(SUB, a, b), dz, false);
      if(dz < 4) {
        c->cc.r = sx(c->cc.r, dz);
      }
      break;
    }
    case ADDA: case SUBA: {
      ins_t *b = value(i.s, sz);
      set(i.d.r, op(i.k == SUBA ? SUB : ADD, get(i.d.r), b));
      break;
    }
    case ADDXD: case SUBXD: case NEGX: {
      const bool sub = i.k != ADDXD;
      ins_t *y = i.k == NEGX ? nullptr : value(i.s, sz), *oz = get(Z);
      update(i.d, sz, [&](ins_t *d) {
          ins_t *a = y ? d : k(0), *b = y ? y : d, *x = get(X), *m = op(sub ? SUB : ADD, a, b), *r = sx(op(sub ? SUB : ADD, m, x), sz);
          const int sh = 32 - 8 * sz;
          auto up = [&](ins_t *q) { return sh ? op(SLL, q, sh) : q; };
          ins_t *cy = sub ? op(OR, op(SLTU, up(a), up(b)), op(AND, op(SLTU, k(0), x), isz(up(m))))
            : op(OR, op(SLTU, up(m), up(a)), op(AND, op(SLTU, k(0), x), isz(up(r))));
          ins_t *v = isneg(sub ? op(AND, op(XOR, a, b), op(XOR, a, r)) : op(AND, op(XOR, r, a), op(XOR, r, b)));
          flags(isneg(r), op(AND, oz, isz(r)), v, cy);
          set(X, cy);
          return r;
        });
      break;
    }
    case NEG:
      update(i.d, sz, [&](ins_t *a) {
          ins_t *z = k(0), *r = sx(op(SUB, z, a), sz);
          arith(true, z, a, r, sz, true);
          return r;
        });
      break;
    case NOT: update(i.d, sz, [&](ins_t *a) { logic(op(XOR, a, ~0U)); return c->cc.r; }); break;
    case ANDI: case ORI: case EORI: {
      ins_t *b = value(i.s, sz);
      update(i.d, sz, [&](ins_t *a) { logic(op(i.k == ANDI ? AND : i.k == ORI ? OR : XOR, a, b)); return c->cc.r; });
      break;
    }
    case EXT: case EXTB: {
      ins_t *r = op(i.k == EXTB or sz == 2 ? SEXT8 : SEXT16, get(i.d.r));
      put(i.d.r, sz, r);
      logic(r);
      break;
    }
    case SWAP: set(i.d.r, op(ROR, get(i.d.r), 16)); logic(get(i.d.r)); break;
    case EXG: {
      ins_t *a = get(i.s.r), *b = get(i.d.r);
      set(i.s.r, b);
      set(i.d.r, a);
      break;
    }
    case MULW: {
      ins_t *a = get(i.d.r), *b = value(i.s, 2);
      ins_t *r = i.sgn ? op(MUL, sx(a, 2), b) : op(MUL, zx(a, 2), zx(b, 2));
      set(i.d.r, r);
      logic(r);
      break;
    }
    case MULL: {
      const int dl = (i.w2 >> 12) & 7, dh = i.w2 & 7;
      ins_t *a = get(dl), *b = value(i.s, 4), *l = op(MUL, a, b), *h = op(i.sgn ? MULH : MULHU, a, b);
      set(dl, l);
      if(i.w2 & 0x400) {
        set(dh, h);
        flags(isneg(h), isz(op(OR, l, h)), k(0), k(0));
      }
      else {
        flags(isneg(l), isz(l), op(SLTU, k(0), i.sgn ? op(XOR, h, op(SRA, l, 31)) : h), k(0));
        c->cc.r = l;
      }
      break;
    }
    case DIVW: case DIVL: divide(i); break;
    case SHIFT: shift(i); break;
    case BITF: bitfield(i); break;
    case BIT: {
      const int top = 8 * sz - 1;
      ins_t *n = i.s.m == IMM ? nullptr : op(AND, get(i.s.r), top);
      const int q = i.s.d & top;
      auto zero = [&](ins_t *a) {		/* only Z changes */
        ins_t *z = op(XOR, n ? op(AND, op(SRL, a, n), 1) : field(BFU, a, q, 1), 1);
        flags(get(N), z, get(V), get(C));
      };
      if(i.aux == 0) {
        zero(value(i.d, sz, false));
        break;
      }
      auto fn = [&](ins_t *a) {
        zero(a);
        ins_t *m = n ? op(SLL, k(1), n) : k(1U << q);
        return i.aux == 1 ? op(XOR, a, m) : i.aux == 2 ? op(AND, a, op(XOR, m, ~0U)) : op(OR, a, m);
      };
      update(i.d, sz, fn);
      break;
    }
    case SCC: {
      const test_t t = test(i.cc);
      write(i.d, 1, sel(t.cond, t.a, t.b, k(~0U), k(0)));
      break;
    }
    case LINK:
      push(get(i.d.r));
      set(i.d.r, get(SPR));
      set(SPR, op(ADD, get(SPR), i.s.d));
      break;
    case UNLK: {
      ins_t *b = get(i.d.r);
      set(i.d.r, load({b, 0}, 4, false));
      set(SPR, op(ADD, b, 4));
      break;
    }
    case NOPK: break;
    default: break;
    }
}

void lift68_t::go() {
  /* blocks: what can be reached from the entry */
  std::map<uint32_t, in68_t> code;
  std::set<uint32_t> lead = {f->addr};
  std::vector<uint32_t> st = {f->addr};
  std::set<uint32_t> walked;
  auto ends = [&](const in68_t &i) { return dead_end(i) or i.k == BCC or i.k == DBCC or i.k == JMPM or i.k == RTS or i.k == BKPT or i.k == BAD or (i.k == BITF); };
  while(not(st.empty())) {
    uint32_t a = st.back();
    in68_t was;
    st.pop_back();
    while(inside(a) and not(code.count(a))) {
      const in68_t i = dec68_t(p, a).decode();
      code[a] = i;
      auto to = [&](uint32_t t) {
        if(inside(t)) {
          lead.insert(t);
          st.push_back(t);
        }
      };
      if(i.k == BCC) {
        to(i.t);
        if(i.cc != 0) {
          to(a + i.len);
        }
      }
      else if(i.k == DBCC) {
        to(i.t);
        to(a + i.len);
      }
      else if(i.k == BITF) {
        to(a + i.len);
      }
      /* move.w (table,pc,Xn.l*2),Rm; jmp (base,pc,Rm.w): the table follows, up to the first place it leads to */
      if(i.k == JMPM and i.s.m == INDEX and i.s.nobase and i.s.xw and i.s.xn >= 0 and i.s.sc == 0 and (was.k == MOVE or was.k == MOVEA) and
         was.sz == 2 and was.d.m < IND and was.d.r == i.s.xn and was.s.m == INDEX and was.s.nobase and was.s.sc == 1 and not(was.s.ind)) {
        uint32_t stop = hi;
        std::vector<uint32_t> &v = tabs[a];
        for(uint32_t q = was.s.d; q < stop and v.size() < 1024; q += 2) {
          const uint32_t t = i.s.d + static_cast<int16_t>(p.mem[q] << 8 | p.mem[q + 1]);
          if(not(inside(t))) {
            break;
          }
          v.push_back(t);
          to(t);
          stop = t > q ? std::min(stop, t) : stop;
        }
      }
      if(ends(i)) {
        break;
      }
      was = i;
      a += i.len;
    }
  }
  auto edges = [&](bb_t *b) {
    std::vector<uint32_t> v;
    if(b->in.empty()) {
      return v;
    }
    const in68_t &i = b->in.back().second;
    const uint32_t nx = b->in.back().first + i.len;
    if(i.k == BCC or i.k == DBCC) {
      v.push_back(i.t);
      if(i.cc != 0 or i.k == DBCC) {
        v.push_back(nx);
      }
    }
    else if(tabs.count(b->in.back().first)) {
      const auto &q = tabs.at(b->in.back().first);
      const std::set<uint32_t> u(q.begin(), q.end());
      v.assign(u.begin(), u.end());
    }
    else if(not(ends(i)) or i.k == BITF) {
      v.push_back(nx);
    }
    return v;
  };
  blk_t *ent = f->new_blk();
  bb_t e0;
  e0.b = ent;
  std::vector<std::pair<uint32_t, depth_t>> todo0 = {{f->addr, depth_t()}};
  std::map<uint32_t, int> copies;
  while(not(todo0.empty())) {
    const auto at = todo0.back();
    todo0.pop_back();
    if(keys.count(at)) {
      continue;
    }
    const int n = copies[at.first]++;
    if(n == 64) {
      fprintf(stderr, "rvopt: %s: the stack grows in a loop at %x\n", f->name.c_str(), at.first);
      exit(-1);
    }
    const uint32_t k = keys[at] = n ? 0x80000000U + (n << 24) + at.first : at.first;
    bb_t *b = bbs[k] = new bb_t;
    b->b = f->new_blk();
    b->lo = at.first;
    b->d0 = b->d1 = at.second;
    for(uint32_t a = at.first; code.count(a); ) {	/* or it runs off the end, after a call that doesn't return */
      const in68_t &i = code.at(a);
      b->in.push_back({a, i});
      b->d1.step(i);
      a += i.len;
      if(ends(i) or lead.count(a)) {
        break;
      }
    }
    for(uint32_t t : edges(b)) {
      if(lead.count(t)) {
        todo0.push_back({t, b->d1});
      }
    }
  }
  /* in an order that sees a block's only predecessor first */
  std::map<bb_t*, int> npred;
  for(auto &x : bbs) {
    for(uint32_t u : edges(x.second)) {
      const uint32_t t = key(u, x.second->d1);
      if(bbs.count(t)) {
        npred[bbs[t]]++;
      }
    }
  }
  npred[bbs.at(f->addr)]++;
  std::vector<bb_t*> order, todo = {bbs.at(f->addr)};
  std::set<bb_t*> seen = {todo[0]};
  std::map<bb_t*, bb_t*> from;
  while(not(todo.empty())) {
    bb_t *b = todo.back();
    todo.pop_back();
    order.push_back(b);
    for(uint32_t u : edges(b)) {
      const uint32_t t = key(u, b->d1);
      if(bbs.count(t) and seen.insert(bbs[t]).second) {
        from[bbs[t]] = b;
        todo.push_back(bbs[t]);
      }
    }
  }
  ins_t *index = nullptr;
  for(bb_t *b : order) {
    c = b;
    if(npred[b] == 1 and from.count(b)) {
      b->cc = from[b]->cc;
    }
    for(size_t n = 0; n < b->in.size() and (b->b->ins.empty() or not(b->b->ins.back()->is_term())); n++) {
      pc = b->in[n].first;
      const in68_t &i = b->in[n].second;
      const uint32_t nx = pc + i.len;
      switch(i.k)
        {
        case BCC: {
          if(i.cc == 0) {
            if(inside(i.t)) {
              end(new ins_t(JMP));
              b->succs = {key(i.t, b->d1)};
            }
            else {
              leave(i.t);
            }
            break;
          }
          if(i.t == nx) {
            end(new ins_t(JMP));
            b->succs = {key(nx, b->d1)};
            break;
          }
          branch(test(i.cc), i.t, nx);
          break;
        }
        case DBCC: {
          const int r = i.d.r;
          if(i.cc != 1) {			/* the count is in a block of its own */
            bb_t *q = new bb_t;
            q->b = f->new_blk();
            q->d1 = b->d1;
            q->cc = c->cc;
            const uint32_t own = 0xf0000000U + bbs.size();
            bbs[own] = q;
            more.push_back(q);
            branch(test(i.cc), nx, own);
            q->cc = c->cc;
            c = q;
          }
          ins_t *v = op(ADD, sx(get(r), 2), -1);
          put(r, 2, v);
          branch({NE, v, k(~0U)}, i.t, nx);
          break;
        }
        case BSR: case JSR: {
          bool abs = i.k == BSR or i.s.m == ABS or i.s.m == PCREL;
          uint32_t t = i.k == BSR ? i.t : i.s.d;
          ins_t *a = abs ? nullptr : address(i.s);
          if(a and a->op == ADD and a->s[0]->op == CONST and a->s[1]->op == CONST) {	/* libgcc: lea off,%a0; jsr %pc@(here,%a0:l) */
            abs = true;
            t = a->s[0]->cval() + a->s[1]->cval();
          }
          if(not(abs)) {
            call(a, 0, false);
          }
          else if(p.funcs.count(t)) {
            call(nullptr, t, false);
            if(dead_end(i)) {
              stop("returned");
            }
          }
          else {
            stop("call to something that isn't a function");
          }
          break;
        }
        case JMPM:
          if(i.s.m == ABS or i.s.m == PCREL) {
            leave(i.s.d);
          }
          else if(tabs.count(pc) and not(tabs[pc].empty())) {
            const std::vector<uint32_t> &v = tabs[pc];
            std::map<uint32_t, int> uses;
            for(uint32_t t : v) {
              uses[t]++;
            }
            const uint32_t rest = std::max_element(uses.begin(), uses.end(), [](auto &x, auto &y) { return x.second < y.second; })->first;
            for(size_t e = 0; e < v.size(); e++) {
              if(v[e] == rest) {
                continue;
              }
              bb_t *q = new bb_t;
              q->b = f->new_blk();
              q->d1 = b->d1;
              const uint32_t own = 0xf0000000U + bbs.size();
              bbs[own] = q;
              more.push_back(q);
              branch({EQ, index, k(e)}, v[e], own);
              c = q;
            }
            end(new ins_t(JMP));
            c->succs = {key(rest, c->d1)};
          }
          else if(i.s.m == INDEX) {
            stop("jump table");
          }
          else {
            call(address(i.s), 0, true);
            ret();
          }
          break;
        case RTS: ret(); break;
        case BKPT: {
          ins_t *u = add(new ins_t(UNDEF));
          end(new ins_t(HALT, {u, u, get(0)}));
          break;
        }
        case BAD: stop("instruction not translated"); break;
        default:
          if(n + 1 < b->in.size() and tabs.count(nx)) {
            index = i.s.xw ? op(SEXT16, get(i.s.xn)) : get(i.s.xn);
            ins_t *u = add(new ins_t(UNDEF));
            set(i.d.r, u);
            flags(u, u, u, u);
            break;
          }
          insn(i);
          break;
        }
    }
    if(b->b->ins.empty() or not(b->b->ins.back()->is_term())) {
      const uint32_t nx = b->in.empty() ? 0 : b->in.back().first + b->in.back().second.len;
      if(lead.count(nx)) {
        end(new ins_t(JMP));
        b->succs = {key(nx, b->d1)};
      }
      else {
        stop("runs off the end");
      }
    }
  }
  order.insert(order.end(), more.begin(), more.end());
  /* branches out of the function get a block of their own */
  for(size_t n = 0; n < order.size(); n++) {
    bb_t *b = order[n];
    for(uint32_t t : b->succs) {
      bb_t *q = bbs.count(t) ? bbs[t] : nullptr;
      if(q == nullptr) {
        q = new bb_t;
        q->b = f->new_blk();
        bbs[t] = q;
        c = q;
        leave(t);
      }
      b->b->succs.push_back(q->b);
      q->b->preds.push_back(b->b);
      q->preds.push_back(b);
    }
  }
  bb_t *first = bbs.at(f->addr);
  first->b->preds.push_back(ent);
  first->preds.push_back(&e0);
  ent->succs = {first->b};
  ins_t *u = new ins_t(UNDEF), *j = new ins_t(JMP);
  u->blk = j->blk = ent;
  ent->ins.push_back(u);
  ent->ins.push_back(j);
  late = true;
  for(size_t n = 0; n < open.size(); n++) {
    bb_t *b = open[n].first;
    const int v = open[n].second;
    ins_t *ph = phis.at({b, v});
    for(bb_t *q : b->preds) {
      ins_t *x;
      if(q == &e0) {
        x = v < X ? start_reg(place[v]) : u;
      }
      else {
        c = q;
        x = get(v);
      }
      ph->s.push_back(x);
    }
  }
  for(auto &x : bbs) {
    delete x.second;
  }
}

/* Which functions can return: assume none, and follow the code until nothing new turns up.  What
 * follows a call to one that can't is data, or some other path's code at the wrong stack depth. */
static void find_returns(prog_t &p) {
  for(bool ch = true; ch; ) {
    ch = false;
    for(auto &fa : p.funcs) {
      const uint32_t lo = fa.first, hi = lo + p.fsize.at(lo);
      std::set<uint32_t> seen;
      std::vector<uint32_t> st = {lo};
      bool yes = p.returns.count(lo);
      while(not(st.empty()) and not(yes)) {
        const uint32_t a = st.back();
        st.pop_back();
        if(a < lo or a >= hi) {
          yes = p.returns.count(a) or not(p.funcs.count(a));
          continue;
        }
        if(not(seen.insert(a).second)) {
          continue;
        }
        const in68_t i = dec68_t(p, a).decode();
        const uint32_t t = goes_to(i);
        yes = i.k == RTS or (i.k == JMPM and t == 0);	/* a jump table's function is taken to return */
        if(i.k == BCC or i.k == DBCC or (i.k == JMPM and t)) {
          st.push_back(i.k == DBCC ? i.t : t);
        }
        if(i.k != JMPM and i.k != BKPT and i.k != BAD and i.k != RTS and not(i.k == BCC and i.cc == 0) and
           not((i.k == BSR or i.k == JSR) and p.funcs.count(t) and not(p.returns.count(t)))) {
          st.push_back(a + i.len);
        }
      }
      if(yes and p.returns.insert(lo).second) {
        ch = true;
      }
    }
  }
}

void lift68k(prog_t &p, fn_t *f, uint32_t size) {
  if(p.returns.empty()) {
    find_returns(p);
  }
  lift68_t(p, f, f->addr + size).go();
}
