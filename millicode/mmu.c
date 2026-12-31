// TAS, CAS, CAS2 and the 68040 cache and MMU instructions.

// TAS <ea>: test a byte, then set its bit 7 (locked read-modify-write). The
// unlocking store, which can fault, comes before the flags change.
entry void tas(void) {
  u32 op = __opword();
  u32 ea = op & 0x3f;
  if (ea < 8) {
    u32 d = __rdg(ea);
    __mov_8z(d);                         // N Z from the byte, V = C = 0
    __wrg(ea, d | 0x80);
    done(__next_pc());
  }
  ea_res r = ea_addr(ea, 1, 2, __ext01(), __ext23(), __next_pc());
  u32 v = __ldl_8_gd(r.addr);
  __stu_8_gd(r.addr, v | 0x80);
  __mov_8z(v);
  commit_an(ea, 1, r.addr);
  done(r.next_pc);
}

// CAS Dc,Du,<ea>: compare the operand at <ea> with Dc; if equal, store Du
// there, otherwise load the operand into Dc (a locked read-modify-write; a
// failed compare ends the sequence with unlock and writes nothing). Size in
// opword bits 10:9 (1 B, 2 W, 3 L); the extension word has Du in bits 8:6
// and Dc in bits 2:0. The store, or the unlock, comes before any guest
// register or flag changes. The flags are those of CMP Dc,<ea>. <ea> must be
// memory alterable; other modes raise the illegal instruction.
entry void cas(void) {
  u32 op = __opword();
  u32 ea = op & 0x3f;
  if (ea < 0x10 || ea >= 0x3a) __gfault(4);
  u32 code = (op >> 9) & 3;
  u32 size = 1 << (code - 1);
  u32 ext = __ext01() >> 16;
  u32 dc = ext & 7;
  u32 c = __rdg(dc);
  u32 u = __rdg((ext >> 6) & 7);
  ea_res r = ea_addr(ea, size, 4, __ext01(), __ext23(), __next_pc());
  if (code == 1) {
    u32 v = __ldl_8_gd(r.addr);
    u32 same = v == (c & 0xff);
    if (same) __stu_8_gd(r.addr, u);
    else __unlock();
    __cmp_8(v, c);
    if (!same) __wrg(dc, __mrg8(c, v));
  } else if (code == 2) {
    u32 v = __ldl_16_gd(r.addr);
    u32 same = v == (c & 0xffff);
    if (same) __stu_16_gd(r.addr, u);
    else __unlock();
    __cmp_16(v, c);
    if (!same) __wrg(dc, __mrg16(c, v));
  } else {
    u32 v = __ldl_32_gd(r.addr);
    if (v == c) __stu_32_gd(r.addr, u);
    else __unlock();
    __cmp_32(v, c);
    if (v != c) __wrg(dc, v);
  }
  commit_an(ea, size, r.addr);
  done(r.next_pc);
}

