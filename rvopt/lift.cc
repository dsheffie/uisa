/* ELF -> analyzer CFG and SSA (the user's rv64analyzer, in an/) -> the optimizer's IR */
#include <algorithm>
#include <cassert>
#include "ir.hh"
#include "regionCFG.hh"
#include "riscvInstruction.hh"

static uint32_t fetch(const prog_t &p, uint32_t a) {
  return p.mem[a] | p.mem[a+1] << 8 | p.mem[a+2] << 16 | static_cast<uint32_t>(p.mem[a+3]) << 24;
}

/* one RV32 instruction; a, b are its register sources */
static ins_t *decode(prog_t &p, uint32_t w, uint32_t pc, const std::vector<ins_t*> &s, std::vector<ins_t*> &pre) {
  const riscv_t m(w);
  const int f3 = (w >> 12) & 7, f7 = w >> 25, sh = (w >> 20) & 31;
  const int32_t iimm = static_cast<int32_t>(w) >> 20;
  auto k = [&](int64_t v) {
    pre.push_back(new ins_t(CONST, {}, static_cast<int64_t>(static_cast<uint32_t>(v))));
    return pre.back();
  };
  auto un = [&](op_t o) { return new ins_t(o, {s.at(0)}); };
  auto im = [&](op_t o, int64_t v) { return new ins_t(o, {s.at(0), k(v)}); };
  auto field = [&](op_t o, int lsb, int wid) {
    ins_t *i = un(o);
    i->aa = lsb;
    i->bb = wid;
    return i;
  };
  switch(w & 127)
    {
    case 0x03: {
      static const int kinds[8] = {M8S, M16S, M32, -1, M8U, M16U, -1, -1};
      ins_t *i = new ins_t(LOAD, {s.at(0)}, iimm);
      i->aa = kinds[f3];
      assert(i->aa >= 0);
      return i;
    }
    case 0x23: {
      ins_t *i = new ins_t(STORE, {s.at(0), s.at(1)}, static_cast<int32_t>(w) >> 25 << 5 | static_cast<int32_t>((w >> 7) & 31));
      i->aa = f3 == 0 ? M8U : f3 == 1 ? M16U : M32;
      return i;
    }
    case 0x37:
      return new ins_t(CONST, {}, w & 0xfffff000);
    case 0x17:
      return new ins_t(CONST, {}, static_cast<uint32_t>(pc + (w & 0xfffff000)));
    case 0x0b: {		/* th.ext, th.extu: msb, lsb */
      const int lsb = (w >> 20) & 63, msb = w >> 26;
      assert(f3 == 2 or f3 == 3);
      return field(f3 == 2 ? BFS : BFU, lsb, msb - lsb + 1);
    }
    case 0x13:
      switch(f3)
        {
        case 0: {
          auto it = p.code_lo.find(pc);
          if(it != p.code_lo.end()) {
            return new ins_t(FADDR, {}, it->second);
          }
          return im(ADD, iimm);
        }
        case 1:
          switch(w >> 20)
            {
            case 0x600: return un(CLZ);
            case 0x601: return un(CTZ);
            case 0x602: return un(CPOP);
            case 0x604: return un(SEXT8);
            case 0x605: return un(SEXT16);
            default: break;
            }
          assert(f7 == 0);
          return im(SLL, sh);
        case 2: return im(SLT, iimm);
        case 3: return im(SLTU, iimm);
        case 4: return im(XOR, iimm);
        case 5:
          if((w >> 20) == 0x698) {
            return un(REV8);
          }
          assert(f7 == 0 or f7 == 0x20 or f7 == 0x30);
          return im(f7 == 0 ? SRL : f7 == 0x20 ? SRA : ROR, sh);
        case 6: return im(OR, iimm);
        default: return im(AND, iimm);
        }
    case 0x33: {
      const int key = f7 << 3 | f3;
      auto r = [&](op_t o) { return new ins_t(o, {s.at(0), s.at(1)}); };
      auto rr = [&](op_t o) { return new ins_t(o, {s.at(1), s.at(0)}); };
      switch(key)
        {
        case 0x000: return r(ADD);
        case 0x100: return r(SUB);
        case 0x001: return r(SLL);
        case 0x002: return r(SLT);
        case 0x003: return r(SLTU);
        case 0x004: return r(XOR);
        case 0x005: return r(SRL);
        case 0x105: return r(SRA);
        case 0x006: return r(OR);
        case 0x007: return r(AND);
        case 0x008: return r(MUL);
        case 0x009: return r(MULH);
        case 0x00b: return r(MULHU);
        case 0x00c: return r(DIV);
        case 0x00d: return r(DIVU);
        case 0x00e: return r(REM);
        case 0x00f: return r(REMU);
        case 0x082: return rr(SH1);	/* RISC-V shifts rs1, the uisa rs2 */
        case 0x084: return rr(SH2);
        case 0x086: return rr(SH3);
        case 0x107: return r(ANDN);
        case 0x106: return r(ORN);
        case 0x104: {			/* xnor */
          pre.push_back(r(XOR));
          return new ins_t(XOR, {pre.back(), k(-1)});
        }
        case 0x02c: return r(MIN);
        case 0x02d: return r(MINU);
        case 0x02e: return r(MAX);
        case 0x02f: return r(MAXU);
        case 0x181: return r(ROL);
        case 0x185: return r(ROR);
        case 0x024: return new ins_t(AND, {s.at(0), k(0xffff)});
        case 0x03d: return r(CZEQZ);
        case 0x03f: return r(CZNEZ);
        default: break;
        }
      break;
    }
    default:
      break;
    }
  fprintf(stderr, "rvopt: %x: instruction %08x isn't handled\n", pc, w);
  exit(-1);
}

