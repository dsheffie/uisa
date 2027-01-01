/* The machine-independent passes and the driver that picks a gear for each function. */
#include <array>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include "ir.hh"

static ins_t *konst(fn_t *f, uint32_t v) {
  ins_t *c = new ins_t(CONST, {}, v);
  c->blk = f->entry();
  f->entry()->ins.insert(f->entry()->ins.begin(), c);
  return c;
}

static ins_t *undef(fn_t *f) {
  ins_t *c = new ins_t(UNDEF);
  c->blk = f->entry();
  f->entry()->ins.insert(f->entry()->ins.begin(), c);
  return c;
}

/* ---- SSA repair: one variable with several definitions (Braun et al., CC 2013) ---- */
struct ssa_up {
  fn_t *f;
  std::map<blk_t*, ins_t*> endv, startv;
  ssa_up(fn_t *f) : f(f) {}
  ins_t *at_end(blk_t *b) {
    auto it = endv.find(b);
    return it != endv.end() ? it->second : at_start(b);
  }
  ins_t *at_start(blk_t *b) {
    auto it = startv.find(b);
    if(it != startv.end()) {
      return it->second;
    }
    if(b->preds.empty()) {
      return startv[b] = undef(f);
    }
    if(b->preds.size() == 1) {
      ins_t *v = at_end(b->preds[0]);
      return startv[b] = v;
    }
    ins_t *phi = new ins_t(PHI);
    phi->blk = b;
    startv[b] = phi;
    for(blk_t *q : b->preds) {
      phi->s.push_back(at_end(q));
    }
    b->ins.insert(b->ins.begin(), phi);
    return phi;
  }
};

/* ---- value facts ---- */
static std::map<const ins_t*, uint32_t> g_kz;	/* bits known to be zero */

static uint32_t kz_of(const ins_t *i) {
  if(i->op == CONST) {
    return ~i->cval();
  }
  auto it = g_kz.find(i);
  return it == g_kz.end() ? 0 : it->second;
}

static uint32_t above(uint32_t v) {		/* the bits above v's highest one */
  return v ? (__builtin_clz(v) ? ~0U << (32 - __builtin_clz(v)) : 0) : ~0U;
}

static uint32_t kz_eval(const ins_t *i) {
  auto K = [&](size_t n) { return kz_of(i->s[n]); };
  const bool c = i->s.size() > 1 and i->s[1]->is_const();
  const uint32_t k = c ? i->s[1]->cval() : 0;
  switch(i->op)
    {
    case CONST: return ~i->cval();
    case LOAD: return i->aa == M8U ? ~0xffU : i->aa == M16U ? ~0xffffU : 0;
    case AND: return K(0) | K(1);
    case OR: case XOR: return K(0) & K(1);
    case ANDN: return K(0) | (c ? k : 0);
    case SLL: return c ? K(0) << (k & 31) | ((1U << (k & 31)) - 1) : 0;
    case SRL: return c ? ((k & 31) ? K(0) >> (k & 31) | ~(~0U >> (k & 31)) : K(0)) : above(~K(0));
    case BFU: return (K(0) >> i->aa) | (i->bb >= 32 ? 0 : ~((1U << i->bb) - 1));
    case SLT: case SLTU: return ~1U;
    case CLZ: case CTZ: case CPOP: return ~63U;
    case ADD: {
      const uint32_t m = ~K(0) | ~K(1);
      const uint64_t s = static_cast<uint64_t>(~K(0)) + ~K(1);
      return (s >> 32 ? 0 : above(static_cast<uint32_t>(s))) | (m ? (m & -m) - 1 : ~0U);
    }
    case MUL: {
      const uint64_t s = static_cast<uint64_t>(~K(0)) * ~K(1);
      return s >> 32 ? 0 : above(static_cast<uint32_t>(s));
    }
    case CZEQZ: case CZNEZ: return K(0);
    case MINU: return above(std::min(~K(0), ~K(1)));
    case DIVU: return 0;
    case REMU: return c and k ? above(k - 1) : 0;
    case SEL: return K(2) & K(3);
    case SEXT8: case SEXT16: {
      const int n = i->op == SEXT8 ? 7 : 15;
      return (K(0) >> n) & 1 ? K(0) | (~0U << n) : K(0) & ((1U << n) - 1);
    }
    case PHI: {
      uint32_t z = ~0U;
      for(const ins_t *s : i->s) {
        z &= kz_of(s);
      }
      return z;
    }
    default: return 0;
    }
}

static std::map<const ins_t*, int> g_sw;	/* fits this many bits, signed */
static int sw_of(const ins_t *i) {
  if(i->op == CONST) {
    const int32_t v = i->cval();
    const uint32_t m = v < 0 ? ~v : v;
    return m ? 33 - __builtin_clz(m) : 1;
  }
  auto it = g_sw.find(i);
  return it == g_sw.end() ? 32 : it->second;
}

static int sw_eval(const ins_t *i) {
  auto S = [&](size_t n) { return sw_of(i->s[n]); };
  const uint32_t z = kz_eval(i);
  const int u = z == ~0U ? 1 : (z >> 31) ? 33 - __builtin_clz(~z) : 32;
  int r = 32;
  switch(i->op)
    {
    case LOAD: r = i->aa == M8S ? 8 : i->aa == M16S ? 16 : 32; break;
    case SEXT8: r = std::min(8, S(0)); break;
    case SEXT16: r = std::min(16, S(0)); break;
    case BFS: r = i->bb; break;
    case ADD: case SUB: r = std::max(S(0), S(1)) + 1; break;
    case MUL: r = S(0) + S(1); break;
    case AND: case OR: case XOR: case MIN: case MAX: r = std::max(S(0), S(1)); break;
    case SRA: r = i->s[1]->is_const() ? S(0) - static_cast<int>(i->s[1]->cval() & 31) : S(0); break;
    case SEL: r = std::max(S(2), S(3)); break;
    case CZEQZ: case CZNEZ: r = S(0); break;
    case PHI:
      r = 1;
      for(const ins_t *s : i->s) {
        r = std::max(r, sw_of(s));
      }
      break;
    default: break;
    }
  return std::max(1, std::min({r, u, 32}));
}

static void facts(fn_t *f) {
  g_kz.clear();
  g_sw.clear();
  for(blk_t *b : f->blks) {
    for(ins_t *i : b->ins) {
      if(i->has_val()) {
        g_kz[i] = ~0U;
        g_sw[i] = 1;
      }
    }
  }
  bool ch = true;
  for(int n = 0; ch and n < 80; n++) {
    ch = false;
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->has_val()) {
          const uint32_t z = kz_eval(i) & g_kz[i];
          const int w = std::max(sw_eval(i), g_sw[i]);
          ch |= z != g_kz[i] or w != g_sw[i];
          g_kz[i] = z;
          g_sw[i] = w;
        }
      }
    }
  }
  if(ch) {		/* didn't settle: the optimistic start can't be trusted */
    g_kz.clear();
    g_sw.clear();
  }
}

/* ---- folding ---- */
struct fold_t {
  fn_t *f;
  prog_t &p;
  std::map<uint32_t, ins_t*> ks;
  std::vector<ins_t*> add;		/* new instructions to go before the current one */
  fold_t(fn_t *f, prog_t &p) : f(f), p(p) {
    for(ins_t *i : f->entry()->ins) {
      if(i->op == CONST) {
        ks.emplace(i->cval(), i);
      }
    }
  }
  ins_t *k(uint32_t v) {
    ins_t *&c = ks[v];
    if(c == nullptr) {
      c = konst(f, v);
    }
    return c;
  }
  static bool lowmask(uint32_t m) { return m and (m & (m + 1)) == 0; }
  bool set(ins_t *i, op_t o, std::vector<ins_t*> s, int64_t imm = 0, int aa = 0, int bb = 0) {
    i->op = o;
    i->s = std::move(s);
    i->imm = imm;
    i->aa = aa;
    i->bb = bb;
    return true;
  }
  bool to(ins_t *i, ins_t *v) {
    if(i == v) {
      return false;
    }
    i->fwd = v;
    return true;
  }
  ins_t *tmp(ins_t *at, op_t o, std::vector<ins_t*> s) {
    ins_t *n = new ins_t(o, std::move(s));
    n->blk = at->blk;
    add.push_back(n);
    return n;
  }
  bool fold(ins_t *i);
  bool fold_br(ins_t *i);
};

bool fold_t::fold_br(ins_t *i) {
  ins_t *&a = i->s[0], *&b = i->s[1];
  if(a->is_const() and not(b->is_const()) and (i->aa == EQ or i->aa == NE)) {
    std::swap(a, b);
    return true;
  }
  if(b->is_const(0) and (i->aa == EQ or i->aa == NE)) {
    const bool inv = i->aa == EQ;
    if(a->op == SLT or a->op == SLTU) {
      const int c = a->op == SLT ? (inv ? GE : LT) : (inv ? GEU : LTU);
      ins_t *x = a->s[0], *y = a->s[1];
      i->aa = c;
      a = x;
      b = y;
      return true;
    }
    if(a->op == XOR or a->op == SUB) {
      ins_t *x = a->s[0], *y = a->s[1];
      a = x;
      b = y;
      return true;
    }
    if(a->op == ADD and a->s[1]->is_const()) {
      ins_t *x = a->s[0], *y = a->s[1];
      a = x;
      b = k(-y->cval());
      return true;
    }
  }
  if((i->aa == EQ or i->aa == NE) and b->is_const() and a->op == XOR and a->s[1]->is_const()) {
    b = k(b->cval() ^ a->s[1]->cval());
    a = a->s[0];
    return true;
  }
  if((i->aa == LT or i->aa == GE) and (kz_of(a) >> 31) and (kz_of(b) >> 31)) {
    i->aa = i->aa == LT ? LTU : GEU;
    return true;
  }
  if((i->aa == LTU or i->aa == GEU) and b->is_const(1)) {
    i->aa = i->aa == LTU ? EQ : NE;
    b = k(0);
    return true;
  }
  if((i->aa == LTU or i->aa == GEU) and a->is_const(0)) {	/* 0 < b */
    i->aa = i->aa == LTU ? NE : EQ;
    std::swap(a, b);
    return true;
  }
  /* ((x - c) & m) < K, x known small: the mask only matters when x - c wraps */
  for(int n = 0; n < 2 and (i->aa == LTU or i->aa == GEU); n++) {
    ins_t *m = i->s[n], *o = i->s[1 - n];
    if(m->op == AND and m->s[1]->is_const() and lowmask(m->s[1]->cval()) and o->is_const() and
       m->s[0]->op == ADD and m->s[0]->s[1]->is_const()) {
      const uint32_t c = -m->s[0]->s[1]->cval(), mask = m->s[1]->cval(), xm = ~kz_of(m->s[0]->s[0]);
      if(xm <= mask and c <= mask and mask + 1 - c > o->cval() + (n == 0 ? 0 : 1)) {
        i->s[n] = m->s[0];
        return true;
      }
    }
  }
  return false;
}

