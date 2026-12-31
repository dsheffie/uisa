// Effective addresses.
//
// The simple modes are expanded in each routine (ea_addr is inline); a
// full-format index word (68020+) and extension words past the entry
// registers are the two shared functions here. Their loads are the only
// guest accesses of address calculation, and the m68k core tells them from an
// operand's by their addresses: get_ext up to the routine dbcc, which
// therefore follows this file (m68k.c).

// the extension word at byte offset off (even, >= 2) of the instruction;
// offsets past 8 (a long instruction's full-format displacements) are loaded
u32 get_ext(u32 off, u32 e01, u32 e23) {
  if (off > 8) return __ld_16u_gp(__rdg(GPC) + off);
  switch ((off >> 1) & 3) {
    case 1: return e01 >> 16;
    case 2: return e01 & 0xffff;
    case 3: return e23 >> 16;
    default: return e23 & 0xffff;
  }
}

// the same where off is a constant
inline u32 extw(u32 e01, u32 e23, u32 off) {
  if (off == 2) return e01 >> 16;
  if (off == 4) return e01 & 0xffff;
  if (off == 6) return e23 >> 16;
  if (off == 8) return e23 & 0xffff;
  return get_ext(off, e01, e23);
}

// Xn.W or .L * scale, from an index word x of either format
inline u32 index_of(u32 x) {
  u32 v = __rdg(x >> 12);
  if (!(x & 0x800)) v = (s16)v;
  return v << ((x >> 9) & 3);
}

struct ea_res {
  u32 addr;
  u32 next_pc;
};

// a full-format displacement: 0 / 1 none, 2 a word, 3 a long; off moves past it
inline u32 full_disp(u32 kind, u32 &off, u32 e01, u32 e23) {
  if (!(kind & 2)) return 0;
  u32 d = get_ext(off, e01, e23);
  off += 2;
  if (!(kind & 1)) return (s16)d;
  d = (d << 16) | get_ext(off, e01, e23);
  off += 2;
  return d;
}

// The address for the full-format index word x at offset off, and npc moved
// past its displacements: base displacement, suppressible base and index,
// optional memory indirection (pre- or post-indexed) with an outer
// displacement.
ea_res ea_full(u32 x, u32 base, u32 off, u32 e01, u32 e23, u32 npc) {
  u32 iis = x & 7;
  if ((x & 8) || !(x & 0x30) || iis == 4 || ((x & 0x40) && iis > 3)) __brk(5);   // reserved
  u32 idx = 0;
  if (!(x & 0x40)) idx = index_of(x);
  u32 a = base;
  if (x & 0x80) a = 0;
  u32 o = off + 2;
  a += full_disp((x >> 4) & 3, o, e01, e23);
  if (!(iis & 4)) a += idx;
  if (iis) {
    a = __ld_32_gd(a);
    if (iis & 4) a += idx;
    a += full_disp(x & 3, o, e01, e23);
  }
  ea_res r;
  r.addr = a;
  r.next_pc = npc + (o - off - 2);
  return r;
}

// base + the index word at off
inline ea_res ea_index(u32 base, u32 off, u32 e01, u32 e23, u32 npc) {
  u32 x = extw(e01, e23, off);
  if (x & 0x100) return ea_full(x, base, off, e01, e23, npc);
  ea_res r;
  r.addr = base + index_of(x) + (s8)x;
  r.next_pc = npc;
  return r;
}

// the (An)+ / -(An) step: the operand size, but 2 for a byte through A7
inline u32 an_step(u32 ea, u32 size) {
  if (size == 1 && (ea & 7) == 7) return 2;
  return size;
}

// The address of the memory operand of size bytes in EA field ea (mode << 3 |
// reg), its extension words from offset off; next_pc is npc, moved past a
// full-format word's displacements. (An)+ / -(An): the caller calls commit_an
// after its accesses, so a fault leaves An as it was.
inline ea_res ea_addr(u32 ea, u32 size, u32 off, u32 e01, u32 e23, u32 npc) {
  ea_res r;
  r.next_pc = npc;
  switch ((ea >> 3) & 7) {
    case 2: case 3: r.addr = __rdg(A0 + (ea & 7)); break;
    case 4: r.addr = __rdg(A0 + (ea & 7)) - an_step(ea, size); break;
    case 5: r.addr = __rdg(A0 + (ea & 7)) + (s16)extw(e01, e23, off); break;
    case 6: r = ea_index(__rdg(A0 + (ea & 7)), off, e01, e23, npc); break;
    case 7:
      switch (ea & 7) {
        case 0: r.addr = (s16)extw(e01, e23, off); break;
        case 1: r.addr = (extw(e01, e23, off) << 16) | extw(e01, e23, off + 2); break;
        case 2: r.addr = __rdg(GPC) + off + (s16)extw(e01, e23, off); break;
        case 3: r = ea_index(__rdg(GPC) + off, off, e01, e23, npc); break;
        default: __brk(6);               // #imm: not a memory operand
      }
      break;
    default: __brk(4);                   // Dn / An: not a memory operand
  }
  return r;
}

// the (An)+ / -(An) update of an operand at addr
inline void commit_an(u32 ea, u32 size, u32 addr) {
  u32 m = ea >> 3;
  if (m == 3) __wrg(A0 + (ea & 7), addr + an_step(ea, size));
  if (m == 4) __wrg(A0 + (ea & 7), addr);
}

// The word operand of a MOVE to SR / CCR, DIVU.W, CHK.W (zero-extended): Dn,
// #imm or memory. npc is corrected as by ea_addr, and An updated.
inline u32 src_word(u32 op, u32 e01, u32 e23, u32 &npc) {
  u32 ea = op & 0x3f;
  if (ea < 8) return __rdg(ea) & 0xffff;
  if (ea == 0x3c) return e01 >> 16;
  ea_res r = ea_addr(ea, 2, 2, e01, e23, npc);
  npc = r.next_pc;
  u32 v = __ld_16u_gd(r.addr);
  commit_an(ea, 2, r.addr);
  return v;
}

// The long operand of MULx.L / DIVx.L, whose own extension word comes first:
// Dn, #imm or memory. The caller commits (addr) with commit_an.
inline u32 src_long(u32 ea, u32 e01, u32 e23, u32 &npc, u32 &addr) {
  addr = 0;
  if (ea < 8) return __rdg(ea);
  if (ea == 0x3c) return (e01 << 16) | (e23 >> 16);
  ea_res r = ea_addr(ea, 4, 4, e01, e23, npc);
  npc = r.next_pc;
  addr = r.addr;
  return __ld_32_gd(r.addr);
}
