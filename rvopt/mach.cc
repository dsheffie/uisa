/* IR -> uisa assembly: covering, constant placement, out of SSA, scheduling,
 * post-increments, register allocation across the whole program, block layout. */
#include <algorithm>
#include <sstream>
#include <fstream>
#include <cassert>
#include <cstring>
#include "ir.hh"
#include "isa.hh"
#include "emit.h"		/* ucc's emitter */

/* vregs 0..47 are the registers themselves: x0-x31, d0-d7, a0-a7 */
static const int NPHYS = 48, NGPR = 32, SP = 2;
enum { MV = NUM_OPS, LI, LDP, STP, PCOPY, LFA };	/* LI: imm.  LDP/STP: post-increment by bb */

struct mop_t {
  int op = 0, d = -1, d2 = -1, aa = 0, bb = 0;
  int64_t imm = 0;
  bool use_imm = false;			/* the last source is imm */
  std::vector<int> s, dl;		/* PCOPY: dl <- s */
  std::set<int> clob;
  fn_t *fn = nullptr;
};

struct mblk_t {
  std::vector<mop_t> ops;
  std::vector<int> succs, preds;
  double w = 0, wt = 0;
  std::set<int> in, out;
};

static int li_cost(uint32_t c) {
  Emitter e;
  e.li("x1", c);
  return c ? e.out.size() : 0;
}

static const isa_const_t *const_form(int o, uint32_t c) {
  for(const isa_const_t &t : ISA_CONST) {
    if(t.op == o and t.k == c) {
      return &t;
    }
  }
  return nullptr;
}
static bool is_shift(int o) { return o == SLL or o == SRL or o == SRA or o == ROL or o == ROR; }
static const isa_imm_t *imm_form(int o, int64_t v) {	/* spec immediates are sign- or zero-extended as their range says */
  auto it = ISA_IMM.find(o);
  return it != ISA_IMM.end() and it->second.fits(v) ? &it->second : nullptr;
}
/* can constant c be the second operand of o without a register? */
static bool imm_ok(int o, uint32_t c) {
  return c == 0 or is_shift(o) or imm_form(o, static_cast<int32_t>(c)) or const_form(o, c);
}

/* ---- covering: the spec's instructions that do the work of several, largest first ---- */
struct cover_t {
  fn_t *f;
  ins_t *a = nullptr, *b = nullptr;		/* what the leaves matched */
  const isa_tile_t *t = nullptr;
  ins_t *konst(uint32_t v) {
    ins_t *c = new ins_t(CONST, {}, v);
    c->blk = f->entry();
    return c;
  }
  static uint32_t ones(const ins_t *i) {	/* the bits that can be set */
    switch(i->op)
      {
      case CONST: return i->cval();
      case LOAD: return i->aa == M8U ? 0xff : i->aa == M16U ? 0xffff : ~0U;
      case BFU: return i->bb >= 32 ? ~0U : (1U << i->bb) - 1;
      case AND: return i->s[1]->is_const() ? i->s[1]->cval() : ~0U;
      default: return ~0U;
      }
  }
  static size_t skip(const std::vector<int> &p, size_t n) {
    const int o = p[n++];
    for(int k = o < 0 ? 0 : o == SEXT8 or o == SEXT16 ? 1 : 2; k > 0; k--) {
      n = skip(p, n);
    }
    return n;
  }
  bool match(size_t n, ins_t *i) {
    const int o = t->pat[n];
    if(o == LEAF_A or o == LEAF_B) {
      ins_t *&l = o == LEAF_A ? a : b;
      l = i;
      return true;
    }
    if(o == LEAF_K) {
      size_t k = std::count(t->pat.begin(), t->pat.begin() + n, LEAF_K);
      return i->is_const(t->k[k]);
    }
    const size_t x = n + 1, y = skip(t->pat, x);
    if(i->op != o) {				/* an and that would change nothing */
      return o == AND and t->pat[y] == LEAF_K and
             not(ones(i) & ~t->k[std::count(t->pat.begin(), t->pat.begin() + y, LEAF_K)]) and match(x, i);
    }
    if(i->s.size() == 1) {
      return match(x, i->s[0]);
    }
    return (match(x, i->s[0]) and match(y, i->s[1])) or (is_comm(i->op) and match(x, i->s[1]) and match(y, i->s[0]));
  }
  ins_t *build(size_t &n, ins_t *r, std::vector<ins_t*> &o) {	/* the tile as simple operations, for r */
    const int op = t->pat[n++];
    if(op == LEAF_A or op == LEAF_B) {
      return r->s[op == LEAF_A ? 0 : 1];
    }
    if(op == LEAF_K) {
      return konst(t->k[std::count(t->pat.begin(), t->pat.begin() + n - 1, LEAF_K)]);
    }
    ins_t *i = new ins_t(static_cast<op_t>(op));
    i->blk = r->blk;
    i->s.push_back(build(n, r, o));
    if(op != SEXT8 and op != SEXT16) {
      i->s.push_back(build(n, r, o));
    }
    o.push_back(i);
    return i;
  }
  /* selection one operation at a time: what RV32IM has no instruction for becomes what it does have */
  void split() {
    for(blk_t *q : f->blks) {
      std::vector<ins_t*> o;
      auto add = [&](op_t op, ins_t *x, ins_t *y) {
        ins_t *n = new ins_t(op, {x, y});
        n->blk = q;
        o.push_back(n);
        return n;
      };
      for(ins_t *i : q->ins) {
        ins_t *x = i->s.empty() ? nullptr : i->s[0];
        if(i->op == AND and i->s[1]->is_const(0xffff)) {
          i->op = BFU;
          i->bb = 16;
        }
        const op_t op = i->op;
        if(op == BFU and i->aa == 0 and imm_form(AND, (1U << i->bb) - 1)) {
          i->op = AND;
          i->s = {x, konst((1U << i->bb) - 1)};
        }
        else if(op == BFU and i->aa + i->bb == 32) {
          i->op = SRL;
          i->s = {x, konst(i->aa)};
        }
        else if(op == BFU and imm_form(AND, (1U << i->bb) - 1)) {
          i->s = {add(SRL, x, konst(i->aa)), konst((1U << i->bb) - 1)};
          i->op = AND;
        }
        else if(op == BFU or op == BFS or op == SEXT8 or op == SEXT16) {
          const int bb = op == SEXT8 ? 8 : op == SEXT16 ? 16 : i->bb, aa = op == BFU or op == BFS ? i->aa : 0;
          if(aa + bb < 32) {
            x = add(SLL, x, konst(32 - aa - bb));
          }
          i->op = op == BFU ? SRL : SRA;
          i->s = {x, konst(32 - bb)};
        }
        else if((op == ROR or op == ROL) and i->s[1]->is_const()) {
          const uint32_t k = (op == ROR ? i->s[1]->cval() : 32 - i->s[1]->cval()) & 31;
          if(k) {
            i->s = {add(SRL, x, konst(k)), add(SLL, x, konst(32 - k))};
            i->op = OR;
          }
        }
        o.push_back(i);
      }
      q->ins = o;
    }
  }