bool fold_t::fold(ins_t *i) {
  ins_t *a = i->s.size() > 0 ? i->s[0] : nullptr, *b = i->s.size() > 1 ? i->s[1] : nullptr;
  if(i->op == BR) {
    return fold_br(i);
  }
  if(i->op == PHI) {
    ins_t *u = nullptr;
    for(ins_t *s : i->s) {
      if(s != i and s != u and s->op != UNDEF) {
        if(u) {
          return false;
        }
        u = s;
      }
    }
    if(u == nullptr) {
      return to(i, undef(f));
    }
    for(ins_t *s : i->s) {	/* phi(x, undef) = x would keep x across the call that clobbered it */
      if(s->op == UNDEF and u->op != CONST) {
        return false;
      }
    }
    return to(i, u);
  }
  if(i->op == LOAD or i->op == STORE) {
    if(a->op == ADD and a->s[1]->is_const()) {
      const int64_t n = i->imm + static_cast<int32_t>(a->s[1]->cval());
      if(n >= -2048 and n < 2048) {
        i->s[0] = a->s[0];
        i->imm = n;
        return true;
      }
    }
    if(i->op == LOAD and a->is_const()) {
      const uint32_t x = a->cval() + i->imm;
      if(x >= p.ro_lo and x + 4 <= p.ro_hi and not(p.code_ptrs.count(x & ~3U))) {
        uint32_t v = 0;
        for(int n = 0; n < mem_bytes(i->aa); n++) {
          v = v << 8 | p.mem[x + n];
        }
        return to(i, k(i->aa == M8S ? static_cast<int8_t>(v) : i->aa == M16S ? static_cast<int16_t>(v) : v));
      }
    }
    return false;
  }
  if(i->op == CALL) {
    if(i->s.size() == 10) {
      fn_t *g = i->s[9]->op == FADDR ? i->s[9]->fn : i->s[9]->is_const() ? p.find(i->s[9]->cval()) : nullptr;
      if(g) {
        i->fn = g;
        i->s.pop_back();
        return true;
      }
    }
    return false;
  }
  if(i->op >= CONST or i->op == UNDEF) {
    return false;
  }
  if(a->is_const() and (b == nullptr or b->is_const()) and i->op != SEL) {
    return to(i, k(eval(i->op, a->cval(), b ? b->cval() : 0, i->aa, i->bb)));
  }
  if(i->op != CONST and kz_of(i) == ~0U and i->op != SEL) {
    return to(i, k(0));
  }
  if(is_comm(i->op) and a->is_const()) {
    std::swap(i->s[0], i->s[1]);
    return true;
  }
  const bool bc = b and b->is_const();
  const uint32_t c = bc ? b->cval() : 0;
  const bool ac2 = a->s.size() > 1 and a->s[1]->is_const();	/* a = op(x, const) */
  const uint32_t c2 = ac2 ? a->s[1]->cval() : 0;
  switch(i->op)
    {
    case ADD:
      if(bc and c == 0) {
        return to(i, a);
      }
      if(bc and a->op == ADD and ac2) {
        return set(i, ADD, {a->s[0], k(c + c2)});
      }
      break;
    case SUB:
      if(bc) {
        return set(i, ADD, {a, k(-c)});
      }
      if(a == b) {
        return to(i, k(0));
      }
      break;
    case SH1: case SH2: case SH3: {
      const int n = i->op - SH1 + 1;
      if(bc) {
        return set(i, ADD, {a, k(c << n)});
      }
      if(a->is_const(0)) {
        return set(i, SLL, {b, k(n)});
      }
      break;
    }
    case AND:
      if(a == b) {
        return to(i, a);
      }
      if(bc) {
        if((~c & ~kz_of(a)) == 0) {
          return to(i, a);
        }
        if(c == 0) {
          return to(i, b);
        }
        if(a->op == AND and ac2) {
          return set(i, AND, {a->s[0], k(c & c2)});
        }
        if(a->op == SRL and ac2 and lowmask(c)) {
          const int s = c2 & 31, w = std::min(32 - s, 32 - __builtin_clz(c));
          return set(i, BFU, {a->s[0]}, 0, s, w);
        }
        if(a->op == BFU and lowmask(c)) {
          return set(i, BFU, {a->s[0]}, 0, a->aa, std::min(a->bb, 32 - __builtin_clz(c)));
        }
      }
      break;
    case OR:
      if(a == b) {
        return to(i, a);
      }
      if(bc and c == 0) {
        return to(i, a);
      }
      if(bc and c == ~0U) {
        return to(i, b);
      }
      break;
    case XOR:
      if(a == b) {
        return to(i, k(0));
      }
      if(bc and c == 0) {
        return to(i, a);
      }
      if(bc and a->op == XOR and ac2) {
        return set(i, XOR, {a->s[0], k(c ^ c2)});
      }
      break;
    case ORN:
      if(a->is_const(0)) {
        return set(i, XOR, {b, k(~0U)});
      }
      break;
    case ANDN:
      if(bc) {
        return set(i, AND, {a, k(~c)});
      }
      break;
    case SLL: case SRL: case SRA:
      if(bc and (c & 31) == 0) {
        return to(i, a);
      }
      if(bc and a->op == i->op and ac2) {
        const int s = (c & 31) + (c2 & 31);
        return s >= 32 and i->op != SRA ? to(i, k(0)) : set(i, i->op, {a->s[0], k(std::min(s, 31))});
      }
      if(bc and i->op == SRL and a->op == AND and ac2 and lowmask(c2 >> (c & 31))) {
        return set(i, BFU, {a->s[0]}, 0, c & 31, 32 - __builtin_clz(c2 >> (c & 31)));
      }
      if(bc and i->op == SRL and a->op == BFU) {
        const int s = c & 31;
        return s >= a->bb ? to(i, k(0)) : set(i, BFU, {a->s[0]}, 0, a->aa + s, a->bb - s);
      }
      if(bc and i->op == SRL and a->op == SLL and ac2 and (c2 & 31) <= (c & 31)) {
        return set(i, BFU, {a->s[0]}, 0, (c & 31) - (c2 & 31), 32 - (c & 31));
      }
      if(bc and i->op == SRA and a->op == SLL and ac2 and (c2 & 31) <= (c & 31)) {
        return set(i, BFS, {a->s[0]}, 0, (c & 31) - (c2 & 31), 32 - (c & 31));
      }
      break;
    case BFU:
      if(i->aa == 0 and i->bb < 32) {
        return set(i, AND, {a, k((1U << i->bb) - 1)});
      }
      if(i->aa + i->bb == 32) {
        return set(i, SRL, {a, k(i->aa)});
      }
      if(a->op == SRL and ac2 and i->aa + (c2 & 31) < 32) {
        return set(i, BFU, {a->s[0]}, 0, i->aa + (c2 & 31), std::min<int>(i->bb, 32 - i->aa - (c2 & 31)));
      }
      if(a->op == BFU and i->aa < a->bb) {
        return set(i, BFU, {a->s[0]}, 0, i->aa + a->aa, std::min(i->bb, a->bb - i->aa));
      }
      if(kz_of(a) >> i->aa == ~0U >> i->aa) {
        return to(i, k(0));
      }
      break;
    case BFS:
      if(i->aa == 0 and (i->bb == 8 or i->bb == 16)) {
        return set(i, i->bb == 8 ? SEXT8 : SEXT16, {a});
      }
      break;
    case SEXT8: case SEXT16:
      if(sw_of(a) <= (i->op == SEXT8 ? 8 : 16)) {
        return to(i, a);
      }
      break;
    case SLTU:
      if(a->is_const(0) and ~kz_of(b) <= 1) {
        return to(i, b);
      }
      if(bc and c and ~kz_of(a) < c) {
        return to(i, k(1));
      }
      break;
    case MUL:
      if(bc and c and (c & (c - 1)) == 0) {
        return set(i, SLL, {a, k(__builtin_ctz(c))});
      }
      break;
    case CZEQZ: case CZNEZ: {
      if(bc) {
        return to(i, (c == 0) == (i->op == CZEQZ) ? k(0) : a);
      }
      if(a->is_const(0)) {
        return to(i, a);
      }
      break;
    }
    case SEL: {
      if(i->s[2] == i->s[3]) {
        return to(i, i->s[2]);
      }
      if(a->is_const() and b->is_const()) {
        return to(i, i->s[cond_eval(i->aa, a->cval(), b->cval()) ? 2 : 3]);
      }
      ins_t t(BR, {a, b});
      t.aa = i->aa;
      if(fold_br(&t)) {
        i->s[0] = t.s[0];
        i->s[1] = t.s[1];
        i->aa = t.aa;
        return true;
      }
      break;
    }
    default:
      break;
    }
  return false;
}

/* ---- demanded bits: drop operations that only change bits nobody reads ---- */
static uint32_t low(uint32_t d) { return d ? ~0U >> __builtin_clz(d) : 0; }

static bool demanded(fn_t *f) {
  std::map<ins_t*, uint32_t> dm;
  bool ch = true;
  while(ch) {
    ch = false;
    for(size_t bi = f->blks.size(); bi-- > 0; ) {
      blk_t *b = f->blks[bi];
      for(size_t ii = b->ins.size(); ii-- > 0; ) {
        ins_t *i = b->ins[ii];
        const uint32_t d = i->has_val() and i->op != CALL ? dm[i] : ~0U;
        auto need = [&](size_t n, uint32_t m) {
          if(m & ~dm[i->s[n]]) {
            dm[i->s[n]] |= m;
            ch = true;
          }
        };
        const bool c = i->s.size() > 1 and i->s[1]->is_const();
        const uint32_t k = c ? i->s[1]->cval() : 0;
        switch(i->op)
          {
          case AND: need(0, c ? d & k : d); need(1, d); break;
          case OR: case XOR: need(0, d); need(1, d); break;
          case ADD: case SUB: case MUL: need(0, low(d)); need(1, low(d)); break;
          case SLL: need(0, c ? d >> (k & 31) : low(d)); need(1, 31); break;
          case SRL: need(0, c ? d << (k & 31) : ~0U); need(1, 31); break;
          case SRA: need(0, c ? d << (k & 31) | ((k & 31) and d >> (32 - (k & 31)) ? 1U << 31 : 0) : ~0U); need(1, 31); break;
          case BFU: need(0, (d & (i->bb >= 32 ? ~0U : (1U << i->bb) - 1)) << i->aa); break;
          case SEXT8: need(0, (d & 0xff) | (d >> 8 ? 0x80 : 0)); break;
          case SEXT16: need(0, (d & 0xffff) | (d >> 16 ? 0x8000 : 0)); break;
          case SH1: case SH2: case SH3: need(0, low(d)); need(1, low(d) >> (i->op - SH1 + 1)); break;
          case CZEQZ: case CZNEZ: need(0, d); need(1, ~0U); break;
          case PHI: case COPY:
            for(size_t n = 0; n < i->s.size(); n++) {
              need(n, d);
            }
            break;
          case SEL: need(0, ~0U); need(1, ~0U); need(2, d); need(3, d); break;
          case STORE: need(0, ~0U); need(1, i->aa == M32 ? ~0U : i->aa == M16U ? 0xffff : 0xff); break;
          default:
            for(size_t n = 0; n < i->s.size(); n++) {
              need(n, ~0U);
            }
            break;
          }
      }
    }
  }
  bool any = false;
  for(blk_t *b : f->blks) {
    for(ins_t *i : b->ins) {
      const uint32_t d = dm[i];
      ins_t *to = nullptr;
      if(i->op == AND and i->s[1]->is_const() and (d & ~i->s[1]->cval() & ~kz_of(i->s[0])) == 0) {
        to = i->s[0];
      }
      if((i->op == OR or i->op == XOR) and i->s[1]->is_const() and (d & i->s[1]->cval()) == 0) {
        to = i->s[0];
      }
      if((i->op == SEXT8 and (d >> 8) == 0) or (i->op == SEXT16 and (d >> 16) == 0)) {
        to = i->s[0];
      }
      if(i->op == LOAD and ((i->aa == M8S and (d >> 8) == 0) or (i->aa == M16S and (d >> 16) == 0))) {
        i->aa--;	/* unsigned: later masks vanish */
        any = true;
      }
      if(to) {
        i->fwd = to;
        any = true;
      }
    }
  }
  resolve(f);
  return any;
}

