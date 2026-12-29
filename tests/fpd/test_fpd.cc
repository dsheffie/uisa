/* The FPU instructions on the uisa engine (millicode/fpd.c and the model's FP
 * ops) against q800sim's interpreter: random instructions with operands chosen
 * to hit the corners, each compared in full (registers, FPU state, stores,
 * exceptions).  Every vector points at an FSAVE / FRESTORE pair, so a trap's
 * frame is checked too, marked at times for FRESTORE to resume.
 *
 *   test_fpd [tests [seed]] */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "cpu.hh"
#include "uisa_engine.h"
#include "uisa_machine.h"
using namespace uisa_model;

static uint64_t g_seed;
static uint32_t rnd() {
  g_seed ^= g_seed << 13;
  g_seed ^= g_seed >> 7;
  g_seed ^= g_seed << 17;
  return (uint32_t)((g_seed * 0x2545f4914f6cdd1dull) >> 32);
}
static uint64_t rnd64() { return ((uint64_t)rnd() << 32) | rnd(); }

static const uint32_t MEM = 1u << 16;
struct ram_t : bus_t {
  std::vector<uint8_t> m = std::vector<uint8_t>(MEM);
  bool read(uint32_t pa, int size, uint32_t &v) override {
    if(pa >= MEM || pa + size > MEM) {
      return false;
    }
    v = 0;
    for(int i = 0; i < size; i++) {
      v = (v << 8) | m[pa + i];
    }
    return true;
  }
  bool write(uint32_t pa, int size, uint32_t v) override {
    if(pa >= MEM || pa + size > MEM) {
      return false;
    }
    for(int i = size - 1; i >= 0; i--) {
      m[pa + i] = (uint8_t)v;
      v >>= 8;
    }
    return true;
  }
  int irq_level() override { return 0; }
  void put16(uint32_t a, uint32_t v) { write(a, 2, v & 0xffff); }
  void put32(uint32_t a, uint32_t v) { write(a, 4, v); }
};
struct host_t : EngineHost {
  ram_t &b;
  explicit host_t(ram_t &b) : b(b) {}
  bool read(int, uint32_t va, int n, uint32_t &v) override { return b.read(va, n, v); }
  uint32_t probe(int, uint32_t, bool) override { return 0; }
  void mmu_flush() override {}
};

/* a value near the edges of some precision's range, or an odd encoding */
static fx80::num_t value() {
  static const int edge[] = {0, 1, 63, 64, 0x3f81 - 24, 0x3f81, 0x407e, 0x407f, 0x3c01 - 53, 0x3c01, 0x43fe, 0x43ff, 0x7ffd, 0x7ffe};
  fx80::num_t r;
  int e = 0;
  switch(rnd() % 8)
    {
    case 0: e = edge[rnd() % 14] + (int)(rnd() % 5) - 2; break;
    case 1: e = (int)(rnd() & 0x7fff); break;
    case 2: e = 0x7fff; break;
    case 3: e = 16383 + (int)(rnd() % 70) - 3; break;
    default: e = 16383 + (int)(rnd() % 9) - 4; break;
    }
  e = e < 0 ? 0 : e > 0x7fff ? 0x7fff : e;
  uint64_t m = rnd64();
  switch(rnd() % 9)
    {
    case 0: m = 1ull << 63; break;
    case 1: m = 0; break;
    case 2: m = ~0ull << (rnd() & 63); break;
    case 3: m |= 1ull << 63; m &= ~0ull << 40; break;
    case 4: m |= 1ull << 63; m &= ~0ull << 11; break;
    case 5: m = (1ull << 63) | (1ull << (rnd() & 63)); break;
    case 6: m >>= rnd() & 63; break;
    default: m |= 1ull << 63; break;
    }
  r.se = (uint16_t)(((rnd() & 1) << 15) | e);
  r.m = m;
  return r;
}

static void to_uisa(const state_t &s, uisa_m68k_state &u) {
  for(int i = 0; i < 8; i++) {
    u.r[i] = s.d[i];
    u.r[8 + i] = s.a[i];
    u.fp[i].m = s.fp[i].m;
    u.fp[i].se = s.fp[i].se;
  }
  u.pc = s.pc;
  u.sr = s.sr;
  const uint32_t ctl[UISA_CTL_NUM] = {s.vbr, s.sfc, s.dfc, s.cacr, s.tc, s.itt0, s.itt1, s.dtt0, s.dtt1,
                                      s.mmusr, s.urp, s.srp, s.usp, s.isp, s.msp};
  memcpy(u.ctl, ctl, sizeof ctl);
  u.fp_valid = UISA_FP_VALID;
  u.fpcr = s.fpcr;
  u.fpsr = s.fpsr;
  u.fpiar = s.fpiar;
  u.fpused = (s.fpu_null ? 0 : 1) | (s.fp_pend << 1);
}