static void lift_fn(prog_t &p, fn_t *f, uint32_t size) {
  static std::map<int64_t, double> tip;
  static std::map<uint64_t, uint64_t> counts;
  static std::list<pipeline_record> recs;
  const uint32_t lo = f->addr, hi = lo + size;
  std::set<uint32_t> lead = {lo};
  for(uint32_t a = lo; a < hi; a += 4) {
    const uint32_t w = fetch(p, a);
    uint64_t t = 0;
    if(isBranchOrJump(w)) {
      lead.insert(a + 4);
      if(is_jr(w) and ((w >> 15) & 31) != 1) {	/* a tail call through a pointer */
        g_tail_pcs.insert(a);
      }
      if(isDirectBranchOrJump(w, a, t) and not(is_jal(w))) {
        t = static_cast<uint32_t>(t);
        if(t >= lo and t < hi) {
          lead.insert(t);
        }
        else {
          g_tail_pcs.insert(a);
        }
      }
    }
    else if((w & 127) == 0x73) {
      lead.insert(a + 4);
    }
  }
  basicBlock::dropAllBBs();
  std::map<uint32_t, basicBlock*> bbs;
  for(uint32_t a : lead) {
    if(a < hi) {
      bbs[a] = new basicBlock(a);
    }
  }
  for(auto &b : bbs) {
    uint32_t a = b.first;
    do {
      b.second->addIns(fetch(p, a), a, a);
      a += 4;
    }
    while(a < hi and not(bbs.count(a)));
    const uint32_t last = a - 4, w = fetch(p, last);
    uint64_t t = 0;
    const bool tail = g_tail_pcs.count(last);
    if(not(tail) and (is_branch(w) or is_j(w))) {
      isDirectBranchOrJump(w, last, t);
      b.second->addSuccessor(bbs.at(static_cast<uint32_t>(t)));
    }
    if(not(tail) and not(is_j(w)) and not(is_jr(w)) and (w & 127) != 0x73 and bbs.count(a)) {
      b.second->addSuccessor(bbs.at(a));
    }
  }
  /* blocks reachable from the entry */
  std::vector<basicBlock*> region = {bbs.at(lo)};
  std::set<basicBlock*> seen = {bbs.at(lo)};
  for(size_t i = 0; i < region.size(); i++) {
    for(basicBlock *s : region[i]->getSuccs()) {
      if(seen.insert(s).second) {
        region.push_back(s);
      }
    }
  }
  for(auto &b : bbs) {		/* unreachable predecessors would upset the region builder */
    if(not(seen.count(b.second))) {
      fprintf(stderr, "rvopt: %s: %x is unreachable, and isn't translated\n", f->name.c_str(), b.first);
    }
  }
  regionCFG *cfg = new regionCFG(f->name, tip, counts, recs);
  cfg->buildCFG(region);

  std::vector<cfgBasicBlock*> cb;
  cfgBasicBlock *ent = nullptr;
  for(cfgBasicBlock *b : cfg->cfgBlocks) {
    if(b->getInsns().empty()) {
      ent = b;
    }
    else {
      cb.push_back(b);
    }
  }
  std::sort(cb.begin(), cb.end(), [](cfgBasicBlock *a, cfgBasicBlock *b) { return a->getEntryAddr() < b->getEntryAddr(); });
  cb.insert(cb.begin(), ent);
  std::map<cfgBasicBlock*, blk_t*> bm;
  std::map<uint32_t, blk_t*> at;
  std::map<const ssaInsn*, ins_t*> vm;
  for(cfgBasicBlock *b : cb) {
    bm[b] = f->new_blk();
    if(b != ent) {
      at[b->getEntryAddr()] = bm[b];
    }
  }
  /* values first: a use may come before its definition in this order */
  for(cfgBasicBlock *b : cb) {
    for(ssaInsn *i : b->getSSAInsns()) {
      vm[i] = new ins_t(UNDEF);
      if(abiInsn *c = dynamic_cast<abiInsn*>(i)) {
        for(callProj *q : c->projs) {
          vm[q] = new ins_t(UNDEF);
        }
      }
    }
  }
  for(cfgBasicBlock *b : cb) {
    blk_t *n = bm[b];
    auto add = [&](ins_t *i) {
      i->blk = n;
      n->ins.push_back(i);
      return i;
    };
    for(cfgBasicBlock *q : b->getPreds()) {
      n->preds.push_back(bm.at(q));
    }
    if(b == ent) {
      for(ssaInsn *i : b->getSSAInsns()) {
        ins_t *v = add(vm[i]);
        v->op = i->destRegister() ? PARAM : CONST;
        v->imm = i->destRegister();
        if(v->imm) {
          f->params[v->imm] = v;
        }
      }
      add(new ins_t(JMP));
      n->succs = {at.at(lo)};
      continue;
    }
    bool term = false;
    for(ssaInsn *i : b->getSSAInsns()) {
      ins_t *v = vm[i];
      if(phiNode *ph = dynamic_cast<phiNode*>(i)) {
        v->op = PHI;
        for(cfgBasicBlock *q : b->getPreds()) {
          for(auto &e : ph->getInBound()) {
            if(e.first == q) {
              v->s.push_back(vm.at(e.second));
            }
          }
        }
        assert(v->s.size() == n->preds.size());
        add(v);
        continue;
      }
      Insn *in = dynamic_cast<Insn*>(i);
      const uint32_t w = in->getRaw(), pc = in->getAddr();
      std::vector<ins_t*> s, pre;
      for(ssaInsn *q : i->getSources()) {
        s.push_back(vm.at(q));
      }
      uint64_t t = 0;
      if(abiInsn *c = dynamic_cast<abiInsn*>(i)) {
        if(c->kind == abiInsn::kind_t::halt) {
          ins_t *u = add(new ins_t(UNDEF));
          ins_t *h = add(new ins_t(HALT, {u, u, s.at(2)}));	/* a2 is the result */
          h->pc = pc;
          term = true;
          continue;
        }
        if(c->kind == abiInsn::kind_t::ret) {
          ins_t *u = add(new ins_t(UNDEF));
          add(new ins_t(RET, {s.at(1), s.at(2), u, s.at(0)}));
          n->term()->s.insert(n->term()->s.end(), s.begin() + 3, s.end());
          term = true;
          continue;
        }
        const bool tail = c->kind == abiInsn::kind_t::tail, ind = is_jalr(w) or is_jr(w);
        ins_t *k = new ins_t(CALL, std::vector<ins_t*>(s.begin(), s.begin() + (ind ? 10 : 9)));
        k->pc = pc;
        if(ind and (w >> 20)) {
          ins_t *o = add(new ins_t(CONST, {}, static_cast<uint32_t>(static_cast<int32_t>(w) >> 20)));
          k->s[9] = add(new ins_t(ADD, {k->s[9], o}));
        }
        if(not(ind)) {
          isDirectBranchOrJump(w, pc, t);
          k->imm = static_cast<uint32_t>(t);	/* the callee's address, until every function exists */
        }
        add(k);
        for(callProj *q : c->projs) {
          ins_t *r = vm.at(q);
          if(q->destRegister() == 10 or q->destRegister() == 11) {
            r->op = PROJ;
            r->s = {k};
            r->imm = q->destRegister();
          }
          add(r);
        }
        if(tail) {
          ins_t *r0 = add(new ins_t(PROJ, {k}, 10)), *r1 = add(new ins_t(PROJ, {k}, 11));
          std::vector<ins_t*> r = {r0, r1, add(new ins_t(UNDEF)), s.at(9 + ind), s.at(8)};
          r.insert(r.end(), s.begin() + 10 + ind, s.end());
          add(new ins_t(RET, r));
          term = true;
        }
        continue;
      }
      if(is_branch(w)) {
        static const int conds[8] = {EQ, NE, -1, -1, LT, GE, LTU, GEU};
        isDirectBranchOrJump(w, pc, t);
        ins_t *br = add(new ins_t(BR, {s.at(0), s.at(1)}));
        br->aa = conds[(w >> 12) & 7];
        br->pc = pc;
        n->succs = {at.at(static_cast<uint32_t>(t)), at.at(pc + 4)};
        assert(n->succs[0] != n->succs[1]);
        term = true;
        continue;
      }
      if(is_j(w)) {
        isDirectBranchOrJump(w, pc, t);
        add(new ins_t(JMP));
        n->succs = {at.at(static_cast<uint32_t>(t))};
        term = true;
        continue;
      }
      if((w & 127) == 0x0f or ((w & 127) == 0x13 and ((w >> 7) & 31) == 0)) {	/* fence, nop */
        continue;
      }
      if((w & 127) == 0x13 and ((w >> 12) & 7) == 0 and (w >> 20) == 0 and s.empty()) {
        fprintf(stderr, "rvopt: move without a source at %x\n", pc);
        exit(-1);
      }
      ins_t *d = decode(p, w, pc, s, pre);
      for(ins_t *q : pre) {
        add(q);
      }
      *v = *d;
      v->pc = pc;
      add(v);
    }
    if(not(term)) {
      add(new ins_t(JMP));
      auto nx = at.find(b->getInsns().back()->getAddr() + 4);
      if(nx == at.end()) {			/* the compiler knew it can't get here */
        blk_t *u = f->new_blk();
        u->ins.push_back(new ins_t(JMP));
        u->ins[0]->blk = u;
        u->preds = {n, u};
        u->succs = {u};
        n->succs = {u};
      }
      else {
        n->succs = {nx->second};
      }
    }
  }
}

