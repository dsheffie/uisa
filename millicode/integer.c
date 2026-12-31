// Integer instructions the PLA does not handle.

// DBcc Dn,<disp> (DBF is a PLA flow). An odd target is an address error, at
// the gexit, whatever the condition. (First: see ea.c.)
entry void dbcc(void) {
  u32 op = __opword();
  u32 disp = (s16)(__ext01() >> 16) + 2;
  if (!(disp & 1)) {
    if (cond_holds((op >> 8) & 15)) done(__next_pc());
    u32 dn = __rdg(op & 7);
    u32 n = dn - 1;
    __wrg(op & 7, __mrg16(dn, n));
    if ((n & 0xffff) == 0xffff) done(__next_pc());
  }
  done(__rdg(GPC) + disp);
}

// CMPM (Ay)+,(Ax)+
entry void cmpm(void) {
  u32 op = __opword();
  u32 ay = op & 7;
  u32 ax = (op >> 9) & 7;
  u32 code = (op >> 6) & 3;              // 0 = B, 1 = W, 2 = L
  u32 size = 1 << code;
  u32 a = __rdg(A0 + ay);
  u32 a2 = a + an_step(ay, size);
  u32 b = a2;                            // Ay = Ax: the second operand is the next one
  if (ax != ay) b = __rdg(A0 + ax);
  u32 b2 = b + an_step(ax, size);
  if (code == 0) {
    u32 s = __ld_8u_gd(a);
    __cmp_8(__ld_8u_gd(b), s);
  } else if (code == 1) {
    u32 s = __ld_16u_gd(a);
    __cmp_16(__ld_16u_gd(b), s);
  } else {
    u32 s = __ld_32_gd(a);
    __cmp_32(__ld_32_gd(b), s);
  }
  __wrg(A0 + ay, a2);
  __wrg(A0 + ax, b2);
  done(__next_pc());
}

// MULU.L / MULS.L <ea>,Dl  and  <ea>,Dh:Dl
entry void mull(void) {
  u32 op = __opword();
  u32 ea = op & 0x3f;
  u32 ext = __ext01() >> 16;
  u32 dl = (ext >> 12) & 7;
  u32 npc = __next_pc();
  u32 addr;
  u32 s = src_long(ea, __ext01(), __ext23(), npc, addr);
  u32 d = __rdg(dl);
  if (!(ext & 0x400)) {                  // 32 bits; V: the product does not fit
    u32 p;
    if (ext & 0x800) p = __muls_32(d, s);
    else p = __mulu_32(d, s);
    __wrg(dl, p);
  } else {
    u32 lo = d * s;
    u32 hi;
    if (ext & 0x800) hi = __mulh(d, s);
    else hi = __mulhu(d, s);
    __wrg(dl, lo);
    __wrg(ext & 7, hi);
    u32 ccr = __rdccr() & CCR_X;
    if ((lo | hi) == 0) ccr |= CCR_Z;
    if ((s32)hi < 0) ccr |= CCR_N;
    __wrccr(ccr);
  }
  commit_an(ea, 4, addr);
  done(npc);
}

// MOVES <ea>,Rn / Rn,<ea> (privileged; guest alternate space: SFC / DFC)
entry void moves(void) {
  privileged();
  u32 op = __opword();
  u32 ea = op & 0x3f;
  u32 ext = __ext01() >> 16;
  u32 rn = ext >> 12;
  u32 code = (op >> 6) & 3;              // 0 = B, 1 = W, 2 = L
  u32 size = 1 << code;
  ea_res r = ea_addr(ea, size, 4, __ext01(), __ext23(), __next_pc());
  u32 v = __rdg(rn);
  if (ext & 0x800) {
    if (code == 0) __st_8_ga(r.addr, v);
    else if (code == 1) __st_16_ga(r.addr, v);
    else __st_32_ga(r.addr, v);
    commit_an(ea, size, r.addr);
  } else {
    if (code == 0) {
      u32 x = __ld_8u_ga(r.addr);
      if (rn >= 8) v = (s8)x;
      else v = __mrg8(v, x);
    } else if (code == 1) {
      u32 x = __ld_16u_ga(r.addr);
      if (rn >= 8) v = (s16)x;
      else v = __mrg16(v, x);
    } else {
      v = __ld_32_ga(r.addr);
    }
    commit_an(ea, size, r.addr);
    __wrg(rn, v);                        // (last: it wins when Rn is the EA's An)
  }
  done(r.next_pc);
}