/* ---- value numbering over the dominator tree, with facts from the branches above ---- */
struct fact_t { int c; ins_t *a, *b; };

static int implied(const std::vector<fact_t> &fs, int c, ins_t *a, ins_t *b) {	/* 1 true, 0 false, -1 unknown */
  for(size_t n = fs.size(); n-- > 0; ) {
    const fact_t &q = fs[n];
    if(q.a == a and q.b == b) {
      if(q.c == c) {
        return 1;
      }
      if((q.c ^ 1) == c) {
        return 0;
      }
    }
    if(q.a != a or not(q.b->is_const()) or not(b->is_const())) {
      continue;
    }
    const uint32_t k = q.b->cval(), v = b->cval();
    uint32_t lo = 0, hi = ~0U;
    if(q.c == EQ) {
      return cond_eval(c, k, v);
    }
    else if(q.c == LTU and k) {
      hi = k - 1;
    }
    else if(q.c == GEU) {
      lo = k;
    }
    else {
      continue;
    }
    if((c == EQ or c == NE) and (v < lo or v > hi)) {
      return c == NE;
    }
    if((c == LTU or c == GEU) and hi < v) {
      return c == LTU;
    }
    if((c == LTU or c == GEU) and lo >= v) {
      return c == GEU;
    }
  }
  return -1;
}

static void edge_fact(blk_t *q, blk_t *b, std::vector<fact_t> &fs) {
  ins_t *t = q->term();
  if(t->op == BR) {
    const int c = q->succs[0] == b ? t->aa : t->aa ^ 1;
    fs.push_back({c, t->s[0], t->s[1]});
    if(c == LTU or c == GEU) {		/* k < x is x >= k + 1 */
      if(t->s[0]->is_const() and t->s[0]->cval() != ~0U) {
        static std::map<uint32_t, ins_t*> ks;
        ins_t *&n = ks[t->s[0]->cval() + 1];
        if(n == nullptr) {
          n = new ins_t(CONST, {}, t->s[0]->cval() + 1);
        }
        fs.push_back({c ^ 1, t->s[1], n});
      }
    }
  }
}

static bool gvn(fn_t *f) {
  typedef std::vector<int64_t> key_t;
  std::map<key_t, ins_t*> tab;
  std::map<blk_t*, std::vector<blk_t*>> kids;
  bool ch = false;
  dominators(f);
  for(blk_t *b : f->blks) {
    if(b->idom) {
      kids[b->idom].push_back(b);
    }
  }
  auto val = [](ins_t *i) {
    while(i->fwd) {
      i = i->fwd;
    }
    return i;
  };
  std::vector<fact_t> fs;
  std::vector<std::pair<blk_t*, int>> br;
  std::function<void(blk_t*)> walk = [&](blk_t *b) {
    std::vector<std::pair<key_t, ins_t*>> undo;
    const size_t nf = fs.size();
    if(b->preds.size() == 1) {
      edge_fact(b->preds[0], b, fs);
    }
    for(ins_t *i : b->ins) {
      for(ins_t *&s : i->s) {
        s = val(s);
        if(i->op != PHI and s->op != CONST) {	/* x == c on this path */
          for(const fact_t &q : fs) {
            if(q.c == EQ and q.a == s and q.b->is_const() and not(i->op == BR and i->s[1]->is_const())) {
              s = q.b;
              ch = true;
              break;
            }
          }
        }
      }
      if(i->op == BR) {
        const int k = implied(fs, i->aa, i->s[0], i->s[1]);
        if(k >= 0) {
          br.emplace_back(b, k);
        }
        continue;
      }
      if(not(i->pure() or i->op == PHI) or i->op == PARAM or i->op == UNDEF) {
        continue;
      }
      key_t k = {i->op, i->imm, i->aa, i->bb, i->op == PHI ? b->id : 0};
      for(ins_t *s : i->s) {
        k.push_back(reinterpret_cast<int64_t>(s));
      }
      if(is_comm(i->op) and k[5] > k[6]) {
        std::swap(k[5], k[6]);
      }
      auto it = tab.find(k);
      if(it != tab.end() and it->second and it->second != i) {
        i->fwd = it->second;
        ch = true;
        continue;
      }
      undo.emplace_back(k, it == tab.end() ? nullptr : it->second);
      tab[k] = i;
    }
    for(blk_t *d : kids[b]) {
      walk(d);
    }
    for(auto &u : undo) {
      tab[u.first] = u.second;
    }
    fs.resize(nf);
  };
  walk(f->entry());
  resolve(f);
  for(auto &e : br) {
    remove_edge(e.first, e.second ? 1 : 0);
    ins_t *t = e.first->term();
    t->op = JMP;
    t->s.clear();
    ch = true;
  }
  return ch;
}

/* ---- control flow cleanup ---- */
static bool clean_cfg(fn_t *f) {
  bool ch = false, again = true;
  while(again) {
    again = false;
    for(blk_t *b : f->blks) {
      ins_t *t = b->term();
      if(t->op == BR and ((t->s[0]->is_const() and t->s[1]->is_const()) or t->s[0] == t->s[1])) {
        const bool tk = t->s[0] == t->s[1] ? cond_eval(t->aa, 0, 0) : cond_eval(t->aa, t->s[0]->cval(), t->s[1]->cval());
        remove_edge(b, tk ? 1 : 0);
        t->op = JMP;
        t->s.clear();
        again = true;
      }
    }
    renumber(f);
    for(blk_t *b : f->blks) {		/* an empty block on the way to s */
      if(b == f->entry() or b->ins.size() != 1 or b->term()->op != JMP or b->succs[0] == b) {
        continue;
      }
      blk_t *s = b->succs[0];
      const size_t k = std::find(s->preds.begin(), s->preds.end(), b) - s->preds.begin();
      std::vector<blk_t*> ps = b->preds;
      for(blk_t *q : ps) {
        if(std::count(s->preds.begin(), s->preds.end(), q)) {	/* keeps phi values apart, unless they agree */
          const size_t o = std::find(s->preds.begin(), s->preds.end(), q) - s->preds.begin();
          bool same = true;
          for(ins_t *i : s->ins) {
            same &= i->op != PHI or i->s[o] == i->s[k];
          }
          if(same) {
            remove_edge(q, q->succs[0] == b ? 0 : 1);
            q->term()->op = JMP;
            q->term()->s.clear();
            again = true;
          }
          continue;
        }
        std::replace(q->succs.begin(), q->succs.end(), b, s);
        b->preds.erase(std::find(b->preds.begin(), b->preds.end(), q));
        s->preds.push_back(q);
        for(ins_t *i : s->ins) {
          if(i->op == PHI) {
            i->s.push_back(i->s[k]);
          }
        }
        again = true;
      }
      if(again) {
        break;
      }
    }
    renumber(f);
    for(blk_t *b : f->blks) {
      while(b->succs.size() == 1 and b->succs[0]->preds.size() == 1 and b->succs[0] != b and b->succs[0] != f->entry()) {
        blk_t *s = b->succs[0];
        for(ins_t *i : s->ins) {
          if(i->op == PHI) {
            i->fwd = i->s[0];
          }
        }
        b->ins.pop_back();
        for(ins_t *i : s->ins) {
          i->blk = b;
          b->ins.push_back(i);
        }
        b->succs = s->succs;
        for(blk_t *q : s->succs) {
          std::replace(q->preds.begin(), q->preds.end(), s, b);
        }
        b->wt = s->wt;
        b->mis = s->mis;
        s->ins = {new ins_t(JMP)};
        s->ins[0]->blk = s;
        s->preds.clear();
        s->succs.clear();
        again = true;
      }
    }
    if(again) {
      ch = true;
      /* drop the emptied blocks before anything walks them */
      renumber(f);
      resolve(f);
    }
  }
  return ch;
}

/* phis that only pass one value around a cycle: assume they agree until shown otherwise */
static bool phi_cycles(fn_t *f) {
  std::map<ins_t*, ins_t*> rep;
  std::map<const fn_t*, ins_t*> same;
  bool ch = true, any = false;
  dominators(f);
  auto get = [&](ins_t *i) {
    auto it = rep.find(i);
    if(i->op == FADDR) {			/* one for each function */
      return same.emplace(i->fn, i).first->second;
    }
    return i->op != PHI ? i : it == rep.end() ? nullptr : it->second;
  };
  while(ch) {
    ch = false;
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op != PHI or get(i) == i) {
          continue;
        }
        ins_t *u = nullptr;
        for(ins_t *s : i->s) {
          ins_t *r = get(s);
          if(r) {
            u = u == nullptr or u == r ? r : i;
          }
        }
        if(u != get(i)) {
          ch = true;
          if(get(i)) {		/* second change: it merges different values */
            u = i;
          }
          rep[i] = u;
        }
      }
    }
  }
  for(blk_t *b : f->blks) {
    std::vector<ins_t*> made;
    for(ins_t *i : b->ins) {
      if(i->op == PHI and get(i) != i and get(i) and (get(i)->op == CONST or get(i)->op == PARAM or dominates(get(i)->blk, b))) {
        i->fwd = get(i);
        any = true;
      }
      else if(i->op == PHI and get(i) != i and get(i) and get(i)->op == FADDR) {
        ins_t *a = new ins_t(FADDR, {}, get(i)->imm);
        a->fn = get(i)->fn;
        a->blk = b;
        made.push_back(a);
        i->fwd = a;
        any = true;
      }
    }
    b->ins.insert(std::find_if(b->ins.begin(), b->ins.end(), [](ins_t *i) { return i->op != PHI; }), made.begin(), made.end());
  }
  resolve(f);
  return any;
}

