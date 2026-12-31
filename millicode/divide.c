// DIVU.W / DIVS.W and DIVU.L / DIVS.L.
//
// 68040 behaviour (as Previous models it): on overflow V = 1, C = 0 and the
// destination registers, N and Z are unchanged; dividing by zero clears C,
// leaves the other flags alone and raises vector 5 with a format 2 frame
// (stacked PC = next instruction, address = this instruction). Any (An)+ /
// -(An) update of the source EA happens before the zero check.

inline void div_zero(u32 npc) {
  __wrccr(__rdccr() & 0x1e);
  __wrg(GPC, npc);
  __gfault(5);
}

// <ea>,Dn: 32 / 16 -> remainder:quotient in Dn
entry void divw(void) {
  u32 op = __opword();
  u32 npc = __next_pc();
  u32 v = src_word(op, __ext01(), __ext23(), npc);
  if (v == 0) div_zero(npc);
  u32 dn = (op >> 9) & 7;
  if (op & 0x100) __wrg(dn, __divs_16(__rdg(dn), v));
  else __wrg(dn, __divu_16(__rdg(dn), v));
  done(npc);
}

// <ea>,Dq (32/32) and <ea>,Dr:Dq (64/32). Extension word: Dq in 14:12,
// signed in bit 11, 64-bit dividend in bit 10, Dr in 2:0. Dr = remainder,
// then Dq = quotient (so Dq wins when Dr = Dq, the 32-bit form).
entry void divl(void) {
  u32 op = __opword();
  u32 ea = op & 0x3f;
  u32 ext = __ext01() >> 16;
  u32 npc = __next_pc();
  u32 addr;
  u32 v = src_long(ea, __ext01(), __ext23(), npc, addr);
  commit_an(ea, 4, addr);
  if (v == 0) div_zero(npc);
  u32 dq = (ext >> 12) & 7;
  u32 dr = ext & 7;
  u32 lo = __rdg(dq);
  u32 sgn = ext & 0x800;
  u32 q;
  u32 r;
  if (!(ext & 0x400)) {
    if (sgn) {
      if (lo == 0x80000000u && v == 0xffffffffu) goto overflow;
      q = (s32)lo / (s32)v;
      r = (s32)lo % (s32)v;
    } else {
      q = lo / v;
      r = lo % v;
    }
  } else {
    u32 hi = __rdg(dr);
    u32 dneg = 0;                        // the dividend was negative
    u32 qneg = 0;                        // the quotient is
    if (sgn) {                           // divide magnitudes, then fix the signs
      if ((s32)hi < 0) {
        dneg = 1;
        lo = 0 - lo;
        hi = ~hi;
        if (lo == 0) hi = hi + 1;
      }
      qneg = dneg;
      if ((s32)v < 0) {
        qneg = qneg ^ 1;
        v = 0 - v;
      }
    }
    if (hi == 0) {
      q = lo / v;
      r = lo % v;
    } else {
      if (hi >= v) goto overflow;        // the quotient would not fit in 32 bits
      for (u32 n = 32; n != 0; n = n - 1) {   // restoring division
        u32 top = hi >> 31;
        hi = (hi << 1) | (lo >> 31);
        lo = lo << 1;
        if (top || hi >= v) {
          hi = hi - v;
          lo = lo | 1;
        }
      }
      q = lo;
      r = hi;
    }
    if (sgn) {
      if (q > 0x7fffffffu + qneg) goto overflow;
      if (qneg) q = 0 - q;
      if (dneg) r = 0 - r;               // the remainder takes the dividend's sign
    }
  }
  __wrg(dr, r);
  __wrg(dq, q);
  __wrccr(ccr_nz(q));
  done(npc);
overflow:
  __wrccr((__rdccr() & 0x1e) | 2);
  done(npc);
}