// CAS2 Dc1:Dc2,Du1:Du2,(Rn1):(Rn2) (word or long; opword bit 9 = long).
// Extension words: Rn in bits 15:12 (D0-A7), Du in 8:6, Dc in 2:0. Both
// operands are read in one locked sequence. If both equal their Dc, Du1 is
// stored to (Rn1) and then Du2 to (Rn2); otherwise both operands are loaded
// into Dc1 then Dc2 (low bits for .W) and nothing is stored. The flags are
// those of the first compare that fails, or of the second.
// Before the first real store, (Rn2) gets its own old value back, so a write
// fault on either address happens before anything changes (the loads already
// showed both readable).
entry void cas2(void) {
  u32 op = __opword();
  u32 code = (op >> 9) & 3;              // 2 = W, 3 = L
  if (code < 2) __gfault(4);             // no CAS2.B
  u32 x1 = __ext01() >> 16;
  u32 x2 = __ext01() & 0xffff;
  u32 a1 = __rdg(x1 >> 12);
  u32 a2 = __rdg(x2 >> 12);
  u32 u1 = __rdg((x1 >> 6) & 7);
  u32 u2 = __rdg((x2 >> 6) & 7);
  u32 dc1 = x1 & 7;
  u32 dc2 = x2 & 7;
  u32 c1 = __rdg(dc1);
  u32 c2 = __rdg(dc2);
  if (code == 3) {
    u32 v1 = __ldl_32_gd(a1);
    u32 v2 = __ld_32_gd(a2);
    if (v1 == c1 && v2 == c2) {
      __st_32_gd(a2, v2);
      __st_32_gd(a1, u1);
      __stu_32_gd(a2, u2);
      __cmp_32(v2, c2);
      done(__next_pc());
    }
    __unlock();
    if (v1 != c1) __cmp_32(v1, c1);
    else __cmp_32(v2, c2);
    __wrg(dc1, v1);
    __wrg(dc2, v2);
  } else {
    u32 v1 = __ldl_16_gd(a1);
    u32 v2 = __ld_16u_gd(a2);
    if (v1 == (c1 & 0xffff) && v2 == (c2 & 0xffff)) {
      __st_16_gd(a2, v2);
      __st_16_gd(a1, u1);
      __stu_16_gd(a2, u2);
      __cmp_16(v2, c2);
      done(__next_pc());
    }
    __unlock();
    if (v1 != (c1 & 0xffff)) __cmp_16(v1, c1);
    else __cmp_16(v2, c2);
    __wrg(dc1, __mrg16(c1, v1));
    __wrg(dc2, __mrg16(__rdg(dc2), v2)); // Dc2 again: it may be Dc1
  }
  done(__next_pc());
}

// CINVL/CINVP/CINVA and CPUSHL/CPUSHP/CPUSHA (privileged). Opword bits 7:6
// cache (1 data, 2 instruction, 3 both), bit 5 push, bits 4:3 scope (1 line,
// 2 page, 3 all), bits 2:0 An. cpush / cinv take the cache and scope in their
// immediate (bits 1:0 cache, bits 3:2 scope - 1), so each form has a case.
entry void cache(void) {
  privileged();
  u32 op = __opword();
  if (!(op & 0x18)) __gfault(11);        // no scope: line F
  u32 a = __rdg(A0 + (op & 7));
  switch ((op >> 3) & 31) {
    case 9: __cinv(a, 1); break;
    case 10: __cinv(a, 5); break;
    case 11: __cinv(a, 9); break;
    case 13: __cpush(a, 1); break;
    case 14: __cpush(a, 5); break;
    case 15: __cpush(a, 9); break;
    case 17: __cinv(a, 2); break;
    case 18: __cinv(a, 6); break;
    case 19: __cinv(a, 10); break;
    case 21: __cpush(a, 2); break;
    case 22: __cpush(a, 6); break;
    case 23: __cpush(a, 10); break;
    case 25: __cinv(a, 3); break;
    case 26: __cinv(a, 7); break;
    case 27: __cinv(a, 11); break;
    case 29: __cpush(a, 3); break;
    case 30: __cpush(a, 7); break;
    case 31: __cpush(a, 11); break;
    default: break;                      // no cache: nothing to do
  }
  done(__next_pc());
}

// PFLUSHN (An), PFLUSH (An), PFLUSHAN, PFLUSHA (privileged; DFC selects user
// or supervisor entries for the page forms)
entry void pflush(void) {
  privileged();
  u32 op = __opword();
  u32 a = __rdg(A0 + (op & 7));
  switch ((op >> 3) & 3) {
    case 0: __tlbflush(a, 3); break;     // page, non-global entries only
    case 1: __tlbflush(a, 1); break;     // page
    case 2: __tlbflush(a, 2); break;     // all non-global entries
    default: __tlbflush(a, 0); break;    // all
  }
  done(__next_pc());
}

// PTESTW (An) / PTESTR (An) (privileged): MMUSR = probe through DFC (.ga)
entry void ptest_insn(void) {
  privileged();
  u32 op = __opword();
  u32 a = __rdg(A0 + (op & 7));
  u32 sr;
  if (op & 0x20) sr = __probe_r_ga(a);
  else sr = __probe_w_ga(a);
  __csrw(CSR_MMUSR, sr);
  done(__next_pc());
}
