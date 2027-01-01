/* Runs the IR: the check after every pass, and the profile. */
#include <array>
#include <cassert>
#include <cstring>
#include "ir.hh"

/* A small tagged-geometric predictor, to tell hard branches from biased or
 * patterned ones.  The core's is larger; only the ranking matters here. */
struct pred_t {
  static const int T = 4, N = 1024;
  struct ent_t { uint16_t tag = 0; int8_t c = 0; uint8_t u = 0; };
  ent_t t[T][N];
  int8_t base[4096] = {0};
  uint64_t h = 0;
  bool access(uint32_t pc, bool tk) {		/* returns: mispredicted */
    static const int len[T] = {5, 12, 26, 52};
    int hit = -1, idx[T], tag[T];
    for(int i = 0; i < T; i++) {
      const uint64_t g = h & ((1UL << len[i]) - 1);
      const uint64_t f = g ^ (g >> 10) ^ (g >> 20) ^ (g >> 30) ^ (g >> 40) ^ (g >> 50);
      idx[i] = (pc ^ (pc >> 7) ^ f) & (N - 1);
      tag[i] = ((pc >> 3) ^ (f >> 3) ^ (g * 0x9e37)) & 0x3ff;
      if(t[i][idx[i]].tag == tag[i]) {
        hit = i;
      }
    }
    int8_t &c = hit < 0 ? base[pc & 4095] : t[hit][idx[hit]].c;
    const bool wrong = (c >= 0) != tk;
    c = tk ? std::min(3, c + 1) : std::max(-4, c - 1);
    if(wrong) {
      for(int i = hit + 1; i < T; i++) {
        ent_t &e = t[i][idx[i]];
        if(e.u == 0) {
          e.tag = tag[i];
          e.c = tk ? 0 : -1;
          break;
        }
        e.u--;
      }
    }
    else if(hit >= 0 and t[hit][idx[hit]].u < 3) {
      t[hit][idx[hit]].u++;
    }
    h = h << 1 | tk;
    return wrong;
  }
};

struct vm_t {
  prog_t &p;
  std::vector<uint8_t> mem;
  pred_t pred;
  bool prof, sps = false, halted = false, bad = false;
  run_t r;
  std::map<const fn_t*, size_t> size;		/* how many values each function has */
  uint64_t limit = 400000000;
  vm_t(prog_t &p, bool prof) : p(p), mem(prof and not(p.train.empty()) ? p.train : p.mem), prof(prof) {}
  void fail(const char *w, const fn_t *f, const ins_t *i) {
    if(not(bad)) {
      fprintf(stderr, "interp: %s in %s, %%%d (pc %x)\n", w, f->name.c_str(), i->id, i->pc);
    }
    bad = halted = true;
  }
  uint32_t load(uint32_t a, int k) {
    const uint8_t *m = mem.data() + a;
    switch(k)
      {
      case M8U: return m[0];
      case M8S: return static_cast<int8_t>(m[0]);
      case M16U: return m[0] << 8 | m[1];
      case M16S: return static_cast<int16_t>(m[0] << 8 | m[1]);
      default: return static_cast<uint32_t>(m[0]) << 24 | m[1] << 16 | m[2] << 8 | m[3];
      }
  }
  void store(uint32_t a, uint32_t v, int k) {
    uint8_t *m = mem.data() + a;
    const int n = mem_bytes(k);
    for(int i = 0; i < n; i++) {
      m[i] = v >> (8 * (n - 1 - i));
    }
  }
  void call(fn_t *f, const uint32_t *args, uint32_t sp, uint32_t *ret, int depth);
};