static bool sp_off(const ins_t *i, int &off);
/* Copying a loop leaves phis of one and the same stack address: make it again from sp instead. */
static void sp_phis(fn_t *f) {
  for(bool ch = true; ch; ) {
    ch = false;
    for(blk_t *b : f->blks) {
      for(size_t n = 0; n < b->ins.size() and b->ins[n]->op == PHI and not(ch); n++) {
        ins_t *i = b->ins[n];
        int o = 0, at = 1 << 30;
        bool ok = true;
        for(ins_t *s : i->s) {
          if(s != i) {
            ok &= sp_off(s, o) and (at == 1 << 30 or o == at);
            at = o;
          }
        }
        if(not(ok) or at == 1 << 30) {
          continue;
        }
        ins_t *k = new ins_t(CONST, {}, static_cast<uint32_t>(at)), *a = new ins_t(ADD, {f->params.at(2), k});
        k->blk = a->blk = b;
        size_t m = n;
        while(b->ins[m]->op == PHI) {
          m++;
        }
        b->ins.insert(b->ins.begin() + m, {k, a});
        i->fwd = a;
        ch = true;
      }
      if(ch) {
        resolve(f);
        break;
      }
    }
  }
}

bool simplify(fn_t *f, prog_t &p) {
  bool any = false;
  for(int round = 0; round < 40; round++) {
    sp_phis(f);
    bool ch = false;
    dominators(f);
    facts(f);
    fold_t fo(f, p);
    std::vector<blk_t*> bl = f->blks;
    for(blk_t *b : bl) {
      std::vector<ins_t*> v = b->ins;
      for(ins_t *i : v) {
        for(ins_t *&s : i->s) {
          while(s->fwd) {
            s = s->fwd;
          }
        }
        if(i->fwd == nullptr) {
          ch |= fo.fold(i);
        }
      }
    }
    resolve(f);
    facts(f);
    ch |= demanded(f);
    ch |= clean_cfg(f);
    ch |= phi_cycles(f);
    ch |= gvn(f);
    ch |= dce(f);
    if(not(ch)) {
      break;
    }
    any = true;
  }
  renumber(f);
  return any;
}

/* ---- stack slots to values ---- */
static bool sp_off(const ins_t *i, int &off) {
  if(i->op == PARAM and i->imm == 2) {
    off = 0;
    return true;
  }
  if(i->op == ADD and i->s[1]->is_const() and sp_off(i->s[0], off)) {
    off += static_cast<int32_t>(i->s[1]->cval());
    return true;
  }
  return false;
}

/* Stack addresses used as values: stored, passed, compared, or added to something unknown.
 * Such a pointer may reach anything in the frame it points into, above or below (it may
 * also be the frame's end), but not another function's frame. */
std::vector<int> escapes(const fn_t *f) {
  std::vector<int> e;
  int o, x;
  for(const blk_t *b : f->blks) {
    for(const ins_t *i : b->ins) {
      for(size_t n = 0; n < i->s.size(); n++) {
        const bool addr = n == 0 and (i->op == LOAD or i->op == STORE), sp = i->op == RET or (i->op == CALL and n == 8);
        if(sp_off(i->s[n], o) and not(addr) and not(sp) and not(sp_off(i, x))) {
          e.push_back(o);
        }
      }
    }
  }
  return e;
}
bool pinned(const std::pair<int, int> &fr, const std::vector<int> &esc) {
  return std::any_of(esc.begin(), esc.end(), [&](int o) { return o >= fr.first and o <= fr.second; });
}

/* How far up its caller's stack a function reads or writes, from its own sp: 0 for most RV32 code.
 * On the 68k the first word up there is the return address's, which the program itself never touches. */
static int stack_args(const prog_t &p, const fn_t *g) {
  int o, lowest = p.m68k ? 4 : 0, n = 0;		/* va_start's save area: a7 goes just below the caller's arguments */
  for(const blk_t *b : g->blks) {
    for(const ins_t *i : b->ins) {
      if(i->op == STORE and sp_off(i->s[0], o) and o + i->imm == -4 and i->s[1]->op == PARAM and i->s[1]->imm == 17) {
        lowest = -32;
      }
    }
  }
  for(const blk_t *b : g->blks) {
    for(const ins_t *i : b->ins) {
      if((i->op == LOAD or i->op == STORE) and sp_off(i->s[0], o) and o + i->imm >= 0) {
        n = std::max(n, static_cast<int>(o + i->imm + mem_bytes(i->aa)));
      }
      if(i->op != LOAD and i->op != STORE and i->op != CALL and not(sp_off(i, o)) and i->op != RET) {
        for(const ins_t *s : i->s) {
          if(sp_off(s, o) and o >= lowest) {
            return ALL_ARGS;
          }
        }
      }
      if(i->op == STORE and sp_off(i->s[1], o) and o >= lowest) {
        return ALL_ARGS;
      }
    }
  }
  return n;
}

static int call_stack_args(const prog_t &p, const ins_t *c) {
  int n = c->fn ? c->fn->in_args : 0;
  for(const fn_t *g : p.fns) {
    n = std::max(n, c->fn == nullptr and g->addr_taken ? g->in_args : 0);
  }
  return n;
}

/* A callee-saved register's own value: the parameter, or phis of it and of loads from the
 * slot it is being kept in (gcc saves only around the part of a function that needs it). */
static bool is_saved_reg(ins_t *v, int at) {
  std::set<ins_t*> seen;
  std::vector<ins_t*> st = {v};
  ins_t *reg = nullptr;
  int o = 0;
  while(not(st.empty())) {
    ins_t *i = st.back();
    st.pop_back();
    if(not(seen.insert(i).second)) {
      continue;
    }
    if(i->op == PHI) {
      st.insert(st.end(), i->s.begin(), i->s.end());
    }
    else if(i->op == PARAM and i->imm != 2 and (i->imm < 10 or i->imm > 17) and (reg == nullptr or reg == i)) {
      reg = i;
    }
    else if(not(i->op == LOAD and sp_off(i->s[0], o) and o + i->imm == at)) {
      return false;
    }
  }
  return reg != nullptr;
}

/* Stack words (or parts of them) that are always written whole, and read whole or in part: offset ->
 * bytes, or -1 for bytes that are used in ways that don't nest. */
static std::map<int, int> slots(const fn_t *f) {
  int o = 0;
  std::vector<std::array<int, 3>> v;
  for(const blk_t *b : f->blks) {
    for(const ins_t *i : b->ins) {
      if((i->op == LOAD or i->op == STORE) and sp_off(i->s[0], o)) {
        v.push_back({static_cast<int>(o + i->imm), mem_bytes(i->aa), i->op == STORE});
      }
    }
  }
  std::sort(v.begin(), v.end());
  std::map<int, int> r;
  for(size_t i = 0, j; i < v.size(); i = j) {
    int hi = v[i][0], big = 0;
    for(j = i; j < v.size() and (j == i or v[j][0] < hi); j++) {
      hi = std::max(hi, v[j][0] + v[j][1]);
      big = std::max(big, v[j][1]);
    }
    bool ok = big == hi - v[i][0];
    for(size_t k = i; k < j; k++) {
      ok &= not(v[k][2]) or v[k][1] == big;
    }
    for(size_t k = i; k < j and not(ok); k++) {
      r[v[k][0]] = -1;
    }
    if(ok) {
      r[v[i][0]] = big;
    }
  }
  return r;
}

/* turn a slot into a value; start is what it holds on entry */
static void lift_slot(fn_t *f, int at, int bytes, ins_t *start) {
  int o = 0;
  ssa_up up(f);
  if(start) {
    up.startv[f->entry()] = start;
  }
  std::vector<blk_t*> bl = f->blks;
  auto is = [&](ins_t *i) {
    return (i->op == LOAD or i->op == STORE) and i->fwd == nullptr and sp_off(i->s[0], o) and o + i->imm >= at and o + i->imm < at + bytes;
  };
  for(blk_t *b : bl) {
    for(ins_t *i : b->ins) {
      if(is(i) and i->op == STORE) {
        up.endv[b] = i->s[1];
      }
    }
  }
  for(blk_t *b : bl) {
    ins_t *cur = nullptr;
    std::vector<ins_t*> v = b->ins;
    for(ins_t *i : v) {
      if(not(is(i))) {
        continue;
      }
      if(i->op == STORE) {
        cur = i->s[1];
        i->op = UNDEF;
        i->s.clear();
        continue;
      }
      ins_t *x = cur ? cur : up.at_start(b);
      const int n = mem_bytes(i->aa);
      if(n == 4) {
        i->fwd = x;
      }
      else {					/* the load becomes the field of the value that it read */
        const int d = o + i->imm - at;
        i->op = i->aa == M8S or i->aa == M16S ? BFS : BFU;
        i->s = {x};
        i->aa = 8 * (bytes - d - n);
        i->bb = 8 * n;
        i->imm = 0;
      }
    }
  }
  resolve(f);
}

static bool promote(fn_t *f, prog_t &p) {
  int o = 0;
  std::vector<std::pair<int, int>> outs;	/* what calls may read */
  const std::vector<int> esc = escapes(f);
  std::set<int> saved;
  for(blk_t *b : f->blks) {
    for(ins_t *i : b->ins) {
      if(i->op == STORE and sp_off(i->s[0], o) and is_saved_reg(i->s[1], o + i->imm)) {
        saved.insert(o + i->imm);
      }
      else if(i->op == CALL and sp_off(i->s[8], o)) {
        outs.push_back({o, o + call_stack_args(p, i)});
      }
    }
  }
  std::vector<std::pair<int, int>> go;
  for(auto &e : slots(f)) {
    bool ok = e.second > 0 and e.first < 0;
    bool own = false, pin = false;
    for(auto &fr : f->frames) {
      if(e.first >= fr.first and e.first < fr.second) {
        own = true;
        pin |= pinned(fr, esc);
      }
    }
    ok &= (e.second == 4 and saved.count(e.first)) or (own and not(pin) and std::none_of(outs.begin(), outs.end(), [&](auto &x) { return e.first + e.second > x.first and e.first < x.second; }));
    if(ok) {
      go.push_back(e);
    }
  }
  for(auto &e : go) {
    lift_slot(f, e.first, e.second, nullptr);
    if(saved.count(e.first)) {
      f->unused.insert(e.first);
    }
  }
  return not(go.empty());
}

