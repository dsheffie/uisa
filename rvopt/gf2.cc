/* Linear functions over GF(2): a cone of xors, shifts, constant masks, disjoint ors
 * and lookups in constant tables that are themselves linear (checked entry by
 * entry) is a bit matrix.  Recompute the matrix with fewer operations: xor inputs
 * that the matrix treats alike, then one table lookup for each byte. */
#include <algorithm>
#include <array>
#include <cassert>
#include "ir.hh"

typedef std::array<uint32_t, 32> mat_t;		/* column i: output bits that input bit i flips */
struct form_t {
  bool lin = false;
  uint32_t c = 0;
  std::map<ins_t*, mat_t> m;
  uint32_t support() const {
    uint32_t s = c;
    for(auto &e : m) {
      for(uint32_t x : e.second) {
        s |= x;
      }
    }
    return s;
  }
};

struct gf2_t {
  fn_t *f;
  prog_t &p;
  std::map<ins_t*, form_t> fm;
  gf2_t(fn_t *f, prog_t &p) : f(f), p(p) {}

  form_t leaf(ins_t *i) {
    form_t r;
    uint32_t known0 = 0;
    if(i->op == LOAD) {
      known0 = i->aa == M8U ? ~0xffU : i->aa == M16U ? ~0xffffU : 0;
    }
    mat_t &m = r.m[i];
    for(int b = 0; b < 32; b++) {
      m[b] = (known0 >> b) & 1 ? 0 : 1U << b;
    }
    return r;
  }
  static form_t map(const form_t &a, const std::function<uint32_t(uint32_t)> &g) {	/* g linear */
    form_t r = a;
    r.lin = true;
    r.c = g(a.c);
    for(auto &e : r.m) {
      for(uint32_t &x : e.second) {
        x = g(x);
      }
    }
    return r;
  }
  static form_t sum(const form_t &a, const form_t &b) {
    form_t r = a;
    r.lin = true;
    r.c ^= b.c;
    for(auto &e : b.m) {
      auto it = r.m.find(e.first);
      if(it == r.m.end()) {
        r.m.insert(e);
      }
      else {
        for(int k = 0; k < 32; k++) {
          it->second[k] ^= e.second[k];
        }
      }
    }
    return r;
  }
  uint32_t entry(uint32_t at, int kind) const {
    uint32_t v = 0;
    for(int n = 0; n < mem_bytes(kind); n++) {
      v = v << 8 | p.mem[at + n];
    }
    return kind == M8S ? static_cast<int8_t>(v) : kind == M16S ? static_cast<int16_t>(v) : v;
  }
  bool table(ins_t *i, form_t &r) {		/* LOAD from base + index << n */
    ins_t *a = i->s[0], *ix = nullptr;
    uint32_t base = 0;
    int sh = 0;
    if((a->op == ADD or a->op == SH1 or a->op == SH2) and a->s[0]->is_const()) {
      base = a->s[0]->cval();
      ix = a->s[1];
      sh = a->op == ADD ? 0 : a->op - SH1 + 1;
    }
    else if(a->op == ADD and a->s[1]->is_const()) {
      base = a->s[1]->cval();
      ix = a->s[0];
    }
    if(ix == nullptr or not(fm.count(ix)) or 1 << sh != mem_bytes(i->aa)) {
      return false;
    }
    base += i->imm;
    const form_t &x = fm[ix];
    const uint32_t s = x.support();
    if(s == 0 or s > 0xfff) {
      return false;
    }
    const int nb = 32 - __builtin_clz(s);
    if(base < p.ro_lo or base + (static_cast<uint32_t>(mem_bytes(i->aa)) << nb) > p.ro_hi) {
      return false;
    }
    const uint32_t t0 = entry(base, i->aa);
    uint32_t d[12];
    for(int b = 0; b < nb; b++) {
      d[b] = entry(base + (1U << b << sh), i->aa) ^ t0;
    }
    auto L = [&](uint32_t v) {
      uint32_t o = 0;
      for(int b = 0; b < nb; b++) {
        o ^= (v >> b) & 1 ? d[b] : 0;
      }
      return o;
    };
    for(uint32_t v = 0; v < 1U << nb; v++) {
      if(entry(base + (v << sh), i->aa) != (t0 ^ L(v))) {
        return false;
      }
    }
    r = map(x, L);
    r.c ^= t0;
    return true;
  }
  form_t form(ins_t *i) {
    const bool k = i->s.size() > 1 and i->s[1]->is_const();
    const uint32_t c = k ? i->s[1]->cval() : 0;
    const int sh = c & 31;
    form_t r;
    if(i->op == CONST) {
      r.lin = true;
      r.c = i->cval();
      return r;
    }
    auto F = [&](size_t n) -> const form_t& { return fm.at(i->s[n]); };
    for(ins_t *s : i->s) {
      if(not(fm.count(s))) {
        return leaf(i);		/* a loop-carried source */
      }
    }
    bool ok = true;
    switch(i->op)
      {
      case XOR: r = sum(F(0), F(1)); break;
      case OR: case ADD:
        ok = (F(0).support() & F(1).support()) == 0;
        if(ok) {
          r = sum(F(0), F(1));
        }
        break;
      case AND: ok = k; if(ok) { r = map(F(0), [&](uint32_t v) { return v & c; }); } break;
      case SLL: ok = k; if(ok) { r = map(F(0), [&](uint32_t v) { return v << sh; }); } break;
      case SRL: ok = k; if(ok) { r = map(F(0), [&](uint32_t v) { return v >> sh; }); } break;
      case SRA: case ROR: case ROL:
        ok = k;
        if(ok) {
          r = map(F(0), [&](uint32_t v) { return eval(i->op, v, c, 0, 0); });
        }
        break;
      case BFU: case BFS: case SEXT8: case SEXT16: case REV8:
        r = map(F(0), [&](uint32_t v) { return eval(i->op, v, 0, i->aa, i->bb); });
        break;
      case LOAD: ok = table(i, r); break;
      default: ok = false; break;
      }
    if(ok) {
      for(auto it = r.m.begin(); it != r.m.end(); ) {
        bool z = true;
        for(uint32_t v : it->second) {
          z &= v == 0;
        }
        it = z ? r.m.erase(it) : std::next(it);
      }
      ok = r.m.size() <= 4;
    }
    return ok ? r : leaf(i);
  }