  /* ---- sketches: an expression as text, and a cheaper one for it from sketch.py ---- */
  std::map<const ins_t*, uint32_t> can = {};		/* the bits that can be set */
  void known() {
    for(bool ch = true; ch; ) {
      ch = false;
      for(blk_t *q : f->blks) {
        for(ins_t *i : q->ins) {
          uint32_t v = ~0U;
          auto c = [&](size_t n) { return i->s[n]->op == CONST ? i->s[n]->cval() : can[i->s[n]]; };
          const uint32_t k = i->s.size() > 1 and i->s[1]->is_const() ? i->s[1]->cval() & 31 : 32;
          auto upto = [](uint32_t m) { return m ? ~0U >> __builtin_clz(m) : 0; };
          switch(i->op)
            {
            case LOAD: case BFU: v = ones(i); break;
            case AND: v = c(0) & c(1); break;
            case OR: case XOR: v = c(0) | c(1); break;
            case SLT: case SLTU: v = 1; break;
            case SRL: v = k < 32 ? c(0) >> k : upto(c(0)); break;
            case SLL: v = k < 32 ? c(0) << k : ~0U; break;
            case ADD: v = (upto(c(0)) | upto(c(1))) >> 31 ? ~0U : (upto(c(0)) | upto(c(1))) * 2 + 1; break;
            case CZEQZ: case CZNEZ: v = c(0); break;
            case SEL: v = c(2) | c(3); break;
            case PHI:
              v = 0;
              for(size_t n = 0; n < i->s.size(); n++) {
                v |= c(n);
              }
              break;
            default: break;
            }
          ch |= (can[i] | v) != can[i];
          can[i] |= v;
        }
      }
    }
  }
  static bool simple(const ins_t *i) {
    return i->op < CONST and i->op != DIV and i->op != DIVU and i->op != REM and i->op != REMU and i->op != MULH and i->op != MULHU;
  }
  void sketch(FILE *fp, const std::map<std::string, std::string> &tab) {
    known();
    std::map<const ins_t*, int> uses;
    for(blk_t *q : f->blks) {
      for(ins_t *i : q->ins) {
        for(ins_t *x : i->s) {
          uses[x]++;
        }
      }
    }
    std::set<const ins_t*> gone;
    for(blk_t *q : f->blks) {
      for(size_t at = q->ins.size(); at-- > 0; ) {
        ins_t *r = q->ins[at];
        if(gone.count(r) or not(simple(r) or r->op == BR)) {
          continue;
        }
        std::set<ins_t*> in = {r};
        for(bool ch = true; ch and in.size() < 7; ) {	/* nearest first */
          ch = false;
          for(ins_t *i : std::vector<ins_t*>(in.begin(), in.end())) {
            for(ins_t *x : i->s) {
              if(in.size() < 7 and not(in.count(x)) and simple(x) and x->blk == q and uses[x] == 1) {
                in.insert(x);
                ch = true;
              }
            }
          }
        }
        if(in.size() < 2) {
          continue;
        }
        std::vector<ins_t*> leaf;
        std::string t, body;
        std::map<const ins_t*, int> num;
        char buf[64];
        std::function<std::string(ins_t*)> ref = [&](ins_t *i) {
          if(i->op == CONST) {
            snprintf(buf, sizeof(buf), "#%x", i->cval());
            return std::string(buf);
          }
          if(in.count(i)) {
            return "t" + std::to_string(num.at(i));
          }
          size_t k = std::find(leaf.begin(), leaf.end(), i) - leaf.begin();
          if(k == leaf.size()) {
            leaf.push_back(i);
          }
          return "L" + std::to_string(k);
        };
        for(ins_t *i : q->ins) {
          if(in.count(i)) {
            body += std::string(";") + g_op_names[i->op] + "," + std::to_string(i->aa) + "," + std::to_string(i->bb);
            for(ins_t *x : i->s) {
              body += "," + ref(x);
            }
            const int n = num.size();
            num[i] = n;
          }
        }
        for(ins_t *l : leaf) {
          snprintf(buf, sizeof(buf), "%s%x", t.empty() ? "" : ",", can[l]);
          t += buf;
        }
        t += body;
        if(leaf.empty() or leaf.size() > 4) {
          continue;
        }
        if(fp) {
          fprintf(fp, "%.0f %s %s\n", q->w, f->name.c_str(), t.c_str());
        }
        auto a = tab.find(t);
        if(a == tab.end()) {
          continue;
        }
        /* the answer has the same form; its last operation takes r's place */
        std::vector<ins_t*> val, fresh;
        std::stringstream ss(a->second);
        std::string one;
        while(std::getline(ss, one, ';')) {
          std::stringstream sf(one);
          std::string w;
          std::getline(sf, w, ',');
          ins_t *n = new ins_t(static_cast<op_t>(std::find_if(g_op_names, g_op_names + NUM_OPS, [&](const char *x) { return w == x; }) - g_op_names));
          assert(n->op < NUM_OPS);
          std::getline(sf, w, ',');
          n->aa = std::stoi(w);
          std::getline(sf, w, ',');
          n->bb = std::stoi(w);
          while(std::getline(sf, w, ',')) {
            const std::string v = w.substr(1);
            n->s.push_back(w[0] == '#' ? konst(std::stoul(v, nullptr, 16)) : w[0] == 'L' ? leaf.at(std::stoi(v)) : val.at(std::stoi(v)));
          }
          n->blk = q;
          val.push_back(n);
          fresh.push_back(n);
        }
        r->op = fresh.back()->op;
        r->aa = fresh.back()->aa;
        r->bb = fresh.back()->bb;
        r->s = fresh.back()->s;
        fresh.pop_back();
        q->ins.insert(q->ins.begin() + at, fresh.begin(), fresh.end());
        in.erase(r);
        gone.insert(in.begin(), in.end());
      }
    }
  }
  void go() {
    for(blk_t *q : f->blks) {			/* first undo the choices gcc made */
      std::vector<ins_t*> o;
      for(ins_t *i : q->ins) {
        for(const isa_tile_t &x : ISA_TILES) {
          if(x.op == i->op and x.pat[0] != i->op) {
            size_t n = 0;
            t = &x;
            ins_t *e = build(n, i, o);
            i->op = e->op;
            i->s = e->s;
            o.pop_back();
            break;
          }
        }
        o.push_back(i);
      }
      q->ins = o;
    }
    if(g_opt.select == "single") {
      split();
      return;
    }
    for(blk_t *q : f->blks) {
      for(ins_t *i : q->ins) {
        if(i->op == ROL and i->s[1]->is_const()) {	/* there is no roli */
          i->op = ROR;
          i->s[1] = konst((32 - i->s[1]->cval()) & 31);
        }
        for(const isa_tile_t &x : ISA_TILES) {
          t = &x;
          if(match(0, i) and not(b->is_const() and i->s[1]->is_const() and imm_ok(i->op, i->s[1]->cval()))) {
            i->op = static_cast<op_t>(x.op);
            i->s = {a, b};
            break;
          }
        }
      }
    }
  }
};

struct gen_t {
  prog_t &p;
  fn_t *f;
  std::vector<mblk_t> mb;
  std::vector<uint64_t> allow;		/* registers each vreg may take */
  std::map<const ins_t*, int> vr;
  std::map<fn_t*, std::set<int>> &clob;
  int F = 0, spill = 0;				/* F: how far below the incoming sp this function keeps it */
  bool recursive = false;
  uint32_t *low = nullptr;			/* next free byte of the area at address 0 */
  std::set<int> remat_done;
  std::vector<int> color;
  FILE *fp;
  gen_t(prog_t &p, fn_t *f, std::map<fn_t*, std::set<int>> &clob, FILE *fp) : p(p), f(f), clob(clob), fp(fp) {}

  static uint64_t all() {
    uint64_t m = (1UL << NPHYS) - 1;
    return m & ~5UL;			/* not x0, x2 */
  }
  int nv(uint64_t a = all()) {
    allow.push_back(a);
    return allow.size() - 1;
  }
  void split_edges() {
    std::vector<blk_t*> bl = f->blks;
    for(blk_t *b : bl) {
      for(size_t k = 0; b->succs.size() > 1 and k < b->succs.size(); k++) {
        blk_t *s = b->succs[k];
        if(s->preds.size() > 1 and s->ins[0]->op == PHI) {
          blk_t *n = f->new_blk();
          n->ins = {new ins_t(JMP)};
          n->ins[0]->blk = n;
          n->preds = {b};
          n->succs = {s};
          n->w = b->wsucc(k);
          b->succs[k] = n;
          *std::find(s->preds.begin(), s->preds.end(), b) = n;
        }
      }
    }
  }
  static bool sp_off(const ins_t *i, int &off) {
    if(i->op == PARAM and i->imm == SP) {
      off = 0;
      return true;
    }
    if(i->op == ADD and i->s[1]->is_const() and sp_off(i->s[0], off)) {
      off += static_cast<int32_t>(i->s[1]->cval());
      return true;
    }
    return false;
  }