/* The bits of operand n that matter when only bits d of i's result do. */
static uint32_t bits_of(const ins_t *i, size_t n, uint32_t d) {
  auto below = [](uint32_t x) { return x ? ~0U >> __builtin_clz(x) : 0; };	/* carries go up */
  const bool c = i->s.size() == 2 and i->s[1]->op == CONST and n == 0;
  const uint32_t k = c ? i->s[1]->cval() : 0;
  const int sh = k & 31;
  const uint32_t field = i->bb == 32 ? ~0U : (1U << i->bb) - 1;
  switch(i->op)
    {
    case COPY: case PHI: case XOR: return d;
    case AND: return c ? d & k : d;
    case OR: return c ? d & ~k : d;
    case ANDN: case ORN: return d;
    case ADD: case SUB: case MUL: return below(d);
    case SH1: return n ? below(d) >> 1 : below(d);
    case SH2: return n ? below(d) >> 2 : below(d);
    case SH3: return n ? below(d) >> 3 : below(d);
    case ADDW: case SUBW: return n ? below(d) & 0xffff : below(d);
    case SH1W: case SH2W: case SH3W: return n ? below(d) & 0xffff : below(d);
    case SLL: return c ? d >> sh : n ? 31 : below(d);
    case SRL: return c ? d << sh : n ? 31 : ~0U;
    case SRA: return c ? (d << sh) | (sh and d >> (32 - sh) ? 1U << 31 : 0) : n ? 31 : ~0U;
    case ROL: return c and sh ? (d >> sh) | (d << (32 - sh)) : n ? 31 : ~0U;
    case ROR: return c and sh ? (d << sh) | (d >> (32 - sh)) : n ? 31 : ~0U;
    case REV8: return __builtin_bswap32(d);
    case SEXT8: return (d & 0xff) | (d >> 8 ? 0x80 : 0);
    case SEXT16: return (d & 0xffff) | (d >> 16 ? 0x8000 : 0);
    case BFU: return (d & field) << i->aa;
    case BFS: return ((d & field) | (d & ~field ? 1U << (i->bb - 1) : 0)) << i->aa;
    case MRG8: return n ? d & 0xff : d & ~0xffU;
    case MRG16: return n ? d & 0xffff : d & ~0xffffU;
    case SEL: return n >= 2 ? d : ~0U;
    case STORE: return n == 0 or i->aa == M32 ? ~0U : i->aa == M8U ? 0xff : 0xffff;
    default: return ~0U;
    }
}

/* Drop merges and extensions that only make bits nobody looks at, which is most of them in code
 * for a machine with 16-bit operations on 32-bit registers.  Follows values through calls. */
static bool demanded(prog_t &p) {
  std::map<const ins_t*, uint32_t> need;
  std::vector<std::pair<const ins_t*, fn_t*>> st;
  std::map<const fn_t*, std::vector<std::pair<ins_t*, fn_t*>>> sites, rets;	/* nullptr: calls through pointers */
  std::vector<fn_t*> taken;
  auto want = [&](const ins_t *i, fn_t *f, uint32_t d) {
    uint32_t &n = need[i];
    if(d & ~n) {
      n |= d;
      st.push_back({i, f});
    }
  };
  for(fn_t *f : p.fns) {
    if(f->dead) {
      continue;
    }
    if(f->addr_taken) {
      taken.push_back(f);
    }
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op == CALL) {
          sites[i->fn].push_back({i, f});
        }
        else if(i->op == RET) {
          rets[f].push_back({i, f});
        }
        if(i->op == CALL or i->op == RET or i->op == LOAD or i->op == STORE or i->is_term()) {
          for(size_t n = i->op == CALL ? 8 : i->op == RET ? 3 : 0; n < i->s.size(); n++) {
            want(i->s[n], f, bits_of(i, n, ~0U));
          }
        }
      }
    }
  }
  while(not(st.empty())) {
    const ins_t *i = st.back().first;
    fn_t *f = st.back().second;
    const uint32_t d = need[i];
    st.pop_back();
    if(i->op == PROJ) {
      const fn_t *g = i->s[0]->fn;
      for(const fn_t *h : g ? std::vector<fn_t*>{i->s[0]->fn} : taken) {
        for(auto &r : rets[h]) {
          want(r.first->s[i->imm - 10], r.second, d);
        }
      }
    }
    else if(i->op == PARAM) {
      for(const fn_t *h : {static_cast<const fn_t*>(f), static_cast<const fn_t*>(nullptr)}) {
        if(i->imm >= 10 and i->imm < 18 and (h or f->addr_taken)) {
          for(auto &c : sites[h]) {
            want(c.first->s[i->imm - 10], c.second, d);
          }
        }
      }
    }
    else if(i->op != LOAD and i->op != CALL) {
      for(size_t n = 0; n < i->s.size(); n++) {
        want(i->s[n], f, bits_of(i, n, d));
      }
    }
  }
  bool any = false;
  for(fn_t *f : p.fns) {
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(f->dead or not(need.count(i))) {
          continue;
        }
        const uint32_t d = need[i];
        const int k = i->op == MRG16 or i->op == SEXT16 ? 16 : i->op == MRG8 or i->op == SEXT8 ? 8 : 0;
        ins_t *to = nullptr;
        if(k and d >> k == 0) {
          to = i->s[i->op == MRG8 or i->op == MRG16 ? 1 : 0];
        }
        else if((i->op == MRG8 or i->op == MRG16) and (d & ((1U << k) - 1)) == 0) {
          to = i->s[0];
        }
        else if(i->op == AND and i->s[1]->op == CONST and (d & ~i->s[1]->cval()) == 0) {
          to = i->s[0];
        }
        else if((i->op == OR or i->op == XOR) and i->s[1]->op == CONST and (d & i->s[1]->cval()) == 0) {
          to = i->s[0];
        }
        else if(i->op == BFU and i->aa == 0 and (i->bb == 32 or d >> i->bb == 0)) {
          to = i->s[0];
        }
        ins_t *t = to;
        while(t and t->fwd) {
          t = t->fwd;
        }
        if(t and t != i) {
          i->fwd = t;
          any = true;
        }
      }
    }
    resolve(f);
  }
  return any;
}

/* Pass stack arguments in registers, to functions whose callers are all known.  The callee's slot
 * becomes a parameter, and its callers load the slot just before the call; promote() then finds
 * the store that made it.  The stack keeps its layout, with a word nobody uses. */
static bool reg_args(prog_t &p) {
  std::map<fn_t*, std::vector<std::array<int, 3>>> plan;	/* offset, bytes, argument */
  for(fn_t *f : p.fns) {
    if(f->dead or f->addr_taken or f->addr == p.entry or f->gear < 1 or f->in_args == ALL_ARGS or not(f->entry()->preds.empty())) {
      continue;
    }
    int o = 0;
    bool used[8] = {false};
    std::vector<std::pair<int, int>> outs;
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op == PARAM and i->imm >= 10 and i->imm < 18) {
          used[i->imm - 10] = true;
        }
        if(i->op == CALL and sp_off(i->s[8], o)) {
          outs.push_back({o, o + call_stack_args(p, i)});
        }
      }
    }
    for(auto &e : slots(f)) {
      const int n = std::find(used, used + 8, false) - used;
      if(e.second < 0 or e.first < 4 or n == 8 or std::any_of(outs.begin(), outs.end(), [&](auto &x) { return e.first + e.second > x.first and e.first < x.second; })) {
        continue;
      }
      used[n] = true;
      plan[f].push_back({e.first, e.second, n});
    }
  }
  for(fn_t *f : p.fns) {
    for(blk_t *b : f->blks) {
      for(size_t k = 0; k < b->ins.size() and not(f->dead); k++) {
        ins_t *c = b->ins[k];
        if(c->op != CALL or not(plan.count(c->fn))) {
          continue;
        }
        for(auto &a : plan[c->fn]) {
          ins_t *l = new ins_t(LOAD, {c->s[8]}, a[0]);
          l->aa = a[1] == 4 ? M32 : a[1] == 2 ? M16U : M8U;
          l->blk = b;
          l->pc = c->pc;
          b->ins.insert(b->ins.begin() + k++, l);
          c->s[a[2]] = l;
        }
      }
    }
  }
  for(auto &q : plan) {
    fn_t *f = q.first;
    for(auto &a : q.second) {
      ins_t *x = new ins_t(PARAM, {}, 10 + a[2]);
      x->blk = f->entry();
      f->entry()->ins.insert(f->entry()->ins.begin(), x);
      f->params[10 + a[2]] = x;
      lift_slot(f, a[0], a[1], x);
    }
  }
  return not(plan.empty());
}

/* The frame, once registers are no longer saved in it: as big as gcc made it, and calls leave
 * sp where gcc did. */
static void set_frame(fn_t *f) {
  int lowest = 0;
  for(blk_t *b : f->blks) {
    for(ins_t *i : b->ins) {
      if(i->op == RET and i->s.size() > 4) {
        static const int regs[] = {2, 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
        for(size_t n = 4; n < i->s.size(); n++) {
          if(i->s[n]->op != PARAM or i->s[n]->imm != regs[n - 4]) {
            FILE *bf = fopen("bad.ir", "w");
            dump(f, bf);
            fclose(bf);
            fprintf(stderr, "rvopt: %s: can't follow how x%d is saved and restored\n", f->name.c_str(), regs[n - 4]);
            exit(-1);
          }
        }
        i->s.resize(4);
      }
    }
  }
  for(auto &fr : f->frames) {
    lowest = std::min(lowest, fr.first);
  }
  f->frame = (-lowest + 15) & ~15;
}

/* ---- whole-program: arguments nobody reads, results nobody uses ----
 * The binary doesn't say how many arguments a call has, so every call starts with eight, and hands
 * on whatever its caller got in those registers.  Everything is dead until something that matters
 * needs it, so junk that only goes round in circles between functions goes away too. */
static bool prune_args(prog_t &p) {
  std::set<const ins_t*> live;
  std::vector<std::pair<const ins_t*, fn_t*>> st;
  std::map<const fn_t*, std::vector<std::pair<ins_t*, fn_t*>>> sites, rets;	/* nullptr: calls through pointers */
  std::vector<fn_t*> taken;
  auto need = [&](const ins_t *i, fn_t *f) {
    if(live.insert(i).second) {
      st.push_back({i, f});
    }
  };
  for(fn_t *f : p.fns) {
    if(f->dead) {
      continue;
    }
    if(f->addr_taken) {
      taken.push_back(f);
    }
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op == CALL) {
          sites[i->fn].push_back({i, f});
          for(size_t n = 8; n < i->s.size(); n++) {
            need(i->s[n], f);
          }
        }
        else if(i->op == RET) {
          rets[f].push_back({i, f});
          for(size_t n = 3; n < i->s.size(); n++) {
            need(i->s[n], f);
          }
        }
        else if(i->op == STORE or i->is_term()) {
          for(ins_t *s : i->s) {
            need(s, f);
          }
        }
      }
    }
  }
  while(not(st.empty())) {
    const ins_t *i = st.back().first;
    fn_t *f = st.back().second;
    st.pop_back();
    if(i->op == PROJ) {
      const fn_t *g = i->s[0]->fn;
      for(const fn_t *h : g ? std::vector<fn_t*>{i->s[0]->fn} : taken) {
        for(auto &r : rets[h]) {
          need(r.first->s[i->imm - 10], r.second);
        }
      }
    }
    else if(i->op == PARAM) {
      for(const fn_t *h : {static_cast<const fn_t*>(f), static_cast<const fn_t*>(nullptr)}) {
        if(i->imm >= 10 and i->imm < 18 and (h or f->addr_taken)) {
          for(auto &c : sites[h]) {
            need(c.first->s[i->imm - 10], c.second);
          }
        }
      }
    }
    else {
      for(const ins_t *s : i->s) {
        need(s, f);
      }
    }
  }
  bool ch = false;
  auto drop = [&](ins_t *i, size_t n, fn_t *f) {
    if(i->s[n]->op != UNDEF and not(live.count(i->s[n]))) {
      i->s[n] = undef(f);
      ch = true;
    }
  };
  for(auto &q : sites) {
    for(auto &c : q.second) {
      for(size_t n = 0; n < 8; n++) {
        drop(c.first, n, c.second);
      }
    }
  }
  for(auto &q : rets) {
    for(auto &r : q.second) {
      drop(r.first, 0, r.second);
      drop(r.first, 1, r.second);
      drop(r.first, 2, r.second);
    }
  }
  return ch;
}