/* An argument register that holds what the caller itself was passed in it, on the paths without a
 * call, and is clobbered on the others, isn't an argument: had it mattered, the compiler would have
 * saved it.  Folding the phi would turn that junk into something worth keeping. */
static void junk_args(fn_t *f) {
  ins_t *und = nullptr;
  for(blk_t *b : f->blks) {
    for(size_t at = 0; at < b->ins.size(); at++) {
      ins_t *i = b->ins[at];
      for(int n = 0; i->op == CALL and n < 8; n++) {
        std::vector<const ins_t*> st = {i->s[n]};
        std::set<const ins_t*> seen = {i->s[n]};
        bool real = i->s[n]->op != PHI, clobbered = false;
        while(not(st.empty())) {
          const ins_t *q = st.back();
          st.pop_back();
          if(q->op == PHI) {
            for(const ins_t *s : q->s) {
              if(seen.insert(s).second) {
                st.push_back(s);
              }
            }
          }
          else {
            clobbered |= q->op == UNDEF;
            real |= q->op != UNDEF and not(q->op == PARAM and q->imm == 10 + n);
          }
        }
        if(clobbered and not(real)) {
          if(und == nullptr) {
            und = new ins_t(UNDEF);
            und->blk = f->entry();
            f->entry()->ins.insert(f->entry()->ins.begin(), und);
            at += b == f->entry();
          }
          i->s[n] = und;
        }
      }
    }
  }
}

