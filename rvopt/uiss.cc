/* Runs a uisa image on the spec's own generated decoder and semantics (uisa's
 * compiler/tests/iss.h), with flat memory and the writeback loads and stores.
 *   uiss IMAGE.hex DATA_LO DATA_HI     run; a2, a checksum of the data, and counts
 * IMAGE.hex.sp, if there, has lines ".sp FUNCTION SP" for the RV32 program: each function may only
 * be entered with an sp it had there; and ".fn FUNCTION RV32ADDRESS": the functions whose address
 * is taken, for the checksum, since pointers to code are the one thing in memory that differs.
 */
#include <algorithm>
#include <cassert>
#include <cinttypes>
#include <functional>
#include <map>
#include <set>
#include <cstdio>
#include <fstream>
static uint32_t membyte(uint32_t) { return 0; }
#include "iss.h"
#undef GPC_INSN
namespace ir {			/* only for data_sum() */
#include "ir.hh"
}

static std::vector<uint8_t> g_mem(1 << 24);

int main(int argc, char *argv[]) {
  if(argc < 4) {
    return -1;
  }
  std::ifstream in(argv[1]);
  std::string t;
  uint32_t at = 0, entry = 0;
  while(in >> t) {
    if(t == "entry") {
      in >> t;
      entry = strtoul(t.c_str(), nullptr, 16);
    }
    else if(t[0] == '@') {
      at = strtoul(t.c_str() + 1, nullptr, 16);
    }
    else {
      const uint32_t w = strtoul(t.c_str(), nullptr, 16);
      for(int i = 0; i < 4; i++) {
        g_mem.at(at++) = w >> (24 - 8 * i);
      }
    }
  }
  const uint32_t lo = strtoul(argv[2], nullptr, 16), hi = strtoul(argv[3], nullptr, 16);
  auto word = [&](uint32_t a, int n) {
    uint32_t v = 0;
    for(int i = 0; i < n; i++) {
      v = v << 8 | g_mem[a + i];
    }
    return v;
  };
  std::set<std::pair<uint32_t, uint32_t>> sps;
  std::set<uint32_t> fns;
  std::ifstream spf(std::string(argv[1]) + ".sp");
  std::map<uint32_t, uint32_t> code;
  std::set<uint32_t> ends;			/* words that should end up holding a function's address */
  std::string what;
  for(uint32_t f, s; spf >> what >> std::hex >> f >> s; ) {
    if(what == ".fn") {
      code[f] = s;
      continue;
    }
    if(what == ".cp") {
      ends.insert(f);
      continue;
    }
    sps.insert({f, s});
    fns.insert(f);
  }
  uint32_t from = 0;
  FILE *trace = argc > 5 ? fopen(argv[5], "w") : nullptr;	/* stores outside the stack */
  /* dead stores: no byte was loaded before all of it was overwritten or the program ended */
  struct st_t { uint32_t pc; bool read; };
  std::vector<st_t> stores;
  std::vector<uint32_t> owner(g_mem.size(), 0);		/* 1 + the store that wrote each byte */
  Machine m;
  std::vector<dec_t> dc(g_mem.size() / 4);
  std::vector<uint64_t> cnt(g_mem.size() / 4, 0);
  uint32_t pc = entry;
  uint64_t n = 0;
  for(;; n++) {
    if(pc >= g_mem.size() or pc % 4 or n > 400000000) {
      fprintf(stderr, "uiss: stopped at %x after %" PRIu64 "\n", pc, n);
      return 1;
    }
    if(fns.count(pc) and (OPS[dc[from / 4].op].mnem[0] == 'j') and not(sps.count({pc, m.R[2]}))) {
      fprintf(stderr, "uiss: function at %x entered with sp %x, which it never had\n", pc, m.R[2]);
      return 1;
    }
    from = pc;
    if(cnt[pc / 4]++ == 0) {
      dc[pc / 4] = decode(word(pc, 4));
    }
    const dec_t &d = dc[pc / 4];
    const opinfo &o = OPS[d.op];
    const uint32_t a = m.R[d.rs1], b = o.reads_rs2 ? m.R[d.rs2] : d.imm;
    m.cur_pc = pc;
    m.next_pc = pc + 4;
    if(d.op == UISA_HALT) {
      break;
    }
    if(d.op == UISA_ILLEGAL) {
      fprintf(stderr, "uiss: illegal word at %x\n", pc);
      return 1;
    }
    if(o.is_load or o.is_store) {
      const bool post = strstr(o.mnem, ".post") != nullptr;
      const uint32_t ea = post ? a : a + d.imm;
      if(ea > g_mem.size() - 4 or ea % o.mem_bytes) {
        fprintf(stderr, "uiss: bad address %x at %x\n", ea, pc);
        return 1;
      }
      if(o.is_load) {
        const uint32_t v = word(ea, o.mem_bytes);
        for(int i = 0; i < o.mem_bytes; i++) {
          if(owner[ea + i]) {
            stores[owner[ea + i] - 1].read = true;
          }
        }
        m.R[d.rd] = o.load_signed ? static_cast<uint32_t>(SX(v, 8 * o.mem_bytes)) : v;
      }
      else {
        if(trace and ea < 0xf0000) {
          fprintf(trace, "%x %x @%x\n", ea, m.R[o.wb ? d.rs2 : d.rd] & MSK(8 * o.mem_bytes), pc);
        }
        stores.push_back({pc, false});
        for(int i = 0; i < o.mem_bytes; i++) {
          owner[ea + i] = stores.size();
          g_mem[ea + i] = m.R[o.wb ? d.rs2 : d.rd] >>	/* writeback forms: rd is the base */ (8 * (o.mem_bytes - 1 - i));
        }
      }
      if(post) {
        m.R[d.rs1] = a + d.imm;
      }
    }
    else if(o.gform != GF_NONE) {
      const gop_out g = gop_eval(o.gfn, o.gsize_bits, a, b, m.X, m.N, m.Z, m.V, m.C);
      if(o.writes_rd) {
        m.R[d.rd] = gop_writeback(o.gform, o.gsize_bits, m.R[d.rd], g.r);
      }
      if(o.flags_on and o.writes_nzvc) {
        m.N = g.N;
        m.Z = g.Z;
        m.V = g.V;
        m.C = g.C;
      }
    }
    else {
      m.base(d, a, b, d.imm);
      if(not(m.err.empty())) {
        fprintf(stderr, "uiss: %s at %x\n", m.err.c_str(), pc);
        return 1;
      }
    }
    m.R[0] = 0;
    pc = m.next_pc;
  }
  for(uint32_t a : ends) {
    auto c = code.find(word(a, 4));
    for(int i = 0; c != code.end() and i < 4; i++) {
      g_mem[a + i] = c->second >> (24 - 8 * i);
    }
  }
  const uint32_t sum = ir::data_sum(g_mem.data(), lo, hi);
  printf("uiss: %" PRIu64 " uops, a2 %08x sum %08x\n", n, m.R[12], sum);
  std::map<uint32_t, std::pair<uint64_t, uint64_t>> by;	/* pc: stores, dead ones */
  uint64_t dead = 0, always = 0;
  for(const st_t &x : stores) {
    by[x.pc].first++;
    by[x.pc].second += not(x.read);
    dead += not(x.read);
  }
  for(auto &x : by) {
    always += x.second.first == x.second.second ? x.second.first : 0;
  }
  fprintf(stderr, "stores %zu, never read %" PRIu64 ", at instructions whose stores are never read %" PRIu64 "\n", stores.size(), dead, always);
  std::vector<std::pair<uint64_t, uint32_t>> top;
  for(auto &x : by) {
    top.push_back({x.second.second, x.first});
  }
  std::sort(top.rbegin(), top.rend());
  for(size_t i = 0; i < top.size() and i < 8; i++) {
    fprintf(stderr, "  %x: %" PRIu64 " of %" PRIu64 "\n", top[i].second, top[i].first, by[top[i].second].first);
  }
  if(argc > 4) {			/* counts for a listing */
    FILE *fp = fopen(argv[4], "w");
    for(size_t i = 0; i < cnt.size(); i++) {
      if(cnt[i]) {
        fprintf(fp, "%zx %" PRIu64 "\n", i * 4, cnt[i]);
      }
    }
    fclose(fp);
  }
  return 0;
}