/* ---- memory: forward stores and repeated loads along single-entry paths ---- */
static bool in_ro(const prog_t &p, const ins_t *a, int64_t imm) {	/* an address in constant data */
  const uint32_t x = a->cval() + imm;
  return a->is_const() and x >= p.ro_lo and x < p.ro_hi;
}

static bool loads(fn_t *f, prog_t &p) {
  struct ent_t { ins_t *base; int64_t imm; int kind; ins_t *val; bool st; };
  std::map<blk_t*, std::vector<ent_t>> out;
  bool ch = false;
  for(blk_t *b : f->blks) {
    std::vector<ent_t> av;
    if(b->preds.size() == 1 and out.count(b->preds[0])) {
      av = out[b->preds[0]];
    }
    std::vector<ins_t*> v;
    for(ins_t *i : b->ins) {
      if(i->op == LOAD) {
        for(ent_t &e : av) {
          if(e.base != i->s[0] or e.imm != i->imm) {
            continue;
          }
          if(e.kind == i->aa or (e.st and mem_bytes(e.kind) == mem_bytes(i->aa)) or (not(e.st) and mem_bytes(e.kind) == mem_bytes(i->aa))) {
            if(e.kind == i->aa and not(e.st)) {
              i->fwd = e.val;
            }
            else if(i->aa == M32) {
              i->fwd = e.val;
            }
            else if(i->aa == M8S or i->aa == M16S) {
              i->op = i->aa == M8S ? SEXT8 : SEXT16;
              i->s = {e.val};
              i->imm = i->aa = 0;
            }
            else {
              ins_t *k = new ins_t(CONST, {}, i->aa == M8U ? 0xff : 0xffff);
              k->blk = b;
              v.push_back(k);
              i->op = AND;
              i->s = {e.val, k};
              i->imm = i->aa = 0;
            }
            ch = true;
            break;
          }
        }
        if(i->op == LOAD and i->fwd == nullptr) {
          av.push_back({i->s[0], i->imm, i->aa, i, false});
        }
      }
      else if(i->op == STORE) {
        const int n = mem_bytes(i->aa);
        std::vector<ent_t> k;
        for(ent_t &e : av) {
          const bool apart = e.base == i->s[0] and (e.imm + mem_bytes(e.kind) <= i->imm or i->imm + n <= e.imm);
          if(apart or in_ro(p, e.base, e.imm)) {
            k.push_back(e);
          }
        }
        av = k;
        av.push_back({i->s[0], i->imm, i->aa, i->s[1], true});
      }
      else if(i->op == CALL) {
        av.clear();
      }
      v.push_back(i);
    }
    b->ins = v;
    out[b] = av;
  }
  resolve(f);
  return ch;
}

/* ---- inlining ---- */
static int fn_size(const fn_t *f) {
  int n = 0;
  for(const blk_t *b : f->blks) {
    for(const ins_t *i : b->ins) {
      n += i->op != CONST and i->op != PARAM and i->op != PHI and i->op != JMP and i->op != UNDEF;
    }
  }
  return n;
}

static void inline_at(fn_t *f, ins_t *call) {
  fn_t *g = call->fn;
  blk_t *b = call->blk, *rest = f->new_blk();
  const size_t at = std::find(b->ins.begin(), b->ins.end(), call) - b->ins.begin();
  rest->ins.assign(b->ins.begin() + at + 1, b->ins.end());
  b->ins.resize(at);
  for(ins_t *i : rest->ins) {
    i->blk = rest;
  }
  rest->succs = b->succs;
  for(blk_t *s : rest->succs) {
    std::replace(s->preds.begin(), s->preds.end(), b, rest);
  }
  int o = 0;
  for(auto &fr : g->frames) {
    if(not(sp_off(call->s[8], o))) {
      fprintf(stderr, "rvopt: %s: the stack pointer is not a constant distance from where it was\n", f->name.c_str());
      exit(-1);
    }
    f->frames.push_back({fr.first + o, fr.second + o});
    f->unused.erase(f->unused.lower_bound(fr.first + o), f->unused.lower_bound(fr.second + o));
  }
  std::map<blk_t*, blk_t*> bm;
  std::map<ins_t*, ins_t*> im;
  ins_t *und = undef(f);
  for(blk_t *q : g->blks) {
    bm[q] = f->new_blk();
    for(ins_t *i : q->ins) {
      ins_t *n = im[i] = new ins_t(*i);
      n->blk = bm[q];
      if(i->op == PARAM) {
        im[i] = i->imm == 2 ? call->s[8] : i->imm >= 10 and i->imm < 18 ? call->s[i->imm - 10] : und;
      }
    }
  }
  ins_t *r[3] = {new ins_t(PHI), new ins_t(PHI), new ins_t(PHI)};
  for(blk_t *q : g->blks) {
    blk_t *n = bm[q];
    for(blk_t *s : q->succs) {
      n->succs.push_back(bm[s]);
    }
    for(blk_t *s : q->preds) {
      n->preds.push_back(bm[s]);
    }
    for(ins_t *i : q->ins) {
      if(i->op == PARAM) {
        continue;
      }
      ins_t *c = im[i];
      for(ins_t *&s : c->s) {
        s = im.at(s);
      }
      if(c->op == RET) {
        r[0]->s.push_back(c->s[0]);
        r[1]->s.push_back(c->s[1]);
        r[2]->s.push_back(c->s[2]);
        c->op = JMP;
        c->s.clear();
        n->succs = {rest};
        rest->preds.push_back(n);
      }
      n->ins.push_back(c);
    }
  }
  r[0]->blk = r[1]->blk = r[2]->blk = rest;
  for(ins_t *i : rest->ins) {
    if(i->op == PROJ and i->s[0] == call) {
      i->fwd = r[i->imm - 10];
    }
  }
  rest->ins.insert(rest->ins.begin(), r, r + 3);
  ins_t *j = new ins_t(JMP);
  j->blk = b;
  b->ins.push_back(j);
  b->succs = {bm[g->entry()]};
  bm[g->entry()]->preds.push_back(b);
  resolve(f);
  renumber(f);
}

static bool calls_to(const fn_t *f, const fn_t *g, std::set<const fn_t*> &seen) {
  if(not(seen.insert(f).second)) {
    return false;
  }
  for(const blk_t *b : f->blks) {
    for(const ins_t *i : b->ins) {
      if(i->op == CALL and i->fn and (i->fn == g or calls_to(i->fn, g, seen))) {
        return true;
      }
    }
  }
  return false;
}

static fn_t *inline_hot(prog_t &p, double total) {	/* one call; returns the caller */
  std::map<const fn_t*, int> calls;
  for(fn_t *h : p.fns) {
    for(blk_t *c : h->blks) {
      for(ins_t *j : c->ins) {
        calls[j->fn] += not(h->dead) and j->op == CALL;
      }
    }
  }
  for(fn_t *f : p.fns) {
    if(f->dead or g_opt.whole.count(f->name)) {
      continue;
    }
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op != CALL or b->w == 0 or i->fn == nullptr or i->fn == f or i->fn->in_args == ALL_ARGS) {
          continue;
        }
        std::set<const fn_t*> seen;
        if(calls_to(i->fn, i->fn, seen)) {
          continue;
        }
        const int sites = calls[i->fn] + (i->fn->addr_taken ? 2 : 0);
        const int n = fn_size(i->fn);
        bool fp = false;			/* a function constant that inlining would turn into a direct call */
        for(int a = 0; a < 8; a++) {
          fp |= i->s[a]->op == FADDR;
        }
        /* about 6 uops of overhead a call; code costs fetch misses */
        if((sites == 1 and i->fn->gear == 3) or n <= 4 or (b->w * 8 > total * 0.0004 * std::max(1.0, n / 40.0) and n < (fp ? 250 : 90))) {
          if(g_opt.verbose) {
            printf("    inline %s (%d) into %s, %.0f calls\n", i->fn->name.c_str(), n, f->name.c_str(), b->w);
          }
          inline_at(f, i);
          f->gear = std::max(f->gear, 3);
          return f;
        }
      }
    }
  }
  return nullptr;
}

/* ---- loop-invariant code ---- */
static bool licm(fn_t *f) {
  dominators(f);
  bool ch = false;
  for(loop_t *l : loops(f)) {
    std::vector<size_t> ent;
    for(size_t n = 0; n < l->head->preds.size(); n++) {
      if(not(l->body.count(l->head->preds[n]))) {
        ent.push_back(n);
      }
    }
    if(ent.size() != 1) {
      continue;
    }
    blk_t *pre = l->head->preds[ent[0]];
    if(pre->succs.size() != 1) {		/* a place of its own on the entry edge */
      blk_t *n = f->new_blk();
      n->ins = {new ins_t(JMP)};
      n->ins[0]->blk = n;
      n->preds = {pre};
      n->succs = {l->head};
      n->w = pre->wsucc(pre->succs[0] == l->head ? 0 : 1);
      std::replace(pre->succs.begin(), pre->succs.end(), l->head, n);
      l->head->preds[ent[0]] = n;
      pre = n;
      for(loop_t *q = l->parent; q; q = q->parent) {
        q->body.insert(n);
      }
    }
    bool mem = false;
    for(blk_t *b : l->body) {
      for(ins_t *i : b->ins) {
        mem |= i->op == STORE or i->op == CALL;
      }
    }
    bool again = true;
    while(again) {
      again = false;
      for(blk_t *b : f->blks) {
        if(not(l->body.count(b)) or b->w < pre->w) {
          continue;
        }
        for(size_t n = 0; n < b->ins.size(); n++) {
          ins_t *i = b->ins[n];
          bool ok = (i->pure() and i->op != CONST and i->op != UNDEF and i->op != PARAM) or (i->op == LOAD and not(mem) and b == l->head);
          for(ins_t *s : i->s) {
            ok &= not(l->body.count(s->blk));
          }
          if(ok) {
            b->ins.erase(b->ins.begin() + n);
            i->blk = pre;
            pre->ins.insert(pre->ins.end() - 1, i);
            again = ch = true;
            n--;
          }
        }
      }
    }
    delete l;
  }
  renumber(f);
  return ch;
}

