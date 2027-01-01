#include <algorithm>
#include <cassert>
#include "ir.hh"
#include "uisa.h"		/* the spec's helpers: SX, ROL32, BF_EXTU.. */

const char *g_op_names[] = {
#define X(n) #n,
  IR_OPS(X)
#undef X
};
opts_t g_opt;

bool is_comm(op_t o) {
  switch(o)
    {
    case ADD: case AND: case OR: case XOR: case MUL: case MULH: case MULHU:
    case MIN: case MAX: case MINU: case MAXU:
      return true;
    default:
      return false;
    }
}

bool cond_eval(int c, uint32_t a, uint32_t b) {
  const int32_t x = a, y = b;
  switch(c)
    {
    case EQ: return a == b;
    case NE: return a != b;
    case LT: return x < y;
    case GE: return x >= y;
    case LTU: return a < b;
    default: return a >= b;
    }
}

uint32_t eval(op_t op, uint32_t a, uint32_t b, int aa, int bb) {
  using namespace uisa;
  uint32_t r = a;
  if(op == BFU or op == BFS) {
    b = BF_PACK(32 - aa - bb, bb);		/* the spec counts bits from the top */
  }
  switch(op)
    {
#define ISA_EVAL
#include "rvopt_isa.inc"
#undef ISA_EVAL
    case COPY: break;
    default:
      fprintf(stderr, "eval: %s\n", g_op_names[op]);
      abort();
    }
  return r;
}

void renumber(fn_t *f) {
  std::vector<blk_t*> post;
  std::set<blk_t*> seen;
  std::function<void(blk_t*)> dfs = [&](blk_t *b) {
    seen.insert(b);
    for(size_t i = b->succs.size(); i-- > 0; ) {
      if(not(seen.count(b->succs[i]))) {
        dfs(b->succs[i]);
      }
    }
    post.push_back(b);
  };
  dfs(f->entry());
  for(blk_t *b : f->blks) {
    if(not(seen.count(b))) {
      while(not(b->succs.empty())) {
        remove_edge(b, 0);
      }
    }
  }
  std::reverse(post.begin(), post.end());
  f->blks = post;
  int bi = 0, ii = 0;
  for(blk_t *b : f->blks) {
    b->id = b->rpo = bi++;
    for(ins_t *i : b->ins) {
      i->id = ii++;
      i->blk = b;
    }
  }
}

void dominators(fn_t *f) {
  renumber(f);
  for(blk_t *b : f->blks) {
    b->idom = nullptr;
  }
  f->entry()->idom = f->entry();
  bool ch = true;
  while(ch) {
    ch = false;
    for(blk_t *b : f->blks) {
      if(b == f->entry()) {
        continue;
      }
      blk_t *d = nullptr;
      for(blk_t *q : b->preds) {
        if(q->idom == nullptr) {
          continue;
        }
        blk_t *x = q;
        if(d == nullptr) {
          d = x;
          continue;
        }
        while(x != d) {
          while(x->rpo > d->rpo) {
            x = x->idom;
          }
          while(d->rpo > x->rpo) {
            d = d->idom;
          }
        }
      }
      if(b->idom != d) {
        b->idom = d;
        ch = true;
      }
    }
  }
  f->entry()->idom = nullptr;
}

bool dominates(const blk_t *a, const blk_t *b) {
  while(b and b->rpo > a->rpo) {
    b = b->idom;
  }
  return a == b;
}

std::vector<loop_t*> loops(fn_t *f) {
  std::map<blk_t*, loop_t*> by;
  for(blk_t *l : f->blks) {
    l->depth = 0;
    for(blk_t *h : l->succs) {
      if(not(dominates(h, l))) {
        continue;
      }
      loop_t *&lp = by[h];
      if(lp == nullptr) {
        lp = new loop_t;
        lp->head = h;
        lp->body.insert(h);
      }
      std::vector<blk_t*> st = {l};
      while(not(st.empty())) {
        blk_t *b = st.back();
        st.pop_back();
        if(lp->body.insert(b).second) {
          st.insert(st.end(), b->preds.begin(), b->preds.end());
        }
      }
    }
  }
  std::vector<loop_t*> v;
  for(auto &e : by) {
    v.push_back(e.second);
  }
  std::sort(v.begin(), v.end(), [](loop_t *a, loop_t *b) {
      return a->body.size() != b->body.size() ? a->body.size() < b->body.size() : a->head->rpo > b->head->rpo; });
  for(size_t i = 0; i < v.size(); i++) {
    for(blk_t *b : v[i]->body) {
      b->depth++;
    }
    for(size_t j = i + 1; j < v.size() and v[i]->parent == nullptr; j++) {
      if(v[j]->body.count(v[i]->head)) {
        v[i]->parent = v[j];
      }
    }
  }
  return v;
}