void lift(prog_t &p) {
  p.fns.clear();
  for(auto &fa : p.funcs) {
    fn_t *f = new fn_t;
    f->name = fa.second;
    f->addr = fa.first;
    p.fns.push_back(f);
  }
  for(fn_t *f : p.fns) {
    (p.m68k ? lift68k : lift_fn)(p, f, p.fsize.at(f->addr));
    junk_args(f);
    renumber(f);
    verify(f, "lift");
  }
  for(fn_t *f : p.fns) {
    for(blk_t *b : f->blks) {
      for(ins_t *i : b->ins) {
        if(i->op == CALL and i->s.size() == 9) {
          i->fn = p.find(i->imm);
          if(i->fn == nullptr) {
            fprintf(stderr, "rvopt: call to %x, which isn't a function\n", static_cast<uint32_t>(i->imm));
            exit(-1);
          }
        }
        if(i->op == FADDR) {
          i->fn = p.find(i->imm);
          i->fn->addr_taken = true;
        }
      }
    }
  }
  for(auto &c : p.code_ptrs) {
    p.find(c.second)->addr_taken = true;
  }
  if(p.m68k) {				/* again, until no access is misaligned */
    p.resplit = false;
    run(p, false);
    run(p, true);
    if(p.resplit) {
      lift(p);
    }
  }
}