/* ---- copy a block for one of its predecessors: jump threading, tail duplication, unrolling ---- */
static blk_t *dup_for(fn_t *f, blk_t *b, blk_t *p) {
  blk_t *n = f->new_blk();
  const size_t e = std::find(b->preds.begin(), b->preds.end(), p) - b->preds.begin();
  std::map<ins_t*, ins_t*> m;
  std::vector<ins_t*> defs;
  for(ins_t *i : b->ins) {
    if(i->op == PHI) {				/* its value on the way in: which may be one b made the last time round */
      ins_t *c = new ins_t(COPY, {i->s[e]});
      c->blk = n;
      n->ins.push_back(c);
      m[i] = c;
      defs.push_back(i);
      continue;
    }
    ins_t *c = new ins_t(*i);
    c->blk = n;
    for(ins_t *&s : c->s) {
      auto it = m.find(s);
      s = it == m.end() ? s : it->second;
    }
    n->ins.push_back(c);
    m[i] = c;
    if(i->has_val() or i->op == CALL) {
      defs.push_back(i);
    }
  }
  n->succs = b->succs;
  for(blk_t *s : b->succs) {
    const size_t k = std::find(s->preds.begin(), s->preds.end(), b) - s->preds.begin();
    s->preds.push_back(n);
    for(ins_t *i : s->ins) {
      if(i->op == PHI) {
        auto it = m.find(i->s[k]);
        i->s.push_back(it == m.end() ? i->s[k] : it->second);
      }
    }
  }
  /* p now goes to the copy */
  for(size_t k = 0; k < p->succs.size(); k++) {
    if(p->succs[k] == b) {
      p->succs[k] = n;
    }
  }
  b->preds.erase(b->preds.begin() + e);
  for(ins_t *i : b->ins) {
    if(i->op == PHI) {
      i->s.erase(i->s.begin() + e);
    }
  }
  n->preds = {p};
  for(ins_t *d : defs) {
    ssa_up up(f);
    up.endv[b] = d;
    up.endv[n] = m[d];
    std::vector<blk_t*> bl = f->blks;
    for(blk_t *u : bl) {
      std::vector<ins_t*> v = u->ins;
      for(ins_t *i : v) {
        for(size_t k = 0; k < i->s.size(); k++) {
          if(i->s[k] != d) {
            continue;
          }
          if(i->op == PHI) {
            if(u->preds[k] != b and not(u->preds[k] == n)) {
              i->s[k] = up.at_end(u->preds[k]);
            }
          }
          else if(u != b) {			/* in n, only the copies above */
            i->s[k] = up.at_start(u);
          }
        }
      }
    }
  }
  for(ins_t *i : n->ins) {
    if(i->op == COPY) {
      i->fwd = i->s[0];
    }
  }
  resolve(f);
  return n;
}

/* the branch ending b, when entered from p: 1 taken, 0 not, -1 unknown */
static int decide(blk_t *b, blk_t *p) {
  const size_t e = std::find(b->preds.begin(), b->preds.end(), p) - b->preds.begin();
  ins_t *t = b->term();
  std::function<bool(ins_t*, uint32_t&, int)> val = [&](ins_t *i, uint32_t &v, int d) {
    if(i->op == PHI and i->blk == b) {
      i = i->s[e];
      if(i->op != CONST) {
        return false;
      }
    }
    if(i->op == CONST) {
      v = i->cval();
      return true;
    }
    uint32_t x = 0, y = 0;
    if(d > 4 or i->blk != b or i->op >= SEL or i->s.empty() or not(val(i->s[0], x, d + 1)) or (i->s.size() > 1 and not(val(i->s[1], y, d + 1)))) {
      return false;
    }
    v = eval(i->op, x, y, i->aa, i->bb);
    return true;
  };
  uint32_t x, y;
  if(val(t->s[0], x, 0) and val(t->s[1], y, 0)) {
    return cond_eval(t->aa, x, y);
  }
  ins_t *a = t->s[0]->op == PHI and t->s[0]->blk == b ? t->s[0]->s[e] : t->s[0];
  ins_t *c = t->s[1]->op == PHI and t->s[1]->blk == b ? t->s[1]->s[e] : t->s[1];
  if((a->blk == b and a->op != CONST and a == t->s[0]) or (c->blk == b and c->op != CONST and c == t->s[1])) {
    return -1;
  }
  std::vector<fact_t> fs;
  blk_t *q = p, *to = b;
  for(int n = 0; n < 6 and q; n++) {
    edge_fact(q, to, fs);
    to = q;
    q = q->preds.size() == 1 ? q->preds[0] : nullptr;
  }
  return implied(fs, t->aa, a, c);
}

static bool thread(fn_t *f, prog_t &p) {
  bool any = false;
  for(int n = 0; n < 60; n++) {
    bool ch = false;
    dominators(f);
    for(blk_t *b : f->blks) {
      if(b->term()->op != BR or b->preds.size() < 2 or b->ins.size() > 24) {
        continue;
      }
      int cost = 0;
      for(ins_t *i : b->ins) {
        cost += i->op != PHI and i->op != CONST and not(i->is_term());
        cost += i->op == CALL ? 100 : 0;
      }
      for(blk_t *q : b->preds) {
        if(q != b and cost <= 8 and q->w > 0 and decide(b, q) >= 0) {
          dup_for(f, b, q);
          ch = true;
          break;
        }
      }
      if(ch) {
        break;
      }
    }
    if(not(ch)) {
      break;
    }
    any = true;
    simplify(f, p);
  }
  return any;
}

/* ---- if-conversion, on the predictor model's mispredicts ---- */
static bool ifconvert(fn_t *f, prog_t &p) {
  bool any = false;
  for(int n = 0; n < 60; n++) {
    bool ch = false;
    for(blk_t *b : f->blks) {
      if(b->term()->op != BR or b->w == 0) {
        continue;
      }
      blk_t *s[2] = {b->succs[0], b->succs[1]}, *j = nullptr;
      bool arm[2] = {false, false};
      auto simple = [&](blk_t *x) {
        if(x->preds.size() != 1 or x->succs.size() != 1 or x == b) {
          return false;
        }
        for(ins_t *i : x->ins) {
          if(not(i->pure() or i->op == JMP)) {
            return false;
          }
        }
        return true;
      };
      for(int k = 0; k < 2; k++) {
        if(simple(s[k]) and s[k]->succs[0] == s[1 - k]) {
          j = s[1 - k];
          arm[k] = true;
          break;
        }
      }
      if(j == nullptr and simple(s[0]) and simple(s[1]) and s[0]->succs[0] == s[1]->succs[0]) {
        j = s[0]->succs[0];
        arm[0] = arm[1] = true;
      }
      if(j == nullptr or j == b) {
        continue;
      }
      double cost = 1;			/* the compare; the branch goes away, or becomes it */
      size_t e[2];
      for(int k = 0; k < 2; k++) {
        blk_t *from = arm[k] ? s[k] : b;
        e[k] = std::find(j->preds.begin(), j->preds.end(), from) - j->preds.begin();
        if(arm[k]) {
          for(ins_t *i : s[k]->ins) {
            cost += (i->op != JMP and i->op != CONST) * (1 - b->wsucc(k) / b->w);	/* runs when it didn't */
          }
        }
      }
      for(ins_t *i : j->ins) {
        cost += i->op == PHI and i->s[e[0]] != i->s[e[1]];
      }
      cost -= 1;
      const double gain = b->mis / b->w * g_opt.mispredict;
      if(gain <= cost) {
        continue;
      }
      if(g_opt.verbose) {
        printf("    if-convert %s B%d: %.0f runs, %.0f mispredicts, gain %.2f cost %.2f\n", f->name.c_str(), b->id, b->w, b->mis, gain, cost);
      }
      ins_t *t = b->term();
      b->ins.pop_back();
      for(int k = 0; k < 2; k++) {
        if(arm[k]) {
          s[k]->ins.pop_back();
          for(ins_t *i : s[k]->ins) {
            i->blk = b;
            b->ins.push_back(i);
          }
        }
      }
      std::vector<std::pair<ins_t*, ins_t*>> nv;
      for(ins_t *i : j->ins) {
        if(i->op == PHI) {
          ins_t *v = i->s[e[0]];
          if(v != i->s[e[1]]) {
            v = new ins_t(SEL, {t->s[0], t->s[1], i->s[e[0]], i->s[e[1]]});
            v->aa = t->aa;
            v->blk = b;
            b->ins.push_back(v);
          }
          nv.emplace_back(i, v);
        }
      }
      t->op = JMP;
      t->s.clear();
      b->ins.push_back(t);
      const size_t hi = std::max(e[0], e[1]), lo = std::min(e[0], e[1]);
      for(auto &q : nv) {
        q.first->s.erase(q.first->s.begin() + hi);
        q.first->s.erase(q.first->s.begin() + lo);
        q.first->s.push_back(q.second);
      }
      j->preds.erase(j->preds.begin() + hi);
      j->preds.erase(j->preds.begin() + lo);
      j->preds.push_back(b);
      b->succs = {j};
      for(int k = 0; k < 2; k++) {
        if(arm[k]) {
          s[k]->preds.clear();
          s[k]->succs.clear();
          s[k]->ins = {new ins_t(JMP)};
        }
      }
      ch = true;
      break;
    }
    if(not(ch)) {
      break;
    }
    any = true;
    renumber(f);
    simplify(f, p);
  }
  return any;
}

/* ---- unroll one-block loops whose values rotate (p = q, q = new): the copies vanish ---- */
/* A one-block loop b becomes b, c1 .. cn, and back to b. */
static void unroll_block(fn_t *f, blk_t *b, int copies) {
  const size_t e = std::find(b->preds.begin(), b->preds.end(), b) - b->preds.begin();
  const size_t back = b->succs[0] == b ? 0 : 1;
  blk_t *x = b->succs[1 - back];
  const size_t xk = std::find(x->preds.begin(), x->preds.end(), b) - x->preds.begin();
  std::vector<blk_t*> cs;
  std::vector<std::map<ins_t*, ins_t*>> ms;		/* b's values as each copy has them */
  std::map<ins_t*, ins_t*> cur;
  std::vector<ins_t*> defs;
  for(ins_t *i : b->ins) {
    if(i->has_val() or i->op == CALL) {
      cur[i] = i;
      defs.push_back(i);
    }
  }
  auto in = [](const std::map<ins_t*, ins_t*> &m, ins_t *v) {
    auto it = m.find(v);
    return it == m.end() ? v : it->second;
  };
  blk_t *p = b;
  for(int n = 0; n < copies; n++) {
    blk_t *c = f->new_blk();
    std::map<ins_t*, ins_t*> m;
    for(ins_t *i : b->ins) {
      if(i->op == PHI) {
        m[i] = in(cur, i->s[e]);
        continue;
      }
      ins_t *k = new ins_t(*i);
      k->blk = c;
      for(ins_t *&s : k->s) {
        s = in(m, s);
      }
      c->ins.push_back(k);
      m[i] = k;
    }
    c->succs = b->succs;
    c->preds = {p};
    p->succs[back] = c;
    x->preds.push_back(c);
    for(ins_t *i : x->ins) {
      if(i->op == PHI) {
        i->s.push_back(in(m, i->s[xk]));
      }
    }
    cs.push_back(c);
    ms.push_back(m);
    cur = m;
    p = c;
  }
  p->succs[back] = b;
  b->preds[e] = p;
  for(ins_t *i : b->ins) {
    if(i->op == PHI) {
      i->s[e] = in(cur, i->s[e]);
    }
  }
  std::set<blk_t*> loop(cs.begin(), cs.end());
  loop.insert(b);
  for(ins_t *d : defs) {				/* uses after the loop */
    ssa_up up(f);
    up.endv[b] = d;
    for(size_t n = 0; n < cs.size(); n++) {
      up.endv[cs[n]] = ms[n].at(d);
    }
    std::vector<blk_t*> bl = f->blks;
    for(blk_t *u : bl) {
      if(loop.count(u)) {
        continue;
      }
      std::vector<ins_t*> v = u->ins;
      for(ins_t *i : v) {
        for(size_t k = 0; k < i->s.size(); k++) {
          if(i->s[k] == d and not(i->op == PHI and loop.count(u->preds[k]))) {
            i->s[k] = i->op == PHI ? up.at_end(u->preds[k]) : up.at_start(u);
          }
        }
      }
    }
  }
}