/* an instruction at a; its class's name for the summary */
static const char *insn(ram_t &b, uint32_t a) {
  static const int modes[] = {0, 2, 3, 4, 5, 6, 7, 7, 1};
  int mode = modes[rnd() % 9], reg = rnd() & 7;
  if(mode == 7) {
    reg = (rnd() & 1) ? 4 : (int)(rnd() % 6);
  }
  uint32_t ea = (mode << 3) | reg, ext = 0, op = 0xf200 | ea;
  const char *name = "arith";
  static const uint8_t ops[] = {0, 1, 3, 4, 0x18, 0x1a, 0x1e, 0x1f, 0x20, 0x22, 0x23, 0x24, 0x26, 0x27, 0x28, 0x38, 0x3a,
                                0x40, 0x44, 0x41, 0x45, 0x58, 0x5c, 0x5a, 0x5e, 0x60, 0x64, 0x62, 0x66, 0x63, 0x67, 0x68, 0x6c};
  switch(rnd() % 16)
    {
    case 0: case 1: case 2: case 3: case 4: case 5:
      ext = ((rnd() & 63) << 7) | ops[rnd() % sizeof ops];
      break;
    case 6: case 7: case 8:
      name = "arith mem";
      ext = 0x4000 | ((rnd() & 63) << 7) | ops[rnd() % sizeof ops];
      break;
    case 9: case 10: name = "move out"; ext = 0x6000 | (rnd() & 0x1fff); break;
    case 11: name = "fmovecr"; op = 0xf200; ext = 0x5c00 | (rnd() & 0x3ff); break;
    case 12: name = "fmovem"; ext = 0x8000 | (rnd() & 0x7fff); break;
    case 13: name = "fcc"; op = 0xf240 | (rnd() & 0xff); ext = rnd() & 0x3f; break;
    case 14: name = "save"; op = 0xf300 | (rnd() & 0x7f); ext = rnd() & 0xf; break;
    default: name = "any"; ext = rnd(); break;
    }
  b.put16(a, op);
  b.put16(a + 2, ext);
  /* what follows is an index word, a displacement or an immediate */
  fx80::num_t v = value();
  switch(rnd() % 4)
    {
    case 0: b.put32(a + 4, (uint32_t)v.se << 16); b.put32(a + 8, (uint32_t)(v.m >> 32)); b.put32(a + 12, (uint32_t)v.m); break;
    case 1: { uint64_t d = fx80::to_d(v); b.put32(a + 4, (uint32_t)(d >> 32)); b.put32(a + 8, (uint32_t)d); break; }
    case 2: b.put32(a + 4, fx80::to_s(v)); break;
    default: b.put16(a + 4, rnd() & 0x0fff); b.put16(a + 6, rnd() & 0xfffe); break;
    }
  return name;
}