  /* ---- selection ---- */
  void select() {
    dominators(f);
    std::vector<loop_t*> ls = loops(f);
    auto home = [&](blk_t *b) {		/* where a constant used in b is best made: outside its loops */
      blk_t *h = b;
      for(loop_t *l : ls) {		/* innermost first */
        blk_t *d = l->head->idom;
        if(f->gear >= 2 and l->body.count(h) and d and d->w <= h->w) {
          h = d;
        }
      }
      return h;
    };
    /* constants that need registers: value -> homes */
    std::map<uint32_t, std::set<blk_t*>> need;
    std::map<uint32_t, std::vector<std::pair<blk_t*, int>>> made;
    struct plan_t { std::vector<std::pair<uint32_t, bool>> ks; };
    auto base_hi = [](uint32_t a) { return (a + 0x800) & ~0xfffU; };
    auto wants = [&](ins_t *i, const std::function<void(uint32_t, blk_t*)> &w) {
      for(size_t n = 0; n < i->s.size(); n++) {
        ins_t *s = i->s[n];
        if(s->op != CONST) {
          continue;
        }
        if(i->op == PHI) {
          if(li_cost(s->cval()) == 2) {
            w(s->cval(), i->blk->preds[n]);
          }
          continue;
        }
        if(s->cval() == 0) {
          continue;
        }
        int o;
        if(i->op == CALL or i->op == RET or i->op == HALT) {
          continue;			/* made straight into the argument register */
        }
        if(sp_off(i, o) or (n == 1 and i->op < SEL and imm_ok(i->op, s->cval()))) {
          continue;
        }
        if(i->op == SEL and n == 1 and ISA_CMPI.fits(s->cval())) {
          continue;
        }
        if(n == 0 and (i->op == LOAD or i->op == STORE)) {
          w(base_hi(s->cval() + i->imm), i->blk);
          continue;
        }
        w(s->cval(), i->blk);
      }
    };
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        wants(i, [&](uint32_t v, blk_t *at) { if(v) { need[v].insert(home(at)); } });
      }
    }
    mb.resize(f->blks.size());
    std::map<blk_t*, std::vector<mop_t>> front;
    for(auto &e : need) {
      std::set<blk_t*> hs = e.second;
      if(hs.size() > 1) {
        double sum = 0;
        blk_t *d = nullptr;
        for(blk_t *h : hs) {
          sum += h->w;
          if(d == nullptr) {
            d = h;
          }
          while(not(dominates(d, h))) {
            d = d->idom;
          }
        }
        if(d->w <= sum or f->gear == 0) {
          hs = {d};
        }
      }
      for(blk_t *h : hs) {
        bool have = false;
        for(blk_t *o : hs) {
          have |= o != h and dominates(o, h);
        }
        if(have) {
          continue;
        }
        mop_t m;
        m.op = LI;
        m.imm = e.first;
        m.d = nv();
        made[e.first].emplace_back(h, m.d);
        front[h].push_back(m);
      }
    }
    auto kreg = [&](uint32_t v, blk_t *b) {
      if(v == 0) {
        return 0;
      }
      for(auto &q : made[v]) {
        if(dominates(q.first, b)) {
          return q.second;
        }
      }
      fprintf(stderr, "rvopt: constant %x has no register in %s\n", v, f->name.c_str());
      abort();
    };
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        int o;
        if(i->has_val() and i->op != CONST and i->op != CALL and not(sp_off(i, o) and i->op == PARAM)) {
          vr[i] = nv();
        }
      }
    }
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op == CALL) {
          int o = 0;
          if(not(sp_off(i->s[8], o))) {
            fprintf(stderr, "rvopt: %s: the stack pointer is not a constant distance from where it was\n", f->name.c_str());
            exit(-1);
          }
          F = tail(b, i) ? F : std::max(F, -o);
        }
      }
    }
    for(int k = NGPR - g_opt.keep; limited and k < NGPR; k++) {
      kept[k] = nv();
    }
    for(blk_t *b : f->blks) {
      mblk_t &m = mb[b->id];
      m.w = b->w;
      m.wt = b->wt;
      for(blk_t *s : b->succs) {
        m.succs.push_back(s->id);
      }
      for(blk_t *s : b->preds) {
        m.preds.push_back(s->id);
      }
      std::vector<mop_t> head;
      mop_t par;
      par.op = PCOPY;
      if(b->id == 0) {
        for(auto &k : kept) {
          par.dl.push_back(k.second);
          par.s.push_back(k.first);
        }
      }
      for(ins_t *i : b->ins) {
        int o = 0;
        mop_t q;
        q.op = i->op;
        q.aa = i->aa;
        q.bb = i->bb;
        q.imm = i->imm;
        q.fn = i->fn;
        if(vr.count(i)) {
          q.d = vr[i];
        }
        if(i->op == CONST or i->op == PHI or i->op == UNDEF) {
          continue;
        }
        if(i->op == PARAM) {
          if(i->imm != SP) {
            par.dl.push_back(q.d);
            par.s.push_back(i->imm);
          }
          continue;
        }
        if(b->id == 0 and not(par.dl.empty())) {
          m.ops.push_back(par);
          par.dl.clear();
        }
        if(i->op == FADDR) {
          q.op = LFA;
          m.ops.push_back(q);
          continue;
        }
        if(sp_off(i, o)) {
          q.op = ADD;
          q.s = {SP};
          q.use_imm = true;
          q.imm = o + F;
          m.ops.push_back(q);
          continue;
        }
        if(i->op == PROJ) {
          q.op = PCOPY;
          q.d = -1;
          q.dl = {vr[i]};
          q.s = {static_cast<int>(i->imm)};
          m.ops.push_back(q);
          continue;
        }
        auto src = [&](size_t n) {
          if(i->s[n]->op == PARAM and i->s[n]->imm == SP) {	/* the stack pointer the function was called with */
            mop_t t;
            t.op = ADD;
            t.d = nv();
            t.s = {SP};
            t.use_imm = true;
            t.imm = F;
            m.ops.push_back(t);
            return t.d;
          }
          return i->s[n]->op == CONST ? kreg(i->s[n]->cval(), b) : vr.at(i->s[n]);
        };
        if(i->op == CALL or i->op == RET or i->op == HALT) {
          mop_t c;
          c.op = PCOPY;
          q.s.clear();
          const size_t na = i->op == CALL ? 8 : 3;
          for(size_t n = 0; n < na; n++) {
            if(i->s[n]->op == UNDEF) {
              continue;
            }
            q.s.push_back(10 + n);
            if(i->s[n]->op == CONST) {
              mop_t l;
              l.op = LI;
              l.d = 10 + n;
              l.imm = i->s[n]->cval();
              head.push_back(l);		/* after the copies */
            }
            else {
              c.dl.push_back(10 + n);
              c.s.push_back(src(n));
            }
          }
          int tgt = -1;
          if((i->op == CALL and i->fn == nullptr)) {
            tgt = vr.at(i->s[9]);
          }
          if(i->op == RET) {
            tgt = vr.at(i->s[3]);
          }
          const ins_t *ret = i->op == CALL ? tail(b, i) : nullptr;
          if(ret) {
            c.dl.push_back(1);
            c.s.push_back(vr.at(ret->s[3]));
            q.s.push_back(1);
            q.bb = 1;
          }
          if(i->op == RET or ret) {
            for(auto &k : kept) {
              c.dl.push_back(k.first);
              c.s.push_back(k.second);
              q.s.push_back(k.first);
            }
          }
          if(not(c.dl.empty())) {
            m.ops.push_back(c);
          }
          for(mop_t &l : head) {
            m.ops.push_back(l);
          }
          head.clear();
          if(tgt >= 0) {
            q.s.push_back(tgt);
          }
          if(i->op == CALL) {
            sp_off(i->s[8], o);
            q.bb = ret != nullptr;
            q.imm = o + F;		/* above F, in a function something deeper was inlined into */
            if(i->fn) {
              q.clob = clob.at(i->fn);
            }
            else {
              for(fn_t *g : p.fns) {
                if(g->addr_taken and not(g->dead)) {
                  q.clob.insert(clob.at(g).begin(), clob.at(g).end());
                }
              }
            }
            q.clob.insert(1);
            q.clob.insert(10);
            q.clob.insert(11);
            if(p.m68k) {
              q.clob.insert(12);
            }
          }
          m.ops.push_back(q);
          if(ret) {
            break;
          }
          continue;
        }
        if(i->op == JMP) {
          break;
        }
        if(i->op == LOAD or i->op == STORE) {
          if(i->s[0]->is_const()) {
            const uint32_t a = i->s[0]->cval() + i->imm, hi = base_hi(a);
            q.s = {kreg(hi, b)};
            q.imm = static_cast<int32_t>(a - hi);
          }
          else if(sp_off(i->s[0], o)) {
            q.s = {SP};
            q.imm = i->imm + o + F;
            if(q.imm < -1900 or q.imm > 1900) {		/* out of reach */
              mop_t t;
              t.op = ADD;
              t.d = nv();
              t.s = {SP};
              t.use_imm = true;
              t.imm = q.imm;
              m.ops.push_back(t);
              q.s = {t.d};
              q.imm = 0;
            }
          }
          else {
            q.s = {vr.at(i->s[0])};
          }
          if(i->op == STORE) {
            q.s.push_back(src(1));
          }
          m.ops.push_back(q);
          continue;
        }
        if(i->s.size() == 2 and i->op != BR and i->s[1]->is_const() and i->s[1]->cval() and imm_ok(i->op, i->s[1]->cval())) {
          q.s = {src(0)};
          q.imm = static_cast<int32_t>(i->s[1]->cval());
          q.use_imm = true;
          m.ops.push_back(q);
          continue;
        }
        for(size_t n = 0; n < i->s.size(); n++) {
          if(i->op == SEL and n == 1 and i->s[1]->is_const() and ISA_CMPI.fits(i->s[1]->cval())) {
            q.use_imm = true;			/* cmpi */
            q.imm = i->s[1]->cval();
            q.s.push_back(0);
            continue;
          }
          q.s.push_back(src(n));
        }
        m.ops.push_back(q);
      }
      if(b->id == 0 and not(par.dl.empty())) {
        m.ops.push_back(par);
      }
      if(b->succs.size() == 1 and b->succs[0]->ins[0]->op == PHI) {
        blk_t *s = b->succs[0];
        const size_t e = std::find(s->preds.begin(), s->preds.end(), b) - s->preds.begin();
        mop_t c;
        c.op = PCOPY;
        for(ins_t *i : s->ins) {
          if(i->op != PHI) {
            break;
          }
          ins_t *v = i->s[e];
          if(v->op == UNDEF) {		/* no code; what the register held before isn't wanted */
            mop_t l;
            l.op = UNDEF;
            l.d = vr.at(i);
            head.push_back(l);
            continue;
          }
          if(v->op == CONST and v->cval() and li_cost(v->cval()) == 1) {
            mop_t l;
            l.op = LI;
            l.d = vr.at(i);
            l.imm = v->cval();
            head.push_back(l);
            continue;
          }
          if(v->op == PARAM and v->imm == SP) {
            mop_t t;
            t.op = ADD;
            t.d = vr.at(i);
            t.s = {SP};
            t.use_imm = true;
            t.imm = F;
            head.push_back(t);
            continue;
          }
          c.dl.push_back(vr.at(i));
          c.s.push_back(v->op == CONST ? kreg(v->cval(), b) : vr.at(v));
        }
        if(not(c.dl.empty())) {
          m.ops.push_back(c);
        }
        m.ops.insert(m.ops.end(), head.begin(), head.end());
      }
    }
    for(auto &e : front) {			/* constants: first thing in their block, after parameters */
      mblk_t &m = mb[e.first->id];
      size_t at = 0;
      if(e.first->id == 0) {
        while(at < m.ops.size() and m.ops[at].op == PCOPY and m.ops[at].s[0] > 0 and m.ops[at].s[0] < NPHYS) {
          at++;
        }
      }
      m.ops.insert(m.ops.begin() + at, e.second.begin(), e.second.end());
    }
  }

  /* ---- uses and definitions ---- */
  static void defs(const mop_t &m, const std::function<void(int)> &fn) {
    if(m.d >= 0) {
      fn(m.d);
    }
    if(m.d2 >= 0) {
      fn(m.d2);
    }
    for(int x : m.dl) {
      fn(x);
    }
    for(int x : m.clob) {
      fn(x);
    }
  }
  /* What a definition can have reached by the start of each block.  A phi with no value on some path
   * in would otherwise look live from the top of the function, across every call on the way. */
  std::vector<std::set<int>> reached(const std::function<void(const mop_t&, std::set<int>&)> &add) {
    std::vector<std::set<int>> at(mb.size());
    for(bool ch = true; ch; ) {
      ch = false;
      for(size_t n = 0; n < mb.size(); n++) {
        std::set<int> x = at[n];
        for(const mop_t &m : mb[n].ops) {
          add(m, x);
        }
        for(int s : mb[n].succs) {
          const size_t had = at[s].size();
          at[s].insert(x.begin(), x.end());
          ch |= at[s].size() != had;
        }
      }
    }
    return at;
  }
  static void keep_only(std::set<int> &x, const std::set<int> &in, int from) {
    for(auto i = x.begin(); i != x.end(); ) {
      i = *i >= from and not(in.count(*i)) ? x.erase(i) : std::next(i);
    }
  }
  void live() {
    const std::vector<std::set<int>> at = reached([&](const mop_t &m, std::set<int> &x) { defs(m, [&](int d) { x.insert(d); }); });
    for(mblk_t &b : mb) {
      b.in.clear();
      b.out.clear();
    }
    bool ch = true;
    while(ch) {
      ch = false;
      for(size_t n = mb.size(); n-- > 0; ) {
        mblk_t &b = mb[n];
        std::set<int> o;
        for(int s : b.succs) {
          o.insert(mb[s].in.begin(), mb[s].in.end());
        }
        std::set<int> i = o;
        for(size_t k = b.ops.size(); k-- > 0; ) {
          defs(b.ops[k], [&](int d) { i.erase(d); });
          for(int s : b.ops[k].s) {
            i.insert(s);
          }
        }
        keep_only(i, at[n], NPHYS);
        ch |= o != b.out or i != b.in;
        b.out = o;
        b.in = i;
      }
    }
  }

  /* ---- list scheduling for two slots: one ALU, one memory pipe ---- */
  static bool barrier(const mop_t &m) { return m.op == CALL or m.op == PCOPY or m.op >= BR; }
  static bool is_mem(const mop_t &m) { return m.op == LOAD or m.op == STORE or m.op == LDP or m.op == STP; }
  static int latency(const mop_t &m) {
    return m.op == LOAD ? 4 : m.op == MUL or m.op == MULH or m.op == MULHU ? 4 : m.op >= DIV and m.op <= REMU ? 30 : 1;
  }
  void schedule(mblk_t &b) {
    size_t lo = 0;
    while(lo < b.ops.size()) {
      size_t hi = lo;
      while(hi < b.ops.size() and not(barrier(b.ops[hi])) and not(b.ops[hi].d >= 0 and b.ops[hi].d < NPHYS) and b.ops[hi].op < PCOPY) {
        hi++;
      }
      if(hi - lo > 1) {
        sched_run(b, lo, hi);
      }
      lo = hi + 1;
    }
  }
  void sched_run(mblk_t &b, size_t lo, size_t hi) {
    const int n = hi - lo;
    std::vector<mop_t> v(b.ops.begin() + lo, b.ops.begin() + hi);
    std::vector<std::vector<std::pair<int, int>>> su(n);
    std::vector<int> np(n, 0), pr(n, 0), at(n, 0);
    auto edge = [&](int x, int y, int l) {
      su[x].emplace_back(y, l);
      np[y]++;
    };
    std::map<int, int> def;
    for(int i = 0; i < n; i++) {
      if(v[i].d >= 0) {
        def[v[i].d] = i;
      }
    }
    for(int i = 0; i < n; i++) {
      for(int s : v[i].s) {
        auto it = def.find(s);
        if(it != def.end() and it->second < i) {
          edge(it->second, i, latency(v[it->second]));
        }
      }
      if(is_mem(v[i])) {
        for(int j = 0; j < i; j++) {
          if(not(is_mem(v[j])) or (v[i].op == LOAD and v[j].op == LOAD)) {
            continue;
          }
          const bool apart = v[i].s[0] == v[j].s[0] and (v[i].imm + mem_bytes(v[i].aa) <= v[j].imm or v[j].imm + mem_bytes(v[j].aa) <= v[i].imm);
          if(not(apart)) {
            edge(j, i, 1);
          }
        }
      }
    }
    /* the next value of a loop variable after the last read of the old one, so they can share a register */
    for(size_t k = hi; k < b.ops.size(); k++) {
      if(b.ops[k].op != PCOPY) {
        continue;
      }
      for(size_t e = 0; e < b.ops[k].dl.size(); e++) {
        auto it = def.find(b.ops[k].s[e]);
        if(it == def.end()) {
          continue;
        }
        const int x = it->second, old = b.ops[k].dl[e];
        std::vector<bool> reach(n, false);		/* from x */
        std::vector<int> st = {x};
        while(not(st.empty())) {
          const int q = st.back();
          st.pop_back();
          if(not(reach[q])) {
            reach[q] = true;
            for(auto &z : su[q]) {
              st.push_back(z.first);
            }
          }
        }
        for(int i = 0; i < n; i++) {
          if(not(reach[i]) and std::count(v[i].s.begin(), v[i].s.end(), old)) {
            edge(i, x, 0);
          }
        }
      }
    }
    std::function<int(int)> crit = [&](int i) {
      if(pr[i] == 0) {
        pr[i] = 1;
        for(auto &e : su[i]) {
          pr[i] = std::max(pr[i], e.second + crit(e.first));
        }
      }
      return pr[i];
    };
    for(int i = 0; i < n; i++) {
      crit(i);
    }
    std::vector<mop_t> o;
    std::vector<bool> done(n, false);
    for(int cyc = 0; static_cast<int>(o.size()) < n; cyc++) {
      int alu = 0, mem = 0;
      for(int slot = 0; slot < 2; slot++) {
        int best = -1;
        for(int i = 0; i < n; i++) {
          if(done[i] or np[i] or at[i] > cyc or (is_mem(v[i]) ? mem : alu)) {
            continue;
          }
          if(best < 0 or pr[i] > pr[best]) {
            best = i;
          }
        }
        if(best < 0) {
          break;
        }
        done[best] = true;
        (is_mem(v[best]) ? mem : alu) = 1;
        o.push_back(v[best]);
        for(auto &e : su[best]) {
          np[e.first]--;
          at[e.first] = std::max(at[e.first], cyc + e.second);
        }
      }
    }
    std::copy(o.begin(), o.end(), b.ops.begin() + lo);
  }

  /* ---- v = p + k with [p] accessed: one post-increment ---- */
  void postinc(mblk_t &b) {
    const uint64_t guest = 0xffffUL << 32;
    for(size_t a = 0; a < b.ops.size(); a++) {
      const mop_t add = b.ops[a];
      if(add.op != ADD or not(add.use_imm) or add.s[0] < NPHYS or not(ISA_LDPOST[M32].fits(add.imm))) {
        continue;
      }
      bool redef = false;
      for(size_t j = a + 1; j < b.ops.size(); j++) {
        redef |= b.ops[j].op == PCOPY and std::count(b.ops[j].dl.begin(), b.ops[j].dl.end(), add.s[0]);
      }
      if(b.out.count(add.s[0]) and not(redef)) {
        continue;
      }
      const int pp = add.s[0], v = add.d;
      int hit = -1;
      for(size_t i = 0; i < b.ops.size() and hit < 0; i++) {
        const mop_t &m = b.ops[i];
        if((m.op != LOAD and m.op != STORE) or m.s[0] != pp or m.imm or (m.op == STORE and (m.s[1] == pp or not(ISA_STPOST[M32].fits(add.imm)))) or
           (m.op == STORE and m.s[1] == v)) {
          continue;
        }
        bool ok = true;
        for(size_t j = i + 1; j < b.ops.size() and ok; j++) {		/* later reads of p can use v - k */
          const mop_t &q = b.ops[j];
          for(size_t k = 0; k < q.s.size(); k++) {
            if(q.s[k] == pp and j != a) {
              ok &= k == 0 and (q.op == LOAD or q.op == STORE) and ISA_LD[M32].fits(q.imm - add.imm);
            }
          }
          ok &= q.op != CALL or j > a;
        }
        for(size_t j = a + 1; j < i and ok; j++) {			/* v can't be read before the access */
          ok &= not(std::count(b.ops[j].s.begin(), b.ops[j].s.end(), v)) and not(barrier(b.ops[j]));
        }
        for(size_t j = i + 1; j < a and ok; j++) {
          ok &= not(barrier(b.ops[j]));
        }
        if(ok) {
          hit = i;
        }
      }
      if(hit < 0) {
        continue;
      }
      for(size_t j = hit + 1; j < b.ops.size(); j++) {
        for(int &s : b.ops[j].s) {
          if(s == pp and j != a) {
            s = v;
            b.ops[j].imm -= add.imm;
          }
        }
      }
      mop_t &m = b.ops[hit];
      m.op = m.op == LOAD ? LDP : STP;
      m.bb = add.imm;
      m.s[0] = v;
      m.d2 = v;
      allow[v] &= guest;
      mop_t c;
      c.op = PCOPY;
      c.dl = {v};
      c.s = {pp};
      b.ops.erase(b.ops.begin() + a);
      b.ops.insert(b.ops.begin() + (static_cast<int>(a) < hit ? hit - 1 : hit), c);
      a = -1;
    }
  }

  /* A call whose results are returned as they are, with the stack pointer back where it came in, was
   * a jump in the RV32 program and is one again: nothing can be kept across it, since the callee's
   * frame takes the place of this one.  Returns the RET. */
  const ins_t *tail(const blk_t *b, const ins_t *c) {
    int o = 0;
    const ins_t *t = b->ins.back();
    if(t->op != RET or not(sp_off(c->s[8], o)) or o) {
      return nullptr;
    }
    for(auto i = std::find(b->ins.begin(), b->ins.end(), c) + 1; *i != t; ++i) {
      if((*i)->op != PROJ and (*i)->op != CONST and (*i)->op != UNDEF) {
        return nullptr;
      }
    }
    for(int n = 0; n < 3; n++) {
      if(t->s[n]->op != UNDEF and not(t->s[n]->op == PROJ and t->s[n]->s[0] == c and t->s[n]->imm == 10 + n)) {
        return nullptr;
      }
    }
    return t;
  }

  /* ---- allocation: coalesce, then color; spilled constants are made again ---- */
  struct graph_t {
    std::vector<std::set<int>> adj;
    std::vector<int> rep;
    int find(int x) {
      while(rep[x] != x) {
        x = rep[x] = rep[rep[x]];
      }
      return x;
    }
  };
  bool allocate() {
    live();
    const int n = allow.size();
    graph_t g;
    g.adj.resize(n);
    g.rep.resize(n);
    std::vector<double> cost(n, 0);
    std::vector<bool> exist(n, false);
    for(int i = 0; i < n; i++) {
      g.rep[i] = i;
    }
    auto link = [&](int a, int b) {
      if(a != b) {
        g.adj[a].insert(b);
        g.adj[b].insert(a);
      }
    };
    struct mv_t { int d, s; double w; };
    std::vector<mv_t> mv;
    for(mblk_t &b : mb) {
      std::set<int> lv = b.out;
      for(size_t k = b.ops.size(); k-- > 0; ) {
        mop_t &m = b.ops[k];
        if(m.op == PCOPY) {
          for(size_t e = 0; e < m.dl.size(); e++) {
            for(int x : lv) {
              if(x != m.s[e]) {
                link(m.dl[e], x);
              }
            }
            for(int y : m.dl) {
              link(m.dl[e], y);
            }
            mv.push_back({m.dl[e], m.s[e], b.w});
          }
        }
        else {
          defs(m, [&](int d) {
              for(int x : lv) {
                link(d, x);
              }
              defs(m, [&](int y) { link(d, y); });
            });
          if(m.op == LDP) {
            link(m.d, m.d2);
          }
        }
        defs(m, [&](int d) {
            lv.erase(d);
            cost[d] += m.op == UNDEF ? 0 : b.w + 0.01;
            exist[d] = true;
          });
        for(int s : m.s) {
          lv.insert(s);
          cost[s] += b.w + 0.01;
          exist[s] = true;
        }
      }
    }
    /* coalesce, most frequent copies first */
    std::stable_sort(mv.begin(), mv.end(), [](const mv_t &a, const mv_t &b) { return a.w > b.w; });
    for(const mv_t &m : mv) {
      int a = g.find(m.d), b = g.find(m.s);
      if(a == b or a == 0 or b == 0 or a == SP or b == SP or g.adj[a].count(b)) {
        continue;
      }
      if(a < NPHYS and b < NPHYS) {
        continue;
      }
      if(b < NPHYS) {
        std::swap(a, b);
      }
      if(a < NPHYS) {				/* George: every neighbour can live with it */
        if(not((allow[b] >> a) & 1)) {
          continue;
        }
        bool ok = true;
        for(int x : g.adj[b]) {
          ok &= x < NPHYS ? x != a : g.adj[x].count(a) or g.adj[x].size() < 30 or not((allow[x] >> a) & 1);
        }
        if(not(ok)) {
          continue;
        }
      }
      else {
        const uint64_t al = allow[a] & allow[b];
        const int k = __builtin_popcountll(al);
        int sig = 0;
        std::set<int> nb = g.adj[a];
        nb.insert(g.adj[b].begin(), g.adj[b].end());
        for(int x : nb) {
          sig += (x < NPHYS and ((al >> x) & 1)) or (x >= NPHYS and static_cast<int>(g.adj[x].size()) >= __builtin_popcountll(allow[x]));
        }
        if(k == 0 or sig >= k) {
          continue;
        }
        allow[a] = al;
      }
      g.rep[b] = a;
      cost[a] += cost[b];
      for(int x : g.adj[b]) {
        g.adj[x].erase(b);
        link(x, a);
      }
      g.adj[b].clear();
    }
    /* simplify and select */
    std::set<int> left;
    std::vector<int> deg(n), stack;
    for(int i = NPHYS; i < n; i++) {
      if(g.find(i) == i and exist[i]) {
        left.insert(i);
        deg[i] = g.adj[i].size();
      }
    }
    while(not(left.empty())) {
      int pick = -1;
      for(int i : left) {
        if(deg[i] < __builtin_popcountll(allow[i])) {
          pick = i;
          break;
        }
      }
      if(pick < 0) {
        for(int i : left) {
          if(pick < 0 or cost[i] / deg[i] < cost[pick] / deg[pick]) {
            pick = i;
          }
        }
      }
      left.erase(pick);
      stack.push_back(pick);
      for(int x : g.adj[pick]) {
        deg[x]--;
      }
    }
    color.assign(n, -1);
    for(int i = 0; i < NPHYS; i++) {
      color[i] = i;
    }
    std::set<int> bad;
    while(not(stack.empty())) {
      const int i = stack.back();
      stack.pop_back();
      uint64_t u = allow[i];
      for(int x : g.adj[i]) {
        if(color[x] >= 0) {
          u &= ~(1UL << color[x]);
        }
      }
      if(u == 0) {
        bad.insert(i);
        continue;
      }
      int c = -1;
      for(const mv_t &m : mv) {			/* a copy's other end, if it is free */
        const int a = g.find(m.d), b = g.find(m.s), o = a == i ? b : b == i ? a : -1;
        if(o >= 0 and color[o] >= 0 and ((u >> color[o]) & 1)) {
          c = color[o];
          break;
        }
      }
      if(c < 0) {				/* keep post-increment registers for those who need them */
        const uint64_t lo = u & 0xffffffffUL;
        c = __builtin_ctzll(lo ? lo : u);
      }
      color[i] = c;
    }
    for(int i = 0; i < n; i++) {
      color[i] = color[g.find(i)];
    }
    if(bad.empty()) {
      return true;
    }
    for(int r : bad) {
      std::set<int> mem;
      for(int i = NPHYS; i < n; i++) {
        if(g.find(i) == r) {
          mem.insert(i);
        }
      }
      do_spill(mem);
    }
    return false;
  }
  /* Functions that can be called through pointers, or from below themselves, keep the top g_opt.keep
   * of x1..x31 as they were, like the ABI's s registers: each starts as a copy and ends as one, so
   * using one costs a spill at either end, in the word gcc saved a register in. */
  bool limited = false;
  std::map<int, int> kept;			/* register, its copy */
  /* an argument on the stack that nothing writes to can be loaded again */
  bool stack_arg(const mop_t &m) const {
    return f->in_args != ALL_ARGS and m.op == LOAD and m.aa == M32 and m.s[0] == SP and m.imm >= F and m.imm < 0x10000 and not(arg_stores.count(m.imm - F));
  }
  std::set<int> arg_stores;
  bool remade(const mop_t &m) const { return m.op == LI or m.op == LFA or (m.op == ADD and m.use_imm and m.s[0] == SP) or stack_arg(m); }
  void do_spill(const std::set<int> &vs) {
    const mop_t *li = nullptr;
    int nd = 0;
    for(mblk_t &b : mb) {
      for(mop_t &m : b.ops) {
        defs(m, [&](int d) {
            if(vs.count(d) and m.op != UNDEF) {
              nd++;
              li = remade(m) ? &m : nullptr;
            }
          });
      }
    }
    const bool again = nd == 1 and li;
    const mop_t made = again ? *li : mop_t();
    const int slot = 0x10000 + spill;		/* spill_words() says where */
    spill += again ? 0 : 4;
    if(g_opt.verbose) {
      printf("    spill in %s: %s\n", f->name.c_str(), again ? "a constant or an address, remade at its uses" : "to the stack");
    }
    for(mblk_t &b : mb) {
      std::vector<mop_t> o;
      for(mop_t m : b.ops) {
        bool use = false, def = false;
        for(int s : m.s) {
          use |= vs.count(s);
        }
        defs(m, [&](int d) { def |= vs.count(d) > 0; });
        if(not(use) and not(def)) {
          o.push_back(m);
          continue;
        }
        if(again and def) {
          continue;
        }
        if(def and m.op == UNDEF) {
          m.d = -1;
          m.imm = slot;
          o.push_back(m);
          continue;
        }
        uint64_t al = all();
        for(int x : vs) {
          al &= allow[x];
        }
        const int t = nv(al ? al : all());
        mop_t l;
        if(use) {
          if(again) {
            l = made;
          }
          else {
            l.op = LOAD;
            l.aa = M32;
            l.s = {SP};
            l.imm = slot;
          }
          l.d = t;
          o.push_back(l);
          for(int &s : m.s) {
            if(vs.count(s)) {
              s = t;
            }
          }
        }
        if(def) {
          auto fix = [&](int &d) {
            if(vs.count(d)) {
              d = t;
            }
          };
          fix(m.d);
          fix(m.d2);
          for(int &d : m.dl) {
            fix(d);
          }
        }
        o.push_back(m);
        if(def) {
          mop_t st;
          st.op = STORE;
          st.aa = M32;
          st.s = {SP, t};
          st.imm = slot;
          o.push_back(st);
        }
      }
      b.ops = o;
    }
  }

  /* ---- layout and text ---- */
  static std::string R(int r) {
    char s[16];
    snprintf(s, sizeof(s), "%c%d", r < 32 ? 'x' : r < 40 ? 'd' : 'a', r < 32 ? r : r < 40 ? r - 32 : r - 40);
    return s;
  }
  std::string V(int v) const { return R(color[v]); }
  void flush(const Emitter &e) {
    for(const AsmLine &l : e.out) {
      fprintf(fp, "\t%s\n", l.text.c_str());
    }
  }
  void li(const std::string &d, uint32_t c) {
    Emitter e;
    e.li(d, c);
    flush(e);
  }
  void pcopy(const mop_t &m, const std::set<int> &live) {
    Emitter e;
    std::vector<std::pair<std::string, std::string>> mv;
    std::set<int> busy = live;
    for(size_t i = 0; i < m.dl.size(); i++) {
      mv.emplace_back(V(m.dl[i]), V(m.s[i]));
      busy.insert(color[m.dl[i]]);
      busy.insert(color[m.s[i]]);
    }
    std::vector<std::string> temps;
    for(int r : clob[f]) {		/* only registers the callers already know about */
      if(not(busy.count(r))) {
        temps.push_back(R(r));
        break;
      }
    }
    e.parallelCopy(mv, temps);
    flush(e);
  }
  bool empty(const mblk_t &b) const {
    if(b.succs.size() != 1) {
      return false;
    }
    for(const mop_t &m : b.ops) {
      if(m.op != PCOPY) {
        return false;
      }
      for(size_t i = 0; i < m.dl.size(); i++) {
        if(color[m.dl[i]] != color[m.s[i]]) {
          return false;
        }
      }
    }
    return true;
  }
  void skip_empty() {
    for(size_t i = 0; i < mb.size(); i++) {
      for(int &s : mb[i].succs) {
        for(int n = 0; n < 50 and empty(mb[s]) and mb[s].succs[0] != s; n++) {
          s = mb[s].succs[0];
        }
      }
    }
    std::vector<int> st = {0};
    std::set<int> seen = {0};
    while(not(st.empty())) {
      const int b = st.back();
      st.pop_back();
      for(int s : mb[b].succs) {
        if(seen.insert(s).second) {
          st.push_back(s);
        }
      }
    }
    for(size_t i = 0; i < mb.size(); i++) {
      if(not(seen.count(i))) {
        gone.insert(i);
      }
    }
  }
  std::set<int> gone;
  std::vector<int> layout() {
    skip_empty();
    struct e_t { int a, b; double w; };
    std::vector<e_t> es;
    for(size_t i = 0; i < mb.size(); i++) {
      for(size_t k = 0; k < mb[i].succs.size() and not(gone.count(i)); k++) {
        const double w = mb[i].succs.size() == 1 ? mb[i].w : k ? mb[i].w - mb[i].wt : mb[i].wt;
        es.push_back({static_cast<int>(i), mb[i].succs[k], w});
      }
    }
    std::stable_sort(es.begin(), es.end(), [](const e_t &a, const e_t &b) { return a.w > b.w; });
    std::vector<std::vector<int>> ch(mb.size());
    std::vector<int> in(mb.size());
    for(size_t i = 0; i < mb.size(); i++) {
      ch[i] = {static_cast<int>(i)};
      in[i] = i;
    }
    for(const e_t &e : es) {
      const int x = in[e.a], y = in[e.b];
      if(x == y or ch[x].back() != e.a or ch[y].front() != e.b or e.b == 0) {
        continue;
      }
      for(int b : ch[y]) {
        in[b] = x;
        ch[x].push_back(b);
      }
      ch[y].clear();
    }
    std::vector<int> o = ch[in[0]];
    std::vector<int> rest;
    for(size_t i = 0; i < mb.size(); i++) {
      if(static_cast<int>(i) != in[0] and not(ch[i].empty()) and not(gone.count(i))) {
        rest.push_back(i);
      }
    }
    std::stable_sort(rest.begin(), rest.end(), [&](int a, int b) { return mb[ch[a][0]].w > mb[ch[b][0]].w; });
    for(int r : rest) {
      o.insert(o.end(), ch[r].begin(), ch[r].end());
    }
    return o;
  }
  /* Where each spill goes: base register and offset.  Nothing may move on the stack, so spills
   * share the words of gcc's frame that nothing uses: not accessed, out of any pointer's reach,
   * and above every callee's frame.  A function that calls nothing may also go below its frame.
   * Past that they go to an area at address 0, which the program doesn't have; a recursive
   * function can't do that. */
  std::string lack;				/* why they didn't fit */
  std::vector<std::pair<int, int>> where;
  std::vector<std::pair<int, int>> spill_words() {
    lack.clear();
    const int n = spill / 4;
    std::vector<std::pair<int, int>> where(n), words;
    if(n == 0) {
      return where;
    }
    auto slot = [&](const mop_t &m) { return (m.op == LOAD or m.op == STORE) and m.s[0] == SP and m.imm >= 0x10000 ? static_cast<int>(m.imm - 0x10000) / 4 : -1; };
    std::vector<std::set<int>> in(mb.size()), hits(n);
    std::vector<std::set<std::pair<int, int>>> cross(n);	/* what the calls a spill lives through may write: [from, to) off sp */
    const std::vector<std::set<int>> put = reached([&](const mop_t &m, std::set<int> &x) {
        if(m.op == STORE and slot(m) >= 0) {
          x.insert(slot(m));
        }
      });
    for(bool ch = true, last = false; ch or last; ) {	/* the last round has the interferences */
      ch = false;
      for(size_t k = mb.size(); k-- > 0; ) {
        std::set<int> lv;
        for(int s : mb[k].succs) {
          lv.insert(in[s].begin(), in[s].end());
        }
        for(size_t j = mb[k].ops.size(); j-- > 0; ) {
          const mop_t &m = mb[k].ops[j];
          const int s = slot(m);
          if(m.op == UNDEF and m.d < 0) {
            lv.erase(static_cast<int>(m.imm - 0x10000) / 4);
          }
          else if(last and m.op == CALL and m.bb == 0) {
            int own = m.fn ? m.fn->own_args : 0;
            for(const fn_t *g : p.fns) {
              own = std::max(own, m.fn == nullptr and g->addr_taken ? g->own_args : 0);
            }
            for(int x : lv) {
              cross[x].insert({static_cast<int>(m.imm), static_cast<int>(m.imm) + own});
            }
          }
          else if(s >= 0 and m.op == STORE) {
            lv.erase(s);
            for(int x : lv) {
              hits[s].insert(x);
              hits[x].insert(s);
            }
          }
          else if(s >= 0) {
            lv.insert(s);
          }
        }
        keep_only(lv, put[k], 0);
        if(lv != in[k]) {
          in[k] = lv;
          ch = true;
        }
      }
      last = ch;
    }
    int o = 0;
    std::set<int> used;				/* words the program's own code touches */
    for(const blk_t *b : f->blks) {
      for(const ins_t *i : b->ins) {
        if((i->op == LOAD or i->op == STORE) and sp_off(i->s[0], o)) {
          used.insert((o + static_cast<int>(i->imm)) & ~3);
        }
      }
    }
    const std::vector<int> esc = escapes(f);
    for(int w = 0; w < f->own_args and w + F < 2048; w += 4) {
      if(not(used.count(w))) {
        words.push_back({SP, w + F});
      }
    }
    for(int w = -4; w >= -f->frame; w -= 4) {
      bool own = false, pin = false;
      for(auto &fr : f->frames) {
        if(w >= fr.first and w < fr.second) {
          own = true;
          pin |= pinned(fr, esc);
        }
      }
      if(own and not(used.count(w)) and (not(pin) or f->unused.count(w)) and w + F < 2048 and w + F >= -2048) {
        words.push_back({SP, w + F});
      }
    }
    for(int w = -f->frame - 4; w + F >= -2048; w -= 4) {	/* for what no call gets to see */
      words.push_back({SP, w + F});
    }
    auto safe = [&](int s, const std::pair<int, int> &w) {
      for(auto &c : cross[s]) {
        const bool ours = w.second >= F or f->unused.count(w.second - F);	/* held a register or an address, so wasn't an argument */
        if(w.first == SP and w.second < (ours ? c.first : c.second)) {
          return false;
        }
      }
      return true;
    };
    size_t outside = 0;
    std::vector<int> at(n, -1), order;		/* those with the fewest conflicts last */
    std::vector<std::set<int>> h = hits;
    while(static_cast<int>(order.size()) < n) {
      int pick = -1;
      for(int s = 0; s < n; s++) {
        if(not(std::count(order.begin(), order.end(), s)) and (pick < 0 or h[s].size() < h[pick].size())) {
          pick = s;
        }
      }
      order.push_back(pick);
      for(int x : hits[pick]) {
        h[x].erase(pick);
      }
    }
    std::reverse(order.begin(), order.end());
    std::stable_partition(order.begin(), order.end(), [&](int s) { return not(cross[s].empty()); });
    for(int s : order) {
      std::set<int> no;
      for(int x : hits[s]) {
        no.insert(at[x]);
      }
      int w = 0;
      while(no.count(w) or (w < static_cast<int>(words.size()) and not(safe(s, words[w])))) {
        w++;
      }
      at[s] = w;
      if(static_cast<size_t>(w) == words.size()) {
        if(recursive or *low + 4 > 2048) {
          size_t deep = 0;
          for(auto &x : hits) {
            deep = std::max(deep, x.size() + 1);
          }
          lack = "needs " + std::to_string(n) + " spills, up to " + std::to_string(deep) + " in conflict, with " + std::to_string(std::count_if(words.begin(), words.end(), [&](auto &w) { return w.second >= F - f->frame; })) + " free words in a frame of " + std::to_string(f->frame);
          return where;
        }
        words.push_back({0, static_cast<int>(*low)});
        *low += 4;
        outside++;
      }
      where[s] = words[w];
    }
    if(g_opt.verbose) {
      printf("    %s: %d spills, %zu words outside the stack\n", f->name.c_str(), n, outside);
    }
    return where;
  }
  void text() {
    const int adj = F;
    const std::vector<int> o = layout();
    fprintf(fp, "F%x:\n", f->addr);
    if(f->addr == p.entry) {
      li("x2", p.stack);
    }
    if(adj) {
      fprintf(fp, "\taddi x2, x2, %d\n", -adj);
    }
    auto lab = [&](int b) {
      char s[32];
      snprintf(s, sizeof(s), "B%x_%d", f->addr, b);
      return std::string(s);
    };
    for(size_t n = 0; n < o.size(); n++) {
      mblk_t &b = mb[o[n]];
      const int next = n + 1 < o.size() ? o[n + 1] : -1;
      int ca = -1, cb = -1;		/* what the flags compare */
      fprintf(fp, "%s:\n", lab(o[n]).c_str());
      /* registers live after each operation, for the copies */
      std::vector<std::set<int>> after(b.ops.size());
      std::set<int> lv;
      for(int x : b.out) {
        lv.insert(color[x]);
      }
      for(size_t k = b.ops.size(); k-- > 0; ) {
        after[k] = lv;
        defs(b.ops[k], [&](int x) { lv.erase(color[x]); });
        for(int x : b.ops[k].s) {
          lv.insert(color[x]);
        }
      }
      for(mop_t &m : b.ops) {
        if((m.op == LOAD or m.op == STORE) and m.s[0] == SP and m.imm >= 0x10000) {
          auto &w = where[(m.imm - 0x10000) / 4];
          m.s[0] = w.first;
          m.imm = w.second;
        }
        const int a = m.s.size() > 0 and m.op != PCOPY ? color[m.s[0]] : 0;
        const std::string d = m.d >= 0 ? V(m.d) : "", s0 = m.s.size() > 0 and m.op != PCOPY ? R(a) : "", s1 = m.s.size() > 1 ? V(m.s[1]) : "x0";
        switch(m.op)
          {
          case PCOPY: pcopy(m, after[&m - b.ops.data()]); break;
          case LI: li(d, m.imm); break;
          case LFA: fprintf(fp, "\tla %s, F%x\n", d.c_str(), m.fn->addr); break;
          case LOAD: fprintf(fp, "\t%s %s, %d(%s)\n", ISA_LD[m.aa].name, d.c_str(), static_cast<int>(m.imm), s0.c_str()); break;
          case STORE: fprintf(fp, "\t%s %s, %d(%s)\n", ISA_ST[m.aa].name, s1.c_str(), static_cast<int>(m.imm), s0.c_str()); break;
          case LDP: fprintf(fp, "\t%s %s, %d(%s)\n", ISA_LDPOST[m.aa].name, d.c_str(), m.bb, s0.c_str()); break;
          case STP: fprintf(fp, "\t%s %s, %d(%s)\n", ISA_STPOST[m.aa].name, s1.c_str(), m.bb, s0.c_str()); break;
          case CALL:
            if(m.bb) {
              if(adj) {
                fprintf(fp, "\taddi x2, x2, %d\n", adj);
              }
              if(m.fn) {
                fprintf(fp, "\tjal x0, F%x\n", m.fn->addr);
              }
              else {
                fprintf(fp, "\tjalr x0, %s, 0\n", V(m.s.back()).c_str());
              }
              break;
            }
            if(m.imm) {
              fprintf(fp, "\taddi x2, x2, %d\n", static_cast<int>(m.imm));
            }
            if(m.fn) {
              fprintf(fp, "\tjal x1, F%x\n", m.fn->addr);
            }
            else {
              fprintf(fp, "\tjalr x1, %s, 0\n", V(m.s.back()).c_str());
            }
            if(m.imm) {
              fprintf(fp, "\taddi x2, x2, %d\n", -static_cast<int>(m.imm));
            }
            break;
          case RET:
            if(adj) {
              fprintf(fp, "\taddi x2, x2, %d\n", adj);
            }
            fprintf(fp, "\tjalr x0, %s, 0\n", V(m.s.back()).c_str());
            break;
          case HALT: fprintf(fp, "\thalt 5\n"); break;
          case BR: {
            if(b.succs[0] == b.succs[1]) {
              if(b.succs[0] != next) {
                fprintf(fp, "\tjal x0, %s\n", lab(b.succs[0]).c_str());
              }
              break;
            }
            const bool inv = b.succs[0] == next or (b.succs[1] != next and b.w - b.wt > b.wt);		/* one jump at most on the likely way */
            fprintf(fp, "\t%s %s, %s, %s\n", ISA_BR[inv ? m.aa ^ 1 : m.aa], s0.c_str(), s1.c_str(), lab(b.succs[inv ? 1 : 0]).c_str());
            if(b.succs[inv ? 0 : 1] != next) {
              fprintf(fp, "\tjal x0, %s\n", lab(b.succs[inv ? 0 : 1]).c_str());
            }
            break;
          }
          case SEL: {
            const int y = m.use_imm ? 1000 + m.imm : color[m.s[1]];
            if(ca != a or cb != y) {
              if(m.use_imm) {
                fprintf(fp, "\tcmpi.32 %s, %d\n", s0.c_str(), static_cast<int>(m.imm));
              }
              else {
                fprintf(fp, "\tcmp.32 %s, %s\n", s0.c_str(), s1.c_str());
              }
              ca = a;
              cb = y;
            }
            fprintf(fp, "\t%s %s, %s, %s\n", ISA_SEL[m.aa], d.c_str(), V(m.s[2]).c_str(), V(m.s[3]).c_str());
            break;
          }
          case BFU: case BFS:
            fprintf(fp, "\t%s %s, %s, %d, %d\n", ISA_NAME.at(m.op), d.c_str(), s0.c_str(), 32 - m.aa - m.bb, m.bb);
            break;
          case CLZ: case CTZ: case CPOP: case REV8: case SEXT8: case SEXT16:
            fprintf(fp, "\t%s %s, %s\n", ISA_NAME.at(m.op), d.c_str(), s0.c_str());
            break;
          default: {
            const int64_t k = is_shift(m.op) ? m.imm & 31 : m.imm;
            const isa_const_t *c = const_form(m.op, m.imm);
            if(not(m.use_imm)) {
              fprintf(fp, "\t%s %s, %s, %s\n", ISA_NAME.at(m.op), d.c_str(), s0.c_str(), s1.c_str());
            }
            else if(const isa_imm_t *i = imm_form(m.op, k)) {
              fprintf(fp, "\t%s %s, %s, %d\n", i->name, d.c_str(), s0.c_str(), static_cast<int>(k));
            }
            else if(c and c->z == 0) {
              fprintf(fp, "\t%s %s, %s\n", c->name, d.c_str(), s0.c_str());
            }
            else if(c == nullptr) {
              fprintf(stderr, "rvopt: %s: %d doesn't fit in an immediate (a stack frame over 8 KB)\n", f->name.c_str(), static_cast<int>(k));
              exit(-1);
            }
            else {
              fprintf(fp, "\t%s %s, %s, %s\n", c->name, d.c_str(), c->z == 1 ? "x0" : s0.c_str(), c->z == 1 ? s0.c_str() : "x0");
            }
            break;
          }
          }
        defs(m, [&](int x) {
            if(color[x] == ca or color[x] == cb) {
              ca = cb = -1;
            }
          });
      }
      if(b.succs.size() == 1 and b.succs[0] != next) {
        fprintf(fp, "\tjal x0, %s\n", lab(b.succs[0]).c_str());
      }
    }
  }

  void go() {
    renumber(f);
    cover_t cov{f};
    cov.go();
    dce(f);
    if(not(g_opt.cones.empty()) or not(g_opt.sketch.empty())) {
      static std::map<std::string, std::string> tab;
      static FILE *cones = g_opt.cones.empty() ? nullptr : fopen(g_opt.cones.c_str(), "w");
      static bool once = false;
      if(not(once) and not(g_opt.sketch.empty())) {
        std::ifstream in(g_opt.sketch);
        for(std::string x, y; in >> x >> y; ) {
          tab[x] = y;
        }
      }
      once = true;
      renumber(f);
      cov.sketch(cones, tab);
      dce(f);
      renumber(f);
    }
    split_edges();
    allow.assign(NPHYS, 0);
    for(int i = 0; i < NPHYS; i++) {
      allow[i] = 1UL << i;
    }
    select();
    if(f->gear >= 2 and g_opt.on("sched")) {
      for(mblk_t &b : mb) {
        schedule(b);
      }
    }
    if(f->gear >= 2 and g_opt.on("postinc") and g_opt.select != "single") {
      live();
      for(mblk_t &b : mb) {
        postinc(b);
      }
    }
    f->in_args = 0;
    for(const blk_t *b : f->blks) {
      for(const ins_t *i : b->ins) {
        int o = 0;
        for(size_t n = 0; n < i->s.size(); n++) {
          const bool addr = n == 0 and (i->op == LOAD or i->op == STORE);
          if(sp_off(i->s[n], o) and not(addr) and not(i->op == CALL and n == 8) and not(sp_off(i, o)) and o >= 0) {
            f->in_args = ALL_ARGS;
          }
        }
        if(i->op == STORE and sp_off(i->s[0], o)) {
          arg_stores.insert((o + static_cast<int>(i->imm)) & ~3);
        }
      }
    }
    const std::vector<mblk_t> mb0 = mb;
    const std::vector<uint64_t> allow0 = allow;
    for(int tight = 0; tight < 3; tight++) {
      while(not(allocate())) {
      }
      where = spill_words();
      if(lack.empty()) {
        break;
      }
      if(tight == 2) {
        fprintf(stderr, "rvopt: %s can't be translated without moving the stack: it %s\n", f->name.c_str(), lack.c_str());
        clob[f];
        return;
      }
      /* again, with what can be made again kept out of the registers that cost a word to use; and
       * then with everything kept out, so that values share words by lifetime */
      mb = mb0;
      allow = allow0;
      spill = 0;
      std::map<int, int> nd;
      for(mblk_t &b : mb) {
        for(mop_t &m : b.ops) {
          defs(m, [&](int d) { nd[d] += remade(m) ? 1 : 2; });
        }
      }
      for(auto &k : kept) {
        nd.erase(k.second);
      }
      for(auto &d : nd) {
        if(d.first >= NPHYS and (d.second == 1 or tight)) {
          allow[d.first] &= ~(((1UL << g_opt.keep) - 1) << (NGPR - g_opt.keep));
        }
      }
    }
    std::set<int> &c = clob[f];
    for(mblk_t &b : mb) {
      b.ops.erase(std::remove_if(b.ops.begin(), b.ops.end(), [](const mop_t &m) { return m.op == UNDEF; }), b.ops.end());
      for(mop_t &m : b.ops) {
        defs(m, [&](int d) { c.insert(color[d]); });
      }
    }
    for(auto &k : kept) {
      c.erase(k.first);
    }
    text();
  }
};