void vm_t::call(fn_t *f, const uint32_t *args, uint32_t sp, uint32_t *ret, int depth) {
  const size_t n = size.at(f);
  if(sps) {
    p.sps.insert({f->addr, sp});
  }
  std::vector<uint32_t> v(n, 0xdeadbeefU), t;
  std::map<const ins_t*, std::array<uint32_t, 3>> rets;
  if(depth > 200) {
    fail("too deep", f, f->entry()->term());
    return;
  }
  auto reg = [&](int k) -> uint32_t { return k == 2 ? sp : k >= 10 and k < 18 ? args[k - 10] : 0xbad00000U + k; };
  blk_t *b = f->entry(), *from = nullptr;
  while(not(halted)) {
    if(prof) {
      b->w++;
    }
    size_t k = 0;
    if(b->ins[0]->op == PHI) {
      size_t e = 0;
      while(b->preds[e] != from) {
        e++;
      }
      t.clear();
      for(; b->ins[k]->op == PHI; k++) {
        t.push_back(v[b->ins[k]->s[e]->id]);
      }
      for(size_t j = 0; j < k; j++) {
        v[b->ins[j]->id] = t[j];
      }
    }
    blk_t *nx = nullptr;
    for(; k < b->ins.size() and not(halted); k++) {
      ins_t *i = b->ins[k];
      const uint32_t x = i->s.size() > 0 ? v[i->s[0]->id] : 0, y = i->s.size() > 1 ? v[i->s[1]->id] : 0;
      uint32_t o = 0;
      if(i->op != CONST and i->op != PROJ and i->op != PARAM and i->op != JMP and i->op != COPY and i->op != UNDEF) {
        r.uops++;
      }
      switch(i->op)
        {
        case CONST: case FADDR: o = i->imm; break;
        case PARAM: o = reg(i->imm); break;
        case UNDEF: o = 0xdeadbeefU; break;
        case SEL: o = cond_eval(i->aa, x, y) ? v[i->s[2]->id] : v[i->s[3]->id]; break;
        case LOAD: case STORE: {
          const uint32_t a = x + i->imm;
          const int n = mem_bytes(i->aa);
          if(a % n and a < mem.size() - 4 and p.m68k and i->pc) {	/* legal there: lift68k.cc splits it next time */
            int &al = p.split[i->pc];
            const int was = al;
            al = a & 1 or al == 1 ? 1 : 2;
            p.resplit |= was != al;
          }
          else if(a >= mem.size() - 4 or a % n) {
            fail("bad address", f, i);
            break;
          }
          if(i->op == LOAD) {
            o = load(a, i->aa);
          }
          else {
            store(a, y, i->aa);
          }
          break;
        }
        case CALL: {
          uint32_t aa[8], rr[3] = {0, 0, 0};
          for(int j = 0; j < 8; j++) {
            aa[j] = v[i->s[j]->id];
          }
          fn_t *g = i->fn ? i->fn : p.find(v[i->s[9]->id]);
          if(g == nullptr) {
            fail("call to nowhere", f, i);
            break;
          }
          call(g, aa, v[i->s[8]->id], rr, depth + 1);
          rets[i] = {rr[0], rr[1], rr[2]};
          break;
        }
        case PROJ: {
          o = rets[i->s[0]][i->imm - 10];
          break;
        }
        case BR: {
          const bool tk = cond_eval(i->aa, x, y);
          nx = b->succs[tk ? 0 : 1];
          if(prof) {
            b->wt += tk;
            b->mis += pred.access(i->pc ? i->pc >> 2 : i->id, tk);
          }
          break;
        }
        case JMP: nx = b->succs[0]; break;
        case RET: {
          static const int saved[] = {2, 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
          if(v[i->s[3]->id] != reg(1)) {
            fail("return to the wrong place", f, i);
          }
          for(size_t j = 4; j < i->s.size(); j++) {
            if(v[i->s[j]->id] != reg(saved[j - 4])) {
              fail("a saved register changed", f, i);
            }
          }
          ret[0] = x;
          ret[1] = y;
          ret[2] = v[i->s[2]->id];
          return;
        }
        case HALT:
          r.a2 = v[i->s[2]->id];
          if(i->imm) {
            fail("reached something that wasn't translated", f, i);
          }
          halted = true;
          break;
        default: o = eval(i->op, x, y, i->aa, i->bb); break;
        }
      v[i->id] = o;
    }
    if(r.uops > limit) {
      fail("still running", f, b->term());
    }
    from = b;
    b = nx;
  }
}

run_t run(prog_t &p, bool prof, bool sps) {
  std::map<const fn_t*, size_t> size;
  for(fn_t *f : p.fns) {
    int n = 0;
    for(blk_t *b : f->blks) {
      if(prof) {
        b->w = b->wt = b->mis = 0;
      }
      for(ins_t *i : b->ins) {
        i->id = n++;
      }
    }
    size[f] = n;
  }
  static vm_t *vm = nullptr;
  delete vm;
  vm = new vm_t(p, prof);
  vm_t &m = *vm;
  m.sps = sps;
  m.size = size;
  uint32_t args[8] = {0}, ret[3];
  m.call(p.find(p.entry), args, p.stack, ret, 0);
  m.r.ok = m.halted and not(m.bad);
  m.r.sum = data_sum(m.mem.data(), p.data_lo, p.data_hi);
  m.r.mem = m.mem;
  return m.r;
}