int main(int argc, char **argv) {
  const long tests = argc > 1 ? atol(argv[1]) : 1000000;
  g_seed = 0x9e3779b97f4a7c15ull * (argc > 2 ? strtoull(argv[2], nullptr, 0) + 1 : 1);
  ram_t rb, eb;
  state_t s;
  host_t host(eb);
  long bad = 0, steps = 0, traps = 0;
  std::map<std::string, long> n, fell;
  for(long t = 0; t < tests && bad < 20; t++) {
    /* memory: operands of every format in [0x4000, 0x8000), new ones each time */
    if(t % 64 == 0) {
      for(uint32_t a = 0; a < MEM; a += 4) {
        rb.put32(a, rnd());
      }
      for(uint32_t v = 0; v < 256; v++) {
        rb.put32(4 * v, 0x0c00);
      }
      for(uint32_t a = 0x4000; a < 0x8000; a += 12) {
        fx80::num_t v = value();
        uint64_t d = fx80::to_d(v);
        switch(rnd() & 3)
          {
          case 0: rb.put32(a, fx80::to_s(v)); rb.put32(a + 4, fx80::to_s(value())); break;
          case 1: rb.put32(a, (uint32_t)(d >> 32)); rb.put32(a + 4, (uint32_t)d); break;
          default: rb.put32(a, ((uint32_t)v.se << 16) | (rnd() & 0xffff)); rb.put32(a + 4, (uint32_t)(v.m >> 32)); rb.put32(a + 8, (uint32_t)v.m); break;
          }
      }
      eb.m = rb.m;
    }
    for(ram_t *b : {&rb, &eb}) {                 /* (a store may have hit it) */
      b->put16(0x0c00, 0xf327);                  /* FSAVE -(A7) */
      b->put16(0x0c02, 0xf35f);                  /* FRESTORE (A7)+ */
    }
    const uint32_t pc = 0x1000;
    const char *name = insn(rb, pc);
    memcpy(&eb.m[pc], &rb.m[pc], 16);
    s = state_t();
    s.bus = &rb;
    s.sr = (rnd() & 7) ? 0x2700 : 0x0000;
    s.sr |= rnd() & 0x1f;
    s.pc = pc;
    for(int i = 0; i < 8; i++) {
      s.d[i] = (rnd() & 1) ? rnd() : (rnd() & 0xff);
      s.a[i] = 0x5000 + (rnd() & 0x1ffe);
      s.fp[i] = value();
    }
    if(rnd() & 1) {
      s.fp[rnd() & 7] = s.fp[rnd() & 7];         /* equal operands */
    }
    s.a[7] = 0xa000;
    s.isp = s.usp = s.msp = 0xb000;
    s.fpcr = rnd() & 0xf0;
    s.fpsr = rnd() & 0x0ffffff8;
    s.fpiar = rnd();
    s.fpu_null = (rnd() & 7) == 0;
    uisa_m68k_state u = uisa_m68k_state();
    to_uisa(s, u);
    uint32_t marked = 0;
    for(int k = 0; k < 3; k++) {
      const uint32_t ipc = s.pc;
      uint32_t op = 0;
      rb.read(s.pc, 2, op);
      EngineResult r;
      std::string why;
      n[name]++;
      steps++;
      const int st = engine_step((uint16_t)op, u, host, r);
      bool ok = st == E_DONE && !(u.pc & 1);     /* (an odd target faults at its fetch, not here) */
      for(const EngineStore &w : r.stores) {
        ok = ok && w.addr < MEM && w.addr + w.size <= MEM;
      }
      s.exec_one();
      if(!ok) {
        if(st == E_FALLBACK) {
          fell[r.why]++;
        }
        else {
          fell["access or address error"]++;
        }
        eb.m = rb.m;
        break;
      }
      for(const EngineStore &w : r.stores) {
        eb.write(w.addr, w.size, w.value);
      }
      uisa_m68k_state x = uisa_m68k_state();
      to_uisa(s, x);
      char q[200];
      for(int i = 0; i < 16; i++) {
        if(u.r[i] != x.r[i]) {
          snprintf(q, sizeof q, " %c%d %08x/%08x", i < 8 ? 'd' : 'a', i & 7, u.r[i], x.r[i]);
          why += q;
        }
      }
      for(int i = 0; i < 8; i++) {
        if(u.fp[i].se != x.fp[i].se || u.fp[i].m != x.fp[i].m) {
          snprintf(q, sizeof q, " fp%d %04x.%016llx/%04x.%016llx", i, u.fp[i].se, (unsigned long long)u.fp[i].m, x.fp[i].se, (unsigned long long)x.fp[i].m);
          why += q;
        }
      }
      if(u.pc != x.pc || u.sr != x.sr || u.fpcr != x.fpcr || u.fpsr != x.fpsr || u.fpiar != x.fpiar || u.fpused != x.fpused) {
        snprintf(q, sizeof q, " pc %x/%x sr %x/%x fpcr %x/%x fpsr %08x/%08x fpiar %x/%x used %x/%x", u.pc, x.pc, u.sr, x.sr,
                 u.fpcr, x.fpcr, u.fpsr, x.fpsr, u.fpiar, x.fpiar, u.fpused, x.fpused);
        why += q;
      }
      if(memcmp(&eb.m[0], &rb.m[0], MEM) != 0) {
        for(uint32_t a = 0; a < MEM; a++) {
          if(eb.m[a] != rb.m[a]) {
            snprintf(q, sizeof q, " mem[%x] %02x/%02x", a, eb.m[a], rb.m[a]);
            why += q;
            break;
          }
        }
        eb.m = rb.m;
      }
      if(!why.empty()) {
        uint32_t w[4];
        for(int i = 0; i < 4; i++) {
          rb.read(ipc + 4 * i, 4, w[i]);
        }
        printf("test %ld.%d %s: %08x %08x %08x %08x (engine/reference)%s\n", t, k, name, w[0], w[1], w[2], w[3], why.c_str());
        bad++;
        break;
      }
      if(s.pc != 0x0c00 && s.pc != 0x0c02) {
        break;
      }
      traps += s.pc == 0x0c00;
      if(s.pc == 0x0c02 && (rnd() & 1) && s.a[7] + 100 < MEM && rb.m[s.a[7] + 1] == 0x60 && (rb.m[s.a[7] + 64] >> 5) == 2) {
        marked = s.a[7] + 8;
        rb.m[marked] = eb.m[marked] = 0xfe;       /* software has converted the operand */
        fx80::num_t v = value();
        for(ram_t *b : {&rb, &eb}) {
          b->put32(s.a[7] + 88, (uint32_t)v.se << 16);
          b->put32(s.a[7] + 92, (uint32_t)(v.m >> 32));
          b->put32(s.a[7] + 96, (uint32_t)v.m);
        }
      }
    }
    if(marked) {                                 /* no later test finds what is left of it */
      rb.m[marked] = eb.m[marked] = 0;
    }
  }
  for(auto &p : n) {
    printf("  %-10s %ld\n", p.first.c_str(), p.second);
  }
  for(auto &p : fell) {
    printf("  not run: %s %ld\n", p.first.c_str(), p.second);
  }
  printf("test_fpd: %ld instructions, %ld traps, %ld failures\n", steps, traps, bad);
  return bad != 0;
}