std::set<std::string> emit(prog_t &p, const char *name) {
  std::set<std::string> bad;
  FILE *fp = fopen(name, "w");
  std::map<fn_t*, std::set<int>> clob;
  std::set<fn_t*> done, busy;
  std::set<int> all;
  for(int i = 1; i < NPHYS; i++) {
    if(i != SP and (i < NGPR - g_opt.keep or i >= NGPR)) {
      all.insert(i);
    }
  }
  std::set<fn_t*> lim;			/* whatever a call through a pointer can reach */
  std::function<void(fn_t*)> reach = [&](fn_t *f) {
    if(not(lim.insert(f).second)) {
      return;
    }
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op == CALL and i->fn) {
          reach(i->fn);
        }
      }
    }
  };
  uint32_t low = 0;
  std::function<bool(const fn_t*, const fn_t*, std::set<const fn_t*>&)> back = [&](const fn_t *a, const fn_t *f, std::set<const fn_t*> &seen) {	/* can a call f? */
    for(const blk_t *b : a->blks) {
      for(const ins_t *i : b->ins) {
        for(const fn_t *g : p.fns) {
          if(i->op == CALL and not(g->dead) and (i->fn ? g == i->fn : g->addr_taken) and (g == f or (seen.insert(g).second and back(g, f, seen)))) {
            return true;
          }
        }
      }
    }
    return false;
  };
  std::set<fn_t*> rec;
  for(fn_t *g : p.fns) {
    std::set<const fn_t*> seen;
    if(not(g->dead) and back(g, g, seen)) {
      rec.insert(g);
    }
    if(not(g->dead) and (g->addr_taken or rec.count(g))) {
      reach(g);
    }
  }
  std::function<void(fn_t*)> visit = [&](fn_t *f) {	/* callees first: what they change is then known */
    if(done.count(f) or busy.count(f)) {
      return;
    }
    busy.insert(f);
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op != CALL) {
          continue;
        }
        for(fn_t *g : p.fns) {
          if(not(g->dead) and (i->fn ? g == i->fn : g->addr_taken)) {
            visit(g);
            if(not(done.count(g))) {
              clob[g] = all;			/* recursion: g keeps the rest */
            }
          }
        }
      }
    }
    gen_t g(p, f, clob, fp);
    g.recursive = rec.count(f);
    g.low = &low;
    g.limited = lim.count(f);
    g.go();
    if(not(g.lack.empty())) {
      bad.insert(f->name);
    }
    int own = 0, o = 0;			/* callers can have back what f turned out not to write */
    for(const auto &w : g.where) {
      own = std::max(own, w.first == SP ? w.second - g.F + 4 : 0);
    }
    for(const blk_t *b : f->blks) {
      for(const ins_t *i : b->ins) {
        if(i->op == STORE and gen_t::sp_off(i->s[0], o)) {
          own = std::max(own, static_cast<int>(o + i->imm + 4));
        }
        if(i->op == CALL and gen_t::sp_off(i->s[8], o)) {	/* one in tail position has f's own sp */
          for(const fn_t *h : p.fns) {
            own = std::max(own, h == i->fn or (i->fn == nullptr and h->addr_taken) ? o + h->own_args : 0);
          }
        }
      }
    }
    f->own_args = std::min(f->own_args, own);
    done.insert(f);
  };
  visit(p.find(p.entry));
  for(fn_t *f : p.fns) {
    if(not(f->dead)) {
      visit(f);
    }
  }
  if(not(bad.empty())) {
    fclose(fp);
    return bad;
  }
  fprintf(fp, ".entry F%x\n", p.entry);
  for(auto &c : p.code_ptrs) {
    fprintf(fp, ".ptr %x F%x\n", c.first, c.second);
  }
  for(fn_t *f : p.fns) {			/* these three for uiss */
    if(not(f->dead) and f->addr_taken) {
      fprintf(fp, ".fn F%x %x\n", f->addr, f->addr);
    }
  }
  for(auto &s : p.sps) {
    if(not(p.find(s.first)->dead) and s.first != p.entry) {
      fprintf(fp, ".sp F%x %x\n", s.first, s.second);
    }
  }
  for(uint32_t a : p.end_ptrs) {
    fprintf(fp, ".cp %x 0\n", a);
  }
  fprintf(fp, ".data %x\n", p.ro_lo & ~3U);
  for(uint32_t a = p.ro_lo & ~3U; a < p.data_hi; a += 4) {
    fprintf(fp, "%02x%02x%02x%02x\n", p.mem[a], p.mem[a+1], p.mem[a+2], p.mem[a+3]);
  }
  fclose(fp);
  return bad;
}
