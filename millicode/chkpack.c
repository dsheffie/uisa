// CHK, CHK2 / CMP2, PACK, UNPK and MOVEP.

// CHK.W / CHK.L <ea>,Dn: trap (vector 6, format 2) if Dn < 0 or Dn > <ea>,
// signed. N is set or cleared by the failing compare and kept when in
// bounds; Z = (Dn == 0), V = C = 0, as q800sim (all but N undefined).
entry void chk(void) {
  u32 op = __opword();
  u32 ea = op & 0x3f;
  u32 npc = __next_pc();
  s32 bound;
  s32 d;
  if (op & 0x80) {                       // .W
    bound = (s16)src_word(op, __ext01(), __ext23(), npc);
    d = (s16)__rdg((op >> 9) & 7);
  } else {
    if (ea < 8) bound = __rdg(ea);
    else if (ea == 0x3c) bound = __ext01();
    else {
      ea_res r = ea_addr(ea, 4, 2, __ext01(), __ext23(), npc);
      npc = r.next_pc;
      bound = __ld_32_gd(r.addr);
      commit_an(ea, 4, r.addr);
    }
    d = __rdg((op >> 9) & 7);
  }
  u32 ccr = __rdccr() & (CCR_X | CCR_N);
  if (d == 0) ccr |= CCR_Z;
  if (d < 0) ccr |= CCR_N;
  else if (bound < d) ccr &= ~CCR_N;
  __wrccr(ccr);
  if (d < 0 || bound < d) trap_after(npc, 6);
  done(npc);
}

// CMP2 / CHK2 <ea>,Rn: Z = Rn equals a bound, C = Rn outside them (N and V,
// undefined, are kept); CHK2 traps on C. The bounds and a Dn sign-extend to
// 32 bits, an An is whole. Outside is (Rn - lower) > (upper - lower),
// unsigned: one compare for signed and for unsigned bounds.
entry void chk2(void) {
  u32 op = __opword();
  u32 ext = __ext01() >> 16;
  u32 rn = ext >> 12;
  u32 code = (op >> 9) & 3;              // 0 = B, 1 = W, 2 = L
  ea_res r = ea_addr(op & 0x3f, 1 << code, 4, __ext01(), __ext23(), __next_pc());
  u32 v = __rdg(rn);
  u32 lo;
  u32 hi;
  if (code == 0) {
    lo = __ld_8s_gd(r.addr);
    hi = __ld_8s_gd(r.addr + 1);
    if (rn < 8) v = (s8)v;
  } else if (code == 1) {
    lo = __ld_16s_gd(r.addr);
    hi = __ld_16s_gd(r.addr + 2);
    if (rn < 8) v = (s16)v;
  } else {
    lo = __ld_32_gd(r.addr);
    hi = __ld_32_gd(r.addr + 4);
  }
  u32 outside = v - lo > hi - lo;
  u32 ccr = (__rdccr() & (CCR_X | CCR_N | CCR_V)) | outside;
  if (v == lo || v == hi) ccr |= CCR_Z;
  __wrccr(ccr);
  if (outside & (ext >> 11)) trap_after(r.next_pc, 6);
  done(r.next_pc);
}

// PACK / UNPK Dy,Dx,#adj and -(Ay),-(Ax),#adj. The flags are unaffected.
// Both registers are written after the store, so a fault restarts it.

// digits 11:8 and 3:0 as a byte, and back
inline u32 pack_digits(u32 v) { return ((v >> 4) & 0xf0) | (v & 0xf); }
inline u32 unpack_digits(u32 v) { return ((v << 4) & 0xf00) | (v & 0xf); }

entry void pack(void) {
  u32 op = __opword();
  u32 y = op & 7;
  u32 x = (op >> 9) & 7;
  u32 adj = __ext01() >> 16;
  if (!(op & 8)) {
    __wrg(x, __mrg8(__rdg(x), pack_digits(__rdg(y) + adj)));
    done(__next_pc());
  }
  u32 ay = __rdg(A0 + y) - 2;
  u32 v = __ld_16u_gd(ay);
  u32 ax = ay;                           // Ay = Ax: decremented twice
  if (x != y) ax = __rdg(A0 + x);
  ax = ax - an_step(x, 1);
  __st_8_gd(ax, pack_digits(v + adj));
  __wrg(A0 + y, ay);
  __wrg(A0 + x, ax);
  done(__next_pc());
}

entry void unpk(void) {
  u32 op = __opword();
  u32 y = op & 7;
  u32 x = (op >> 9) & 7;
  u32 adj = __ext01() >> 16;
  if (!(op & 8)) {
    __wrg(x, __mrg16(__rdg(x), unpack_digits(__rdg(y)) + adj));
    done(__next_pc());
  }
  u32 ay = __rdg(A0 + y) - an_step(y, 1);
  u32 v = __ld_8u_gd(ay);
  u32 ax = ay;
  if (x != y) ax = __rdg(A0 + x);
  ax = ax - 2;
  __st_16_gd(ax, unpack_digits(v) + adj);
  __wrg(A0 + y, ay);
  __wrg(A0 + x, ax);
  done(__next_pc());
}

// MOVEP (d16,Ay),Dx / Dx,(d16,Ay): bytes at every other address, high byte
// first. A fault restarts it, so it may store its first bytes again.
entry void movep(void) {
  u32 op = __opword();
  u32 a = __rdg(A0 + (op & 7)) + (s16)(__ext01() >> 16);
  u32 dx = (op >> 9) & 7;
  u32 d = __rdg(dx);
  u32 is_long = op & 0x40;
  if (op & 0x80) {                       // Dx to memory
    if (is_long) {
      __st_8_gd(a, d >> 24);
      __st_8_gd(a + 2, d >> 16);
      a = a + 4;
    }
    __st_8_gd(a, d >> 8);
    __st_8_gd(a + 2, d);
    done(__next_pc());
  }
  u32 v = __ld_8u_gd(a) << 8;
  v = v | __ld_8u_gd(a + 2);
  if (is_long) {
    v = (v << 8) | __ld_8u_gd(a + 4);
    v = (v << 8) | __ld_8u_gd(a + 6);
  } else {
    v = __mrg16(d, v);
  }
  __wrg(dx, v);
  done(__next_pc());
}
