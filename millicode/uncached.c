// Uncached instructions (m68k docs/FE68K.md "Uncached instructions in
// millicode"). The front end enters these routines for a 68k instruction
// that reached uncached memory: after the core's B0 trap (GFAULT_FLOW, no
// access made) and, once its pc is learned, at decode. They replace B0's
// serialized re-run of the PLA flow.
//
// Each access is a one-uop word. A word is its own ICQ instruction, and a
// guest access that is the first uop of its instruction waits for the ROB
// head and never traps (B0's rule), so every access happens exactly once,
// in program order. A misaligned or page-crossing access takes the MA
// re-run of its own word (earlier words have retired: an earlier device
// read is not repeated). An access fault takes W5's assist, which re-runs
// the whole instruction, as q800sim does (its RTE re-executes the
// instruction and repeats an earlier device access). Faults before commits:
// the flags, the destination register and the (An)+ / -(An) updates are
// written after the last access.

// the brief-format extension bytes of EA field ea (size bytes for #imm)
inline u32 ext_len(u32 ea, u32 size) {
  if (ea < 0x28) return 0;               // Dn, An, (An), (An)+, -(An)
  if (ea == 0x39) return 4;              // abs.L
  if (ea == 0x3c && size == 4) return 4;
  return 2;
}

// The destination's address. ni is the An the source's (An)+ / -(An) updated
// to nv (0: none; no register is written before the last access): a
// destination that uses it as base or index sees the update.
ea_res unc_dest(u32 ea, u32 size, u32 off, u32 ni, u32 nv, u32 e01, u32 e23, u32 npc) {
  u32 base = A0 + (ea & 7);
  if (ni == 0 || ea >= 0x38 || (ea < 0x30 && base != ni)) return ea_addr(ea, size, off, e01, e23, npc);
  u32 step = nv - __rdg(ni);
  ea_res r;
  if (ea < 0x30) {
    r = ea_addr(ea, size, off, e01, e23, npc);
    r.addr += step;
    return r;
  }
  // An index that is the updated An adds its scaled step: to the base (brief
  // and pre-indexed: the index is added before any indirection) or to the
  // result (post-indexed, or no indirection).
  u32 a = __rdg(base);
  if (base == ni) a = nv;
  u32 x = get_ext(off, e01, e23);
  u32 after = 0;
  if ((x >> 12) == ni && !((x & 0x100) && (x & 0x40))) {
    u32 d = step;
    if (!(x & 0x800)) d = (s16)nv - (s16)(nv - step);
    d = d << ((x >> 9) & 3);
    if (!(x & 0x100)) a += d;
    else if ((x & 7) == 0 || (x & 4)) after = d;
    else {
      if (x & 0x80) __brk(7);            // [bd, Xi] with Xi the updated An, base suppressed: not handled
      a += d;
    }
  }
  r = ea_index(a, off, e01, e23, npc);
  r.addr += after;
  return r;
}

// MOVE.B / .W / .L <ea>,<ea> (not MOVEA: the front end sends only MOVEs with
// a data-alterable destination). NZ from the value, VC cleared, X unchanged.
entry void unc_move(void) {
  u32 op = __opword();
  u32 npc = __next_pc();
  u32 code = (op >> 12) & 3;             // 1 = B, 3 = W, 2 = L
  u32 size = 1;
  if (code == 3) size = 2;
  if (code == 2) size = 4;

  u32 ea = op & 0x3f;
  u32 v;
  u32 ni = 0;                            // the source's (An)+ / -(An) update: register, value
  u32 nv = 0;
  if (ea < 0x10) {
    v = __rdg(ea);                       // (0-7 Dn, 8-15 An)
  } else if (ea == 0x3c) {
    v = __ext01();
    if (size != 4) v = v >> 16;
  } else {
    ea_res s = ea_addr(ea, size, 2, __ext01(), __ext23(), npc);
    npc = s.next_pc;
    if (size == 1) v = __ld_8u_gd(s.addr);
    else if (size == 2) v = __ld_16u_gd(s.addr);
    else v = __ld_32_gd(s.addr);
    if ((ea >> 3) == 3) {
      ni = A0 + (ea & 7);
      nv = s.addr + an_step(ea, size);
    } else if ((ea >> 3) == 4) {
      ni = A0 + (ea & 7);
      nv = s.addr;
    }
  }

  // the destination: its extension words follow the source's
  u32 off = 2 + ext_len(ea, size) + (npc - __next_pc());
  u32 dn = (op >> 9) & 7;
  u32 dea = ((op >> 3) & 0x38) | dn;
  if (dea < 8) {
    u32 d = __rdg(dn);
    if (size == 1) d = __mov_8(d, v);
    else if (size == 2) d = __mov_16(d, v);
    else d = __mov_32(v);
    if (ni) __wrg(ni, nv);
    __wrg(dn, d);
    done(npc);
  }
  ea_res r = unc_dest(dea, size, off, ni, nv, __ext01(), __ext23(), npc);
  if (size == 1) {
    __st_8_gd(r.addr, v);
    __mov_8z(v);
  } else if (size == 2) {
    __st_16_gd(r.addr, v);
    __mov_16z(v);
  } else {
    __st_32_gd(r.addr, v);
    __mov_32(v);
  }
  if (ni) __wrg(ni, nv);
  commit_an(dea, size, r.addr);
  done(r.next_pc);
}