  /* ---- rebuilding ---- */
  std::vector<ins_t*> out;
  ins_t *mk(op_t o, std::vector<ins_t*> s, int aa = 0, int bb = 0, int64_t imm = 0) {
    ins_t *n = new ins_t(o, std::move(s), imm);
    n->aa = aa;
    n->bb = bb;
    out.push_back(n);
    return n;
  }
  ins_t *K(uint32_t v) { return mk(CONST, {}, 0, 0, v); }
  uint32_t mk_table(const mat_t &m, int lo, int n, int bytes) {
    std::vector<uint8_t> t;
    for(uint32_t v = 0; v < 1U << n; v++) {
      uint32_t o = 0;
      for(int b = 0; b < n; b++) {
        o ^= (v >> b) & 1 ? m[lo + b] : 0;
      }
      for(int b = bytes; b-- > 0; ) {
        t.push_back(o >> (8 * b));
      }
    }
    for(uint32_t a = p.ro_lo; a + t.size() <= p.ro_hi; a += 4) {	/* seen before? */
      if(std::equal(t.begin(), t.end(), p.mem.begin() + a)) {
        return a;
      }
    }
    p.ro_lo = (p.ro_lo - t.size()) & ~3U;
    std::copy(t.begin(), t.end(), p.mem.begin() + p.ro_lo);
    if(not(p.train.empty())) {
      std::copy(t.begin(), t.end(), p.train.begin() + p.ro_lo);
    }
    return p.ro_lo;
  }
  static int cost(const ins_t *i) { return i->op != CONST; }
  ins_t *synth(const form_t &r, bool build, int &n) {
    std::vector<std::pair<ins_t*, mat_t>> L(r.m.begin(), r.m.end());
    ins_t *acc = nullptr;
    n = 0;
    auto op = [&](op_t o, std::vector<ins_t*> s, int aa = 0, int bb = 0, int64_t imm = 0) -> ins_t* {
      n++;
      return build ? mk(o, std::move(s), aa, bb, imm) : nullptr;
    };
    auto con = [&](uint32_t v) -> ins_t* { return build ? K(v) : nullptr; };
    bool have = false;
    auto put = [&](ins_t *v) {
      acc = have ? op(XOR, {acc, v}) : v;
      have = true;
    };
    auto bits = [](const mat_t &m) {
      uint32_t a = 0;
      for(int i = 0; i < 32; i++) {
        a |= m[i] ? 1U << i : 0;
      }
      return a;
    };
    std::vector<uint32_t> may(L.size(), ~0U);		/* input bits that can be set */
    for(size_t i = 0; i < L.size(); i++) {
      if(L[i].first->op == LOAD) {
        may[i] = L[i].first->aa == M8U ? 0xff : L[i].first->aa == M16U ? 0xffff : ~0U;
      }
    }
    for(size_t i = 0; i < L.size(); i++) {		/* L[j] acts as L[i] shifted */
      for(size_t j = 0; j < L.size(); j++) {
        const uint32_t a = bits(L[i].second), b = bits(L[j].second);
        if(i == j or b == 0 or a == 0) {
          continue;
        }
        for(int s = -31; s < 32; s++) {
          bool same = true;
          for(int k = 0; k < 32 and same; k++) {
            same = L[j].second[k] == 0 or (k + s >= 0 and k + s < 32 and L[i].second[k + s] == L[j].second[k]);
          }
          if(not(same)) {
            continue;
          }
          ins_t *v = L[j].first;
          const uint32_t dirty = may[j] & ~b, moved = s >= 0 ? dirty << s : dirty >> -s;
          if(moved & a) {			/* bits the matrix ignores would leak in */
            v = op(AND, {v, con(b)});
            may[j] = b;
          }
          if(s) {
            v = op(s > 0 ? SLL : SRL, {v, con(std::abs(s))});
          }
          L[i].first = op(XOR, {L[i].first, v});
          may[i] |= s >= 0 ? may[j] << s : may[j] >> -s;
          L[j].second.fill(0);
          break;
        }
      }
    }
    for(size_t li = 0; li < L.size(); li++) {
      mat_t m = L[li].second;
      ins_t *x = L[li].first;
      while(bits(m)) {
        const uint32_t a = bits(m);
        /* a whole group that just moves: mask and shift */
        int best = 0, bd = 0;
        for(int d = -31; d < 32; d++) {
          int g = 0;
          for(int i = 0; i < 32; i++) {
            g += m[i] and i + d >= 0 and i + d < 32 and m[i] == 1U << (i + d);
          }
          if(g > best) {
            best = g;
            bd = d;
          }
        }
        const int lo = __builtin_ctz(a), left = __builtin_popcount(a);
        if(best > 8 or best == left) {
          uint32_t g = 0;
          for(int i = 0; i < 32; i++) {
            if(m[i] and i + bd >= 0 and i + bd < 32 and m[i] == 1U << (i + bd)) {
              g |= 1U << i;
              m[i] = 0;
            }
          }
          ins_t *v = x;
          if(may[li] & ~g) {
            const uint32_t top = bd < 0 ? may[li] >> -bd << -bd : bd > 0 ? may[li] << bd >> bd : may[li];
            if(top & ~g) {
              v = op(AND, {v, con(g)});
            }
          }
          put(bd ? op(bd > 0 ? SLL : SRL, {v, con(std::abs(bd))}) : v);
          continue;
        }
        const int w = std::min(8, 32 - lo);
        uint32_t o = 0;
        for(int i = lo; i < lo + w; i++) {
          o |= m[i];
        }
        const int by = o <= 0xff ? 1 : o <= 0xffff ? 2 : 4;
        ins_t *ix = x;
        const uint32_t fld = ((1U << w) - 1) << lo;
        if(may[li] & ~fld or lo) {
          ix = lo == 0 ? op(AND, {x, con(0xff)}) : op(BFU, {x}, lo, w);
        }
        const uint32_t base = build ? mk_table(m, lo, w, by) : 0;
        ins_t *at = op(by == 1 ? ADD : by == 2 ? SH1 : SH2, {con(base), ix});
        put(op(LOAD, {at}, by == 1 ? M8U : by == 2 ? M16U : M32));
        for(int i = lo; i < lo + w; i++) {
          m[i] = 0;
        }
      }
    }
    if(not(have)) {
      acc = con(r.c);
    }
    else if(r.c) {
      acc = op(XOR, {acc, con(r.c)});
    }
    return acc;
  }