void resolve(fn_t *f) {
  auto find = [](ins_t *i) {
    while(i->fwd) {
      i = i->fwd;
    }
    return i;
  };
  for(blk_t *b : f->blks) {
    size_t n = 0;
    for(ins_t *i : b->ins) {
      if(i->fwd) {
        continue;
      }
      for(ins_t *&s : i->s) {
        s = find(s);
      }
      b->ins[n++] = i;
    }
    b->ins.resize(n);
  }
  for(auto it = f->params.begin(); it != f->params.end(); ) {
    it = it->second->fwd ? f->params.erase(it) : std::next(it);
  }
}

bool dce(fn_t *f) {
  std::set<ins_t*> live;
  std::vector<ins_t*> st;
  for(blk_t *b : f->blks) {
    for(ins_t *i : b->ins) {
      if(i->op == STORE or i->op == CALL or i->is_term()) {
        live.insert(i);
        st.push_back(i);
      }
    }
  }
  while(not(st.empty())) {
    ins_t *i = st.back();
    st.pop_back();
    for(ins_t *s : i->s) {
      if(live.insert(s).second) {
        st.push_back(s);
      }
    }
  }
  bool ch = false;
  for(blk_t *b : f->blks) {
    size_t n = 0;
    for(ins_t *i : b->ins) {
      if(live.count(i)) {
        b->ins[n++] = i;
      }
    }
    ch |= n != b->ins.size();
    b->ins.resize(n);
  }
  for(auto it = f->params.begin(); it != f->params.end(); ) {
    it = live.count(it->second) ? std::next(it) : f->params.erase(it);
  }
  return ch;
}

void remove_edge(blk_t *p, size_t si) {
  blk_t *s = p->succs[si];
  p->succs.erase(p->succs.begin() + si);
  const size_t k = std::find(s->preds.begin(), s->preds.end(), p) - s->preds.begin();
  assert(k < s->preds.size());
  s->preds.erase(s->preds.begin() + k);
  for(ins_t *i : s->ins) {
    if(i->op != PHI) {
      break;
    }
    i->s.erase(i->s.begin() + k);
  }
}

void verify(const fn_t *f, const char *when) {
  auto bad = [&](const char *what, const blk_t *b) {
    fprintf(stderr, "rvopt: %s after %s: %s in block %d\n", f->name.c_str(), when, what, b->id);
    dump(f, stderr);
    abort();
  };
  std::set<const ins_t*> all;
  for(const blk_t *b : f->blks) {
    for(const ins_t *i : b->ins) {
      if(not(all.insert(i).second)) {
        bad("an instruction twice", b);
      }
    }
  }
  for(const blk_t *b : f->blks) {
    if(b->ins.empty() or not(b->term()->is_term())) {
      bad("no terminator", b);
    }
    const size_t want = b->term()->op == BR ? 2 : b->term()->op == JMP ? 1 : 0;
    if(b->succs.size() != want or (want == 2 and b->succs[0] == b->succs[1])) {
      bad("successors", b);
    }
    for(const blk_t *s : b->succs) {
      if(std::count(s->preds.begin(), s->preds.end(), b) != 1) {
        bad("an edge with no way back", b);
      }
    }
    bool body = false;
    for(const ins_t *i : b->ins) {
      if(i->blk != b) {
        bad("a wrong block link", b);
      }
      if(i->op == PHI) {
        if(body or i->s.size() != b->preds.size()) {
          bad("a bad phi", b);
        }
      }
      else {
        body = true;
      }
      if(i->is_term() and i != b->term()) {
        bad("a terminator in the middle", b);
      }
      for(const ins_t *s : i->s) {
        if(not(all.count(s))) {
          bad("a use of nothing", b);
        }
      }
    }
  }
}

void dump(const fn_t *f, FILE *fp) {
  fprintf(fp, "fn %s %x frame %d%s\n", f->name.c_str(), f->addr, f->frame, f->addr_taken ? " taken" : "");
  for(const blk_t *b : f->blks) {
    fprintf(fp, " B%d w=%.0f d=%d preds", b->id, b->w, b->depth);
    for(const blk_t *q : b->preds) {
      fprintf(fp, " %d", q->id);
    }
    fprintf(fp, " succs");
    for(const blk_t *q : b->succs) {
      fprintf(fp, " %d", q->id);
    }
    fprintf(fp, "\n");
    for(const ins_t *i : b->ins) {
      fprintf(fp, "   %%%d = %s", i->id, g_op_names[i->op]);
      for(const ins_t *s : i->s) {
        if(s->op == CONST) {
          fprintf(fp, " #%d", static_cast<int32_t>(s->cval()));
        }
        else {
          fprintf(fp, " %%%d", s->id);
        }
      }
      if(i->imm) {
        fprintf(fp, " imm %d", static_cast<int32_t>(i->imm));
      }
      if(i->aa or i->bb) {
        fprintf(fp, " (%d,%d)", i->aa, i->bb);
      }
      if(i->fn) {
        fprintf(fp, " @%s", i->fn->name.c_str());
      }
      fprintf(fp, "\n");
    }
  }
}
