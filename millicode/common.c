// Shared by the millicode's C sources (millicode/m68k.c includes them all).
//
// Entry (spec/uisa.yaml, entry point `insn`): __opword(), the extension
// words 0:1 and 2:3 in __ext01() and __ext23() (the first in bits 31:16),
// and __next_pc(), the next sequential instruction's address (computed from
// the opword alone: a full-format index word makes it longer, ea.c).
// gpc holds the instruction's own address until __gexit; gsr the SR's system
// byte (bits 15:8); the CCR is the renamed flags. Guest registers are
// numbered 0-7 = D0-D7, 8-15 = A0-A7.
//
// Faults before commits: every access that can fault comes before the first
// change of a guest register, flag or byte, so a fault restarts the
// instruction (tools/prove_pnr.cc proves it).

const u32 SR_T = 0xc000;
const u32 SR_S = 0x2000;
const u32 SR_M = 0x1000;
const u32 SR_I = 0x0700;

// end the instruction: go on at npc
inline void done(u32 npc) {
  __wrg(GPC, npc);
  __gexit();
}

// a trap that stacks the next instruction's address
inline void trap_after(u32 npc, u32 vector) {
  __wrg(GPC, npc);
  __gfaultr(vector);
}

inline void privileged(void) {
  if (!(__rdg(GSR) & SR_S)) __gfault(8);
}

// the CCR for a 32-bit result: N and Z, V = C = 0, X kept
inline u32 ccr_nz(u32 v) {
  u32 ccr = __rdccr() & CCR_X;
  if (v == 0) ccr |= CCR_Z;
  if ((s32)v < 0) ccr |= CCR_N;
  return ccr;
}

// nonzero if guest condition cc (0-15) holds
u32 cond_holds(u32 cc) {
  switch (cc & 15) {
    case 0: return __s_t();
    case 1: return __s_f();
    case 2: return __s_hi();
    case 3: return __s_ls();
    case 4: return __s_cc();
    case 5: return __s_cs();
    case 6: return __s_ne();
    case 7: return __s_eq();
    case 8: return __s_vc();
    case 9: return __s_vs();
    case 10: return __s_pl();
    case 11: return __s_mi();
    case 12: return __s_ge();
    case 13: return __s_lt();
    case 14: return __s_gt();
    default: return __s_le();
  }
}

// Load SR: flags, system byte, and switch stacks if S or M changes (the
// active A7 is USP, or ISP / MSP by M with S set).
void set_sr(u32 sr) {
  __wrccr(sr);
  u32 old = __rdg(GSR);
  u32 now = sr & (SR_T | SR_S | SR_M | SR_I);
  if ((now ^ old) & (SR_S | SR_M)) {
    if (!(old & SR_S)) __csrw(CSR_USP, __rdg(A7));
    else if (old & SR_M) __csrw(CSR_MSP, __rdg(A7));
    else __csrw(CSR_ISP, __rdg(A7));
    if (!(now & SR_S)) __wrg(A7, __csrr(CSR_USP));
    else if (now & SR_M) __wrg(A7, __csrr(CSR_MSP));
    else __wrg(A7, __csrr(CSR_ISP));
  }
  __wrg(GSR, now);
}