  bool go() {
    std::map<ins_t*, std::vector<ins_t*>> uses;
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        for(ins_t *s : i->s) {
          uses[s].push_back(i);
        }
        if(i->has_val()) {
          fm[i] = i->op == PHI ? leaf(i) : form(i);
        }
      }
    }
    bool any = false;
    std::set<ins_t*> gone;
    for(size_t bi = f->blks.size(); bi-- > 0; ) {
      blk_t *b = f->blks[bi];
      std::vector<ins_t*> v = b->ins;
      for(size_t n = v.size(); n-- > 0; ) {
        ins_t *i = v[n];
        if(not(fm.count(i)) or not(fm[i].lin) or i->op == CONST or gone.count(i)) {
          continue;
        }
        bool root = false;
        for(ins_t *u : uses[i]) {
          root |= not(fm.count(u)) or not(fm[u].lin);
        }
        if(not(root)) {
          continue;
        }
        /* what dies with it: members of the cone with no use outside */
        std::set<ins_t*> cone = {i};
        std::vector<ins_t*> st = {i};
        bool ch = true;
        while(ch) {
          ch = false;
          for(ins_t *q : std::vector<ins_t*>(cone.begin(), cone.end())) {
            for(ins_t *s : q->s) {
              if(cone.count(s) or not(fm.count(s)) or not(fm[s].lin) or s->op == CONST) {
                /* table addresses are not linear forms, but go with their load */
                if(cone.count(s) or q->op != LOAD or s->op == CONST) {
                  continue;
                }
              }
              bool in = true;
              for(ins_t *u : uses[s]) {
                in &= cone.count(u) or gone.count(u);
              }
              if(in) {
                cone.insert(s);
                ch = true;
              }
            }
          }
        }
        int nw = 0;
        synth(fm[i], false, nw);
        if(nw + 1 >= static_cast<int>(cone.size())) {
          continue;
        }
        if(g_opt.verbose) {
          printf("    %s: linear cone of %zu uops becomes %d\n", f->name.c_str(), cone.size(), nw);
        }
        out.clear();
        ins_t *r = synth(fm[i], true, nw);
        for(ins_t *q : out) {
          q->blk = b;
          q->pc = i->pc;
        }
        const size_t at = std::find(b->ins.begin(), b->ins.end(), i) - b->ins.begin();
        b->ins.insert(b->ins.begin() + at, out.begin(), out.end());
        i->fwd = r;
        gone.insert(cone.begin(), cone.end());
        any = true;
      }
    }
    resolve(f);
    return any;
  }
};

bool gf2(fn_t *f, prog_t &p) {
  gf2_t g(f, p);
  return g.go();
}