static bool unroll(fn_t *f, double total) {
  bool any = false;
  std::vector<blk_t*> bl = f->blks;
  for(blk_t *b : bl) {
    const size_t e = std::find(b->preds.begin(), b->preds.end(), b) - b->preds.begin();
    if(e == b->preds.size() or b->succs.size() != 2 or b->succs[0] == b->succs[1] or b->ins.size() > 24 or b->w * b->ins.size() < total * 0.005) {
      continue;
    }
    /* values handed from one phi to the next each time round: after as many copies as the
     * chain is long, every value is back in its own register and the moves are gone */
    int chain = 0;
    for(ins_t *i : b->ins) {
      int n = 0;
      for(ins_t *j = i; j->op == PHI and j->blk == b and j->s[e] != j and n < 4; j = j->s[e]) {
        n++;
      }
      chain = std::max(chain, n);
    }
    if(chain >= 2 and chain < 4) {
      unroll_block(f, b, chain);
      any = true;
    }
  }
  renumber(f);
  return any;
}

/* ---- the driver ---- */
void optimize(prog_t &p) {
  /* the entry code makes up its own sp: from here on it starts with that one */
  fn_t *ent = p.find(p.entry);
  simplify(ent, p);
  bool first = true;
  for(blk_t *b : ent->blks) {
    for(size_t n = 0; n < b->ins.size(); n++) {
      ins_t *i = b->ins[n];
      if(i->op != CALL or not(i->s[8]->is_const())) {
        continue;
      }
      if(first) {
        p.stack = i->s[8]->cval();
        first = false;
      }
      ins_t *&sp = ent->params[2];
      if(sp == nullptr) {
        sp = new ins_t(PARAM, {}, 2);
        sp->blk = ent->entry();
        ent->entry()->ins.insert(ent->entry()->ins.begin(), sp);
        n += b == ent->entry();
      }
      if(i->s[8]->cval() == p.stack) {
        i->s[8] = sp;
      }
    }
  }
  const run_t ref = run(p, false, true);
  if(not(ref.ok)) {
    fprintf(stderr, "rvopt: the program doesn't run to its end before optimizing\n");
    exit(-1);
  }
  double total = 0;
  std::map<fn_t*, double> fw;
  auto profile = [&]() {
    const run_t t = run(p, true);
    (void)t;
    total = 0;
    for(fn_t *f : p.fns) {
      fw[f] = 0;
      for(blk_t *b : f->blks) {
        int n = 0;
        for(ins_t *i : b->ins) {
          n += i->op != CONST and i->op != PARAM and i->op != PHI and i->op != JMP and i->op != UNDEF and i->op != PROJ;
        }
        fw[f] += b->w * n;
      }
      total += fw[f];
    }
  };
  auto check = [&](const char *what) {
    for(fn_t *f : p.fns) {
      verify(f, what);
    }
    const run_t r = run(p, false);
    if(g_opt.verbose) {
      printf("  %-12s %lu uops\n", what, r.uops);
    }
    if(not(r.ok) or r.a2 != ref.a2 or r.sum != ref.sum) {
      fprintf(stderr, "rvopt: wrong result after %s: %08x %08x, expected %08x %08x\n", what, r.a2, r.sum, ref.a2, ref.sum);
      int n = 0;
      for(uint32_t a = p.data_lo & ~3U; a < p.data_hi and n < 8; a += 4) {
        if(memcmp(&r.mem[a], &ref.mem[a], 4)) {
          fprintf(stderr, "  at %x: %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", a, r.mem[a], r.mem[a + 1], r.mem[a + 2], r.mem[a + 3],
                  ref.mem[a], ref.mem[a + 1], ref.mem[a + 2], ref.mem[a + 3]);
          n++;
        }
      }
      FILE *fp = fopen("bad.ir", "w");
      for(fn_t *f : p.fns) {
        dump(f, fp);
      }
      fclose(fp);
      exit(-1);
    }
    profile();
  };
  for(uint32_t a = p.data_lo & ~3U; a < p.data_hi; a += 4) {
    const uint32_t v = ref.mem[a] << 24 | ref.mem[a + 1] << 16 | ref.mem[a + 2] << 8 | ref.mem[a + 3];
    if(v >= p.text_lo and v < p.text_hi and p.find(v) and (p.code_ptrs.count(a) or memcmp(&ref.mem[a], &p.mem[a], 4))) {
      p.end_ptrs.insert(a);
    }
  }
  printf("lifted: %lu uops a2 %08x sum %08x\ndata %x from %x\n", ref.uops, ref.a2, ref.sum, p.data_hi, p.data_lo);
  for(fn_t *f : p.fns) {
    f->in_args = stack_args(p, f);
  }
  profile();
  auto frames = [&]() {				/* as gcc laid them out */
    for(fn_t *f : p.fns) {
      int lo = 0, x = 0;
      for(blk_t *b : f->blks) {
        for(ins_t *i : b->ins) {
          if(sp_off(i, x)) {
            lo = std::min(lo, x);
          }
        }
      }
      f->frames = {{lo, 0}};
    }
  };
  frames();
  /* gears: the functions that make up 99% of the work, the next 0.9%, what ran at all, the rest */
  std::vector<fn_t*> order = p.fns;
  std::stable_sort(order.begin(), order.end(), [&](fn_t *a, fn_t *b) { return fw[a] > fw[b]; });
  double acc = 0;
  for(fn_t *f : order) {
    f->gear = std::min(g_opt.gear, acc < total * 0.99 ? 3 : acc < total * 0.999 ? 2 : fw[f] > 0 ? 1 : 0);
    acc += fw[f];
  }
  /* every gear: the frame has to be understood, since registers are allocated across calls */
  for(fn_t *f : p.fns) {
    f->in_args = stack_args(p, f);
  }
  auto each = [&](const char *name, int gear, const std::function<bool(fn_t*)> &fn) {
    if(not(g_opt.on(name))) {
      return;
    }
    for(fn_t *f : p.fns) {
      if(not(f->dead) and f->gear >= gear and fn(f)) {
        simplify(f, p);
      }
    }
    check(name);
  };
  each("simplify", 0, [&](fn_t*) { return true; });
  if(p.m68k) {				/* sp was still going through phis */
    frames();
  }
  for(fn_t *f : p.fns) {
    f->in_args = stack_args(p, f);
  }
  each("promote", 0, [&](fn_t *f) {
      while(promote(f, p)) {
        simplify(f, p);
      }
      set_frame(f);
      return true;
    });
  auto bits = [&]() {
    while(g_opt.gear >= 1 and g_opt.on("bits") and demanded(p)) {
      for(fn_t *f : p.fns) {
        simplify(f, p);
      }
    }
    check("bits");
  };
  auto prune = [&]() {
    while(prune_args(p)) {
      for(fn_t *f : p.fns) {
        simplify(f, p);
      }
    }
    check("prune");
  };
  prune();
  if(p.m68k) {				/* lea f,a2; jsr (a2) is a direct call by now */
    std::set<const fn_t*> taken;
    for(auto &c : p.code_ptrs) {
      taken.insert(p.find(c.second));
    }
    for(fn_t *f : p.fns) {
      for(blk_t *b : f->blks) {
        for(ins_t *i : b->ins) {
          if(i->op == FADDR) {
            taken.insert(i->fn);
          }
        }
      }
    }
    for(fn_t *f : p.fns) {
      f->addr_taken = taken.count(f);
    }
  }
  for(fn_t *f : p.fns) {
    f->own_args = not(p.m68k) ? 0 : f->in_args == ALL_ARGS ? 4 : std::max(4, f->in_args);
  }
  if(p.m68k and g_opt.gear >= 1 and g_opt.on("args") and reg_args(p)) {
    for(fn_t *f : p.fns) {
      simplify(f, p);
    }
    for(fn_t *f : p.fns) {
      f->in_args = stack_args(p, f);
    }
    for(fn_t *f : p.fns) {
      while(promote(f, p)) {
        simplify(f, p);
      }
      set_frame(f);
      simplify(f, p);
    }
    check("args");
    prune();
  }
  bits();
  each("gf2", 3, [&](fn_t *f) { return gf2(f, p); });
  each("loads", 1, [&](fn_t *f) { return loads(f, p); });
  if(g_opt.gear >= 3 and g_opt.on("inline")) {
    while(fn_t *into = inline_hot(p, total)) {
      simplify(into, p);
      std::set<fn_t*> live = {p.find(p.entry)};		/* forget functions nobody calls any more */
      std::vector<fn_t*> st(live.begin(), live.end());
      for(auto &c : p.code_ptrs) {
        if(live.insert(p.find(c.second)).second) {
          st.push_back(p.find(c.second));
        }
      }
      while(not(st.empty())) {
        fn_t *f = st.back();
        st.pop_back();
        for(blk_t *b : f->blks) {
          for(ins_t *i : b->ins) {
            if(i->fn and live.insert(i->fn).second) {
              st.push_back(i->fn);
            }
          }
        }
      }
      for(fn_t *f : p.fns) {
        f->dead = not(live.count(f));
      }
      profile();
    }
    for(fn_t *f : p.fns) {
      if(not(f->dead)) {
        while(promote(f, p)) {
          simplify(f, p);
        }
        set_frame(f);
        simplify(f, p);
      }
    }
    check("inline");
    prune();
    bits();
    each("gf2", 3, [&](fn_t *f) { return gf2(f, p); });
  }
  for(int n = 0; n < 2; n++) {
    each("loads", 1, [&](fn_t *f) { return loads(f, p); });
    each("thread", 3, [&](fn_t *f) { return thread(f, p); });
    each("ifconvert", 3, [&](fn_t *f) { return ifconvert(f, p); });
    each("licm", 2, [&](fn_t *f) { return licm(f); });
  }
  each("unroll", 3, [&](fn_t *f) { return unroll(f, total); });
}
