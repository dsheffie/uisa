// The 68k FPU on the FP ops (spec FP section): FPU-gen (F200-F23F), FScc /
// FDBcc / FTRAPcc (F240-F27F), FBcc (F280-F2FF), FSAVE (F300-F33F) and
// FRESTORE (F340-F37F).
//
// Compiled by ucc (compiler/). The registers hold 80 bits and the FP ops do
// the arithmetic, with the 68040's rounding, NaN rules, condition codes and
// exception bits (model/fx80.hh, model/uisa_machine.cc fpop): this file moves
// the operands. Denormalized and unnormalized operands are computed (a 68040
// gives them to its software). Enabled exception traps are not taken.
//
// An access fault must leave the 68k state as it was, so every access comes
// before the first op that writes FP0-FP7 or the FPSR.
//
// The transcendentals, FMOD / FREM and packed decimal trap to the system's
// software, as on a 68040 (vectors 11 and 55), which finds the operands in
// FSAVE's frame and resumes a packed decimal operation with FRESTORE.
//
// f8: the source operand; f9: the destination operand; f10: the result;
// f12-f15: what FSAVE reports (their significands: eight longwords).

// CSR_FPUSED beside its bit 0, the FPU used: what the next FSAVE reports
const u32 FPP_UNIMP = 2;     // an unimplemented operation: a 52-byte frame
const u32 FPP_BUSY = 4;      // an unsupported data type: a 100-byte frame
const u32 FPP_PACKED = 8;    // the source operand is packed decimal

const u32 FPSR_BSUN = 0x8000;

// ---------------------------------------------------------------------------
// FP registers (the register number at run time: one case per register)

inline void fr_get8(u32 n) {
  switch (n & 7) {
    case 0: __fmov_x(8, 0); break;
    case 1: __fmov_x(8, 1); break;
    case 2: __fmov_x(8, 2); break;
    case 3: __fmov_x(8, 3); break;
    case 4: __fmov_x(8, 4); break;
    case 5: __fmov_x(8, 5); break;
    case 6: __fmov_x(8, 6); break;
    default: __fmov_x(8, 7); break;
  }
}
inline void fr_get9(u32 n) {
  switch (n & 7) {
    case 0: __fmov_x(9, 0); break;
    case 1: __fmov_x(9, 1); break;
    case 2: __fmov_x(9, 2); break;
    case 3: __fmov_x(9, 3); break;
    case 4: __fmov_x(9, 4); break;
    case 5: __fmov_x(9, 5); break;
    case 6: __fmov_x(9, 6); break;
    default: __fmov_x(9, 7); break;
  }
}
inline void fr_put10(u32 n) {
  switch (n & 7) {
    case 0: __fmov_x(0, 10); break;
    case 1: __fmov_x(1, 10); break;
    case 2: __fmov_x(2, 10); break;
    case 3: __fmov_x(3, 10); break;
    case 4: __fmov_x(4, 10); break;
    case 5: __fmov_x(5, 10); break;
    case 6: __fmov_x(6, 10); break;
    default: __fmov_x(7, 10); break;
  }
}
// FMOVEM's loads: into f8-f15 first, then into FP0-FP7
inline void ft_put(u32 n, u32 w0, u32 w1, u32 w2) {
  switch (n & 7) {
    case 0: __fsethi(8, w0, w1); __fsetlo(8, w2); break;
    case 1: __fsethi(9, w0, w1); __fsetlo(9, w2); break;
    case 2: __fsethi(10, w0, w1); __fsetlo(10, w2); break;
    case 3: __fsethi(11, w0, w1); __fsetlo(11, w2); break;
    case 4: __fsethi(12, w0, w1); __fsetlo(12, w2); break;
    case 5: __fsethi(13, w0, w1); __fsetlo(13, w2); break;
    case 6: __fsethi(14, w0, w1); __fsetlo(14, w2); break;
    default: __fsethi(15, w0, w1); __fsetlo(15, w2); break;
  }
}
inline void ft_commit(u32 n) {
  switch (n & 7) {
    case 0: __fmov_x(0, 8); break;
    case 1: __fmov_x(1, 9); break;
    case 2: __fmov_x(2, 10); break;
    case 3: __fmov_x(3, 11); break;
    case 4: __fmov_x(4, 12); break;
    case 5: __fmov_x(5, 13); break;
    case 6: __fmov_x(6, 14); break;
    default: __fmov_x(7, 15); break;
  }
}

// ---------------------------------------------------------------------------
// FPSR

// FSAVE: a null frame until the FPU is used (q800sim fpu_null), then an idle one
inline void mark_used() {
  if (__csrr(CSR_FPUSED) != 1) __csrw(CSR_FPUSED, 1);
}

// q800sim fcond: the FPSR's condition codes against an FPcc predicate.
// The signalling predicates (bit 4) set BSUN and its accrued IOP on a NaN.
inline u32 fcond(u32 fpsr, u32 cc) {
  u32 n = (fpsr >> 27) & 1;
  u32 z = (fpsr >> 26) & 1;
  u32 nan = (fpsr >> 24) & 1;
  u32 t = 0;
  switch (cc & 15) {
    case 0: t = 0; break;
    case 1: t = z; break;
    case 2: t = !(nan || z || n); break;
    case 3: t = z || !(nan || n); break;
    case 4: t = n && !(nan || z); break;
    case 5: t = z || (n && !nan); break;
    case 6: t = !(nan || z); break;
    case 7: t = !nan; break;
    case 8: t = nan; break;
    case 9: t = nan || z; break;
    case 10: t = nan || !(n || z); break;
    case 11: t = nan || z || !n; break;
    case 12: t = nan || (n && !z); break;
    case 13: t = nan || z || n; break;
    case 14: t = !z; break;
    default: t = 1; break;
  }
  return t;
}
inline void fcond_bsun(u32 fpsr, u32 cc) {
  if ((cc & 0x10) && (fpsr & 0x01000000)) __csrw(CSR_FPSR, fpsr | FPSR_BSUN | 0x80);
}

// ---------------------------------------------------------------------------
// Effective addresses

// the extension word at byte offset off of the instruction
inline u32 extw(u32 e01, u32 e23, u32 off) {
  if (off == 2) return e01 >> 16;
  if (off == 4) return e01 & 0xffff;
  if (off == 6) return e23 >> 16;
  if (off == 8) return e23 & 0xffff;
  return __ld_16u_gp(__rdg(GPC) + off);
}

// brief-format index (Xn.W/L * scale + d8) from the extension word at off
inline u32 briefIndex(u32 e01, u32 e23, u32 off) {
  u32 ext = extw(e01, e23, off);
  u32 x = __rdg(ext >> 12);
  if (!(ext & 0x800)) x = (s16)x;
  return (x << ((ext >> 9) & 3)) + (s8)ext;
}

// The address of a memory operand of size bytes (q800sim decode_ea), its
// extension words at off; len grows by them. (An)+ / -(An): newA is An's new
// value and wb is set (by size, an A7 byte by 2). #imm: imm is set and the
// address is the immediate's (data at pc + off; a byte is a word's low byte).
// Dn / An (mode 0 / 1) are the caller's.
struct ea_t {
  u32 a;
  u32 len;
  u32 newA;
  u32 wb;
  u32 imm;
};
struct ea_res {
  u32 addr;
  u32 next_pc;
};
// ea.s (bitfield.c): here for the full-format index words
extern ea_res ea_addr(u32 ea, u32 size, u32 ext_off)
    asm("x20 x21 x22 -> x23 x4; reads x2 x3 x4; clobbers x16-x19 x24-x26; depth 3");
// the same routine, for its address only
extern u32 ea_only(u32 ea, u32 size, u32 ext_off)
    asm("x20 x21 x22 -> x23; reads x2 x3; clobbers x4 x16-x19 x24-x26; depth 3");

inline ea_t ea_calc(u32 mode, u32 reg, u32 size, u32 off, u32 e01, u32 e23, u32 pc) {
  ea_t e;
  e.len = off;
  e.newA = 0;
  e.wb = 0;
  e.imm = 0;
  u32 step = size;
  if (reg == 7 && size == 1) step = 2;
  if ((mode == 6 || (mode == 7 && reg == 3)) && (extw(e01, e23, off) & 0x100)) {
    e.a = ea_only((mode << 3) | reg, size, off);
    // the length, not from ea_addr's x4: the entry's x4 has no index word for FScc.  Base and
    // outer displacement: 2 a word, 3 a long
    u32 x = extw(e01, e23, off);
    e.len = off + 2;
    if (x & 0x20) e.len += (x >> 3) & 2 ? 4 : 2;
    if (x & 2) e.len += x & 1 ? 4 : 2;
    return e;
  }
  u32 an = __rdg(A0 + reg);
  switch (mode) {
    case 2: e.a = an; break;
    case 3: e.a = an; e.newA = an + step; e.wb = 1; break;
    case 4: e.a = an - step; e.newA = e.a; e.wb = 1; break;
    case 5: e.a = an + (s16)extw(e01, e23, off); e.len = off + 2; break;
    case 6: e.a = an + briefIndex(e01, e23, off); e.len = off + 2; break;
    default:
      switch (reg) {
        case 0: e.a = (s16)extw(e01, e23, off); e.len = off + 2; break;
        case 1: e.a = (extw(e01, e23, off) << 16) | extw(e01, e23, off + 2); e.len = off + 4; break;
        case 2: e.a = pc + off + (s16)extw(e01, e23, off); e.len = off + 2; break;
        case 3: e.a = pc + off + briefIndex(e01, e23, off); e.len = off + 2; break;
        case 4: {
          e.a = pc + off;
          e.imm = 1;
          u32 n = size;
          if (size == 1) {
            n = 2;
            e.a = e.a + 1;
          }
          e.len = off + n;
          break;
        }
        default: __gfault(11);
      }
  }
  return e;
}

// an immediate's longword at a, as q800sim fetches the instruction stream:
// two words (fetch16), so a fetch fault reports SIZE word and the first
// word that faults (W6: an immediate on the next page)
inline u32 imm32(u32 a) {
  u32 hi = __ld_16u_gp(a);
  return (hi << 16) | __ld_16u_gp(a + 2);
}

// guest loads of an operand (program space for an immediate)
inline u32 ld32(ea_t e, u32 k) {
  if (e.imm) return imm32(e.a + k);
  return __ld_32_gd(e.a + k);
}

// ---------------------------------------------------------------------------
// FMOVE / FMOVEM of the control registers (opclass 100 / 101)

inline void ctl_write(u32 w, u32 v) {
  if (w == 4) __csrw(CSR_FPCR, v & 0xfff0);
  else if (w == 2) __csrw(CSR_FPSR, v & 0x0ffffff8);
  else __csrw(CSR_FPIAR, v);
}
inline u32 ctl_read(u32 w) {
  if (w == 4) return __csrr(CSR_FPCR);
  if (w == 2) return __csrr(CSR_FPSR);
  return __csrr(CSR_FPIAR);
}

inline void fmovem_ctl(u32 op, u32 cmd, u32 e01, u32 e23, u32 pc) {
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 list = (cmd >> 10) & 7;
  u32 to_mem = cmd & 0x2000;
  u32 n = __cpop(list);
  if (n == 0) __gfault(11);
  if (mode == 0 || mode == 1) {
    if (n != 1 || (mode == 1 && list != 1)) __gfault(11);
    if (to_mem) {
      u32 v = ctl_read(list);
      mark_used();
      if (mode == 0) __wrg(reg, v);
      else __wrg(A0 + reg, v);
    } else {
      u32 v;
      if (mode == 0) v = __rdg(reg);
      else v = __rdg(A0 + reg);
      mark_used();
      ctl_write(list, v);
    }
    __wrg(GPC, pc + 4);
    __gexit();
  }
  if (mode == 7 && reg == 4) {
    if (to_mem) __gfault(11);
    // the immediates follow the command word, FPCR first
    u32 a = pc + 4;
    u32 v4 = 0;
    u32 v2 = 0;
    u32 v1 = 0;
    if (list & 4) { v4 = imm32(a); a = a + 4; }
    if (list & 2) { v2 = imm32(a); a = a + 4; }
    if (list & 1) { v1 = imm32(a); a = a + 4; }
    mark_used();
    if (list & 4) ctl_write(4, v4);
    if (list & 2) ctl_write(2, v2);
    if (list & 1) ctl_write(1, v1);
    __wrg(GPC, a);
    __gexit();
  }
  u32 a;
  u32 len = 4;
  u32 an = __rdg(A0 + reg);
  if (mode == 4) a = an - 4 * n;
  else if (mode == 3) a = an;
  else {
    ea_t e = ea_calc(mode, reg, 4, 4, e01, e23, pc);
    a = e.a;
    len = e.len;
  }
  if (to_mem) {
    u32 b = a;
    if (list & 4) { __st_32_gd(b, __csrr(CSR_FPCR)); b = b + 4; }
    if (list & 2) { __st_32_gd(b, __csrr(CSR_FPSR)); b = b + 4; }
    if (list & 1) { __st_32_gd(b, __csrr(CSR_FPIAR)); b = b + 4; }
    mark_used();
  } else {
    u32 b = a;
    u32 v4 = 0;
    u32 v2 = 0;
    u32 v1 = 0;
    if (list & 4) { v4 = __ld_32_gd(b); b = b + 4; }
    if (list & 2) { v2 = __ld_32_gd(b); b = b + 4; }
    if (list & 1) { v1 = __ld_32_gd(b); b = b + 4; }
    mark_used();
    if (list & 4) ctl_write(4, v4);
    if (list & 2) ctl_write(2, v2);
    if (list & 1) ctl_write(1, v1);
  }
  if (mode == 4) __wrg(A0 + reg, a);
  if (mode == 3) __wrg(A0 + reg, an + 4 * n);
  __wrg(GPC, pc + len);
  __gexit();
}

// ---------------------------------------------------------------------------
// FMOVEM of the data registers (opclass 110 / 111): the bits as they
// are, the FPSR untouched

inline void fmovem_data(u32 op, u32 cmd, u32 e01, u32 e23, u32 pc) {
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 to_mem = cmd & 0x2000;
  u32 list = cmd & 0xff;
  if (cmd & 0x0800) list = __rdg((cmd >> 4) & 7) & 0xff;   // dynamic list in Dn
  if (mode == 0 || mode == 1 || (mode == 7 && reg == 4)) __gfault(11);
  u32 n = __cpop(list);
  u32 a;
  u32 len = 4;
  u32 an = __rdg(A0 + reg);
  if (mode == 4) {
    if (!to_mem) __gfault(11);
    a = an - 12 * n;
    // predecrement lists have FP7 in bit 7 ... FP0 in bit 0: reverse
    u32 rl = 0;
    for (u32 i = 0; i < 8; i++)
      if (list & (1u << i)) rl = rl | (0x80u >> i);
    list = rl;
  } else if (mode == 3) {
    a = an;
  } else {
    ea_t e = ea_calc(mode, reg, 4, 4, e01, e23, pc);
    a = e.a;
    len = e.len;
  }
  if (to_mem) {
    u32 b = a;
    for (u32 r = 0; r < 8; r++) {
      if (!(list & (0x80u >> r))) continue;
      fr_get8(r);
      __st_32_gd(b, __fgetex(8));
      __st_32_gd(b + 4, __fgethi(8));
      __st_32_gd(b + 8, __fgetlo(8));
      b = b + 12;
    }
    mark_used();
  } else {
    // load every register into a temporary first: an access fault leaves no
    // register written
    u32 b = a;
    for (u32 r = 0; r < 8; r++) {
      if (!(list & (0x80u >> r))) continue;
      u32 w0 = __ld_32_gd(b);
      u32 w1 = __ld_32_gd(b + 4);
      ft_put(r, w0, w1, __ld_32_gd(b + 8));
      b = b + 12;
    }
    mark_used();
    for (u32 r = 0; r < 8; r++)
      if (list & (0x80u >> r)) ft_commit(r);
  }
  if (mode == 4) __wrg(A0 + reg, a);
  if (mode == 3) __wrg(A0 + reg, an + 12 * n);
  __wrg(GPC, pc + len);
  __gexit();
}

// ---------------------------------------------------------------------------
// FMOVE FPn,<ea> (opclass 011): q800sim store_dst

const u32 FMT_L = 0;
const u32 FMT_S = 1;
const u32 FMT_X = 2;
const u32 FMT_P = 3;
const u32 FMT_W = 4;
const u32 FMT_D = 5;
const u32 FMT_B = 6;

inline u32 fmt_size(u32 fmt) {
  switch (fmt) {
    case FMT_L: case FMT_S: return 4;
    case FMT_W: return 2;
    case FMT_B: return 1;
    case FMT_D: return 8;
    default: return 12;
  }
  return 12;
}

inline void fmove_out(u32 op, u32 cmd, u32 e01, u32 e23, u32 pc) {
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 fmt = (cmd >> 10) & 7;
  if (mode == 1 || (mode == 7 && reg >= 2)) __gfault(11);
  if (mode == 0 && (fmt == FMT_X || fmt == FMT_D)) __gfault(11);
  u32 size = fmt_size(fmt);
  fr_get8((cmd >> 7) & 7);
  // the value (its exceptions in fflags, posted once it is stored)
  switch (fmt) {
    case FMT_L: __fcvt_l_x(10, 8); break;
    case FMT_W: __fcvt_w_x(10, 8); break;
    case FMT_B: __fcvt_b_x(10, 8); break;
    case FMT_S: __fcvt_s_x(10, 8); break;
    case FMT_D: __fcvt_d_x(10, 8); break;
    default: __fcvt_x_x(10, 8); break;
  }
  u32 w = __fgethi(10);
  ea_t e;
  e.a = 0;
  e.len = 4;
  e.newA = 0;
  e.wb = 0;
  e.imm = 0;
  if (mode != 0) {
    e = ea_calc(mode, reg, size, 4, e01, e23, pc);
    if (size >= 8) {
      u32 a = e.a;
      if (size == 12) {
        __st_32_gd(a, __fgetex(10));
        a = a + 4;
      }
      __st_32_gd(a, w);
      __st_32_gd(a + 4, __fgetlo(10));
    } else if (size == 4) {
      __st_32_gd(e.a, w);
    } else if (size == 2) {
      __st_16_gd(e.a, w);
    } else {
      __st_8_gd(e.a, w);
    }
  }
  // commit
  __fexc();
  if (mode == 0) {
    u32 d = __rdg(reg);
    if (size == 4) d = w;
    else if (size == 2) d = (d & 0xffff0000u) | (w & 0xffff);
    else d = (d & 0xffffff00u) | (w & 0xff);
    __wrg(reg, d);
  }
  if (e.wb) __wrg(A0 + reg, e.newA);
  __wrg(GPC, pc + e.len);
  __gexit();
}

// ---------------------------------------------------------------------------
// FPU-gen: the general instructions

// the opmodes this routine computes (after the FS* / FD* forms' mapping):
// FMOVE FINT FINTRZ FSQRT FABS FNEG FGETEXP FGETMAN, FDIV FADD FMUL FSGLDIV
// FSCALE FSGLMUL FSUB FCMP FTST
inline u32 implemented(u32 o) {
  u32 m = 0xc500001bu;
  if (o & 0x20) m = 0x050001ddu;
  return (m >> (o & 31)) & 1;
}
// the ones a 68040 leaves to software: the transcendentals, FMOD, FREM and
// FSINCOS
inline u32 unimplemented(u32 o) {
  u32 m = 0x3277f744u;
  if (o & 0x20) m = 0x00ff0022u;
  return (m >> (o & 31)) & 1;
}

entry void fpd_gen(void) {
  u32 op = __opword();
  u32 e01 = __ext01();
  u32 e23 = __ext23();
  u32 cmd = e01 >> 16;
  u32 pc = __rdg(GPC);
  u32 rframe = 0;              // FRESTORE of a frame to resume: its address
  u32 rnpc = 0;
  if (op & 0x100) {
    // FRESTORE (q800sim exec_frestore)
    u32 mode = (op >> 3) & 7;
    u32 reg = op & 7;
    u32 ctl = mode == 2 || mode == 5 || mode == 6 || (mode == 7 && reg <= 3);
    if (!(ctl || mode == 3)) __gfault(4);
    if (!(__rdg(GSR) & 0x2000)) __gfault(8);
    u32 a;
    rnpc = pc + 2;
    if (mode == 3) a = __rdg(A0 + reg);
    else {
      ea_res r = ea_addr(op & 63, 4, 2);
      a = r.addr;
      rnpc = r.next_pc;
    }
    u32 v = __ld_32_gd(a);
    u32 n = (v >> 16) & 0xff;
    if ((v >> 24) == 0) n = 0;
    else if ((v >> 24) != 0x41 || (n != 0 && n != 0x30 && n != 0x60)) __gfault(14);
    n = n + 4;
    if (n == 100 && __ld_8u_gd(a + 8) == 0xfe) {
      // software converted a packed source: compute, from the operand in the
      // frame (as an extended one in memory)
      rframe = a;
      cmd = __ld_16u_gd(a + 64);
      if ((cmd & 0x7f) == 5) cmd = cmd ^ 1;                // FSQRT (see below)
      cmd = (cmd & 0x3ff) | 0x4800;
    } else {
      if ((v >> 24) == 0) {
        // a null frame: the FPU's reset state (every register a NaN)
        __csrw(CSR_FPUSED, 0);
        __csrw(CSR_FPCR, 0);
        __csrw(CSR_FPSR, 0);
        __csrw(CSR_FPIAR, 0);
        __fsethi(10, 0x7fff0000, 0xffffffff);
        __fsetlo(10, 0xffffffff);
        __fmov_x(0, 10);
        __fmov_x(1, 10);
        __fmov_x(2, 10);
        __fmov_x(3, 10);
        __fmov_x(4, 10);
        __fmov_x(5, 10);
        __fmov_x(6, 10);
        __fmov_x(7, 10);
      } else if (n == 4) {
        __csrw(CSR_FPUSED, 1);
      } else {
        // what the frame reports, for the next FSAVE
        u32 end = a + n;
        u32 c = __ld_16u_gd(end - 36);
        u32 e1 = __ld_32_gd(end - 28);
        u32 d0 = __ld_32_gd(end - 24);
        u32 d1 = __ld_32_gd(end - 20);
        u32 d2 = __ld_32_gd(end - 16);
        u32 w0 = __ld_32_gd(end - 12);
        u32 w1 = __ld_32_gd(end - 8);
        u32 w2 = __ld_32_gd(end - 4);
        u32 used = 1 | FPP_UNIMP;
        if (n == 100) used = 1 | FPP_BUSY;
        if ((e1 & 0x04000000) && (c >> 13) != 3) {
          used = used | FPP_PACKED;
          w0 = d2;
        }
        __fsethi(12, 0, w0);
        __fsetlo(12, w1);
        __fsethi(13, 0, w2);
        __fsetlo(13, c);
        __fsethi(14, 0, d0);
        __fsethi(15, 0, d1);
        __fsetlo(15, d2);
        __csrw(CSR_FPUSED, used);
      }
      if (mode == 3) __wrg(A0 + reg, a + n);
      __wrg(GPC, rnpc);
      __gexit();
    }
  }
  u32 cls = cmd >> 13;
  if (cls == 4 || cls == 5) fmovem_ctl(op, cmd, e01, e23, pc);
  if (cls == 6 || cls == 7) fmovem_data(op, cmd, e01, e23, pc);
  u32 fmt = (cmd >> 10) & 7;
  if (cls == 3 && (fmt & 3) != 3) fmove_out(op, cmd, e01, e23, pc);
  if (cls == 1) __gfault(11);
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 dn = (cmd >> 7) & 7;

  if (cls == 2 && fmt == 7) {
    __fsethi(10, 0, 0);
    __fsetlo(10, cmd);
    __fmovecr(10, 10);
    fr_put10(dn);
    __wrg(GPC, pc + 4);
    __gexit();
  }

  u32 o = cmd & 0x7f;
  if (o & 0x40) {
    if (o == 0x41 || o == 0x45) o = 0x04;   // FSSQRT / FDSQRT
    else {
      o = o & 0x3b;
      if (o == 3 || o >= 0x38) o = 5;       // (undefined: FINTRZ, FCMP and FTST have no such form)
    }
  }
  u32 out = cls == 3;          // FMOVE.P FPn,<ea>
  u32 packed = out || (cls == 2 && fmt == FMT_P);
  if (!out && !implemented(o) && ((cmd & 0x40) || !unimplemented(o))) __gfault(11);

  // the source operand, to f8 (a packed one to f12 and f13)
  ea_t e;
  e.a = 0;
  e.len = 4;
  e.newA = 0;
  e.wb = 0;
  e.imm = 0;
  if (cls == 0) {
    fr_get8(fmt);
  } else {
    u32 w0;                    // the operand's first longword (or its integer)
    u32 w1 = 0;
    if (mode == 0 && !rframe) {
      w0 = __rdg(reg);
      if (fmt == FMT_W) w0 = (s16)w0;
      if (fmt == FMT_B) w0 = (s8)w0;
      if (out || fmt == FMT_X || fmt == FMT_P || fmt == FMT_D) __gfault(11);
    } else {
      if (mode == 1 || (out && mode == 7 && reg >= 2)) __gfault(11);
      if (rframe) {
        e.a = rframe + 88;
        e.len = rnpc - pc;
        e.newA = rframe + 100;
        if (mode == 3) e.wb = 1;
      } else {
        e = ea_calc(mode, reg, fmt_size(fmt), 4, e01, e23, pc);
      }
      if (out) {
        w0 = 0;
      } else if (fmt == FMT_W) {
        if (e.imm) w0 = __ld_16u_gp(e.a);
        else w0 = __ld_16u_gd(e.a);
        w0 = (s16)w0;
      } else if (fmt == FMT_B) {
        if (e.imm) w0 = __ld_16u_gp(e.a - 1);   // (the word, as fetched)
        else w0 = __ld_8u_gd(e.a);
        w0 = (s8)w0;
      } else {
        w0 = ld32(e, 0);
        if (fmt == FMT_X || fmt == FMT_D || fmt == FMT_P) w1 = ld32(e, 4);
        if (fmt == FMT_X || fmt == FMT_P) {
          u32 w2 = ld32(e, 8);
          if (fmt == FMT_X) {
            __fsethi(8, w0, w1);
            __fsetlo(8, w2);
          } else {
            __fsethi(12, 0, w0);
            __fsetlo(12, w1);
            __fsethi(13, 0, w2);
          }
        }
      }
    }
    if (fmt == FMT_S) __fcvt_x_s(8, w0);
    else if (fmt == FMT_D) __fcvt_x_d(8, w0, w1);
    else if (fmt != FMT_X && fmt != FMT_P) __fcvt_x_l(8, w0);
  }
  fr_get9(dn);

  u32 unimp = !out && !implemented(o);
  if (unimp || packed) {
    // an unimplemented operation (vector 11, format 2) or packed decimal
    // (vector 55: format 0 for a source, 3 for a destination), past the
    // instruction, the operands kept for FSAVE in f12-f15. A 68040 holds a
    // packed source's trap until the next FP instruction; here it is taken at
    // once, with the same stacked PC when that instruction comes next
    if (out) __fmov_x(8, 9);
    if (out || !packed) {
      __fsethi(12, 0, __fgetex(8));
      __fsetlo(12, __fgethi(8));
      __fsethi(13, 0, __fgetlo(8));
    }
    u32 used = 1 | FPP_UNIMP;
    if (!unimp) {
      used = 1 | FPP_BUSY;
      if (!out && o == 4) cmd = cmd | 1;                   // FSQRT: Motorola's package looks at bit 0
    }
    if (packed && !out) used = used | FPP_PACKED;
    __fsetlo(13, cmd);
    if (cls == 0 || mode == 0 || e.imm) e.a = 0;
    __fsethi(14, 0, __fgetex(9));
    __fsetlo(14, e.a);
    __fmov_x(15, 9);
    __csrw(CSR_FPUSED, used);
    __csrw(CSR_FPIAR, pc);
    if (e.wb) __wrg(A0 + reg, e.newA);
    __wrg(GPC, pc + e.len);
    if (unimp) __gfault(139);                              // 128 + 11, 128 + 55: exception.s exc_fp
    if (out) __gfault(183);
    __gfault(55);
  }

  // the operation: the FPSR, FPIAR and fpused are the op's. The FS* / FD* forms (bit 6 of cmd;
  // bit 2: double) round to their precision, the others to the FPCR's
  u32 k = o;
  u32 iar = 0;
  if (rframe) iar = __csrr(CSR_FPIAR);                    // FRESTORE leaves it
  if (cmd & 0x40) {
    k = o | 0x80;
    if (cmd & 4) k = o | 0xc0;
  }
  switch (k) {
    case 0x00: __fround_r(10, 8); break;
    case 0x80: __fround_s(10, 8); break;
    case 0xc0: __fround_d(10, 8); break;
    case 0x04: __fsqrt_r(10, 8); break;
    case 0x84: __fsqrt_s(10, 8); break;
    case 0xc4: __fsqrt_d(10, 8); break;
    case 0x18: __fabs_r(10, 8); break;
    case 0x98: __fabs_s(10, 8); break;
    case 0xd8: __fabs_d(10, 8); break;
    case 0x1a: __fneg_r(10, 8); break;
    case 0x9a: __fneg_s(10, 8); break;
    case 0xda: __fneg_d(10, 8); break;
    case 0x20: __fdiv_r(10, 9, 8); break;
    case 0xa0: __fdiv_s(10, 9, 8); break;
    case 0xe0: __fdiv_d(10, 9, 8); break;
    case 0x22: __fadd_r(10, 9, 8); break;
    case 0xa2: __fadd_s(10, 9, 8); break;
    case 0xe2: __fadd_d(10, 9, 8); break;
    case 0x23: __fmul_r(10, 9, 8); break;
    case 0xa3: __fmul_s(10, 9, 8); break;
    case 0xe3: __fmul_d(10, 9, 8); break;
    case 0x28: __fsub_r(10, 9, 8); break;
    case 0xa8: __fsub_s(10, 9, 8); break;
    case 0xe8: __fsub_d(10, 9, 8); break;
    case 0x01: __fint(10, 8); break;
    case 0x03: __fintrz(10, 8); break;
    case 0x1e: __fgetexp(10, 8); break;
    case 0x1f: __fgetman(10, 8); break;
    case 0x24: __fsgldiv(10, 9, 8); break;
    case 0x26: __fscale(10, 9, 8); break;
    case 0x27: __fsglmul(10, 9, 8); break;
    case 0x38: __fcmp(9, 8); break;
    default: __ftst(8); break;                               // 0x3a
  }
  if (rframe) __csrw(CSR_FPIAR, iar);
  if (o != 0x38 && o != 0x3a) fr_put10(dn);
  if (e.wb) __wrg(A0 + reg, e.newA);
  __wrg(GPC, pc + e.len);
  __gexit();
}

// ---------------------------------------------------------------------------
// FScc / FDBcc / FTRAPcc

entry void fpd_cc(void) {
  u32 op = __opword();
  u32 e01 = __ext01();
  u32 e23 = __ext23();
  u32 pc = __rdg(GPC);
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 cc = (e01 >> 16) & 0x3f;
  u32 fpsr = __csrr(CSR_FPSR);
  u32 t = fcond(fpsr, cc);
  if (mode == 1) {                                  // FDBcc Dn,<disp16>
    u32 d16 = e01 & 0xffff;
    u32 npc = pc + 6;
    u32 dn = __rdg(reg);
    if (d16 & 1) {                                  // an odd target: as fpd_bcc's
      __wrg(GPC, pc + 4 + (s16)d16);
      __gexit();
    }
    mark_used();
    fcond_bsun(fpsr, cc);
    if (!t) {
      u32 cnt = (dn - 1) & 0xffff;
      __wrg(reg, (dn & 0xffff0000u) | cnt);
      if (cnt != 0xffff) npc = pc + 4 + (s16)d16;
    }
    __wrg(GPC, npc);
    __gexit();
  }
  if (mode == 7 && reg >= 2 && reg <= 4) {          // FTRAPcc [#imm]
    u32 len = 4;
    if (reg == 2) len = 6;
    if (reg == 3) len = 8;
    mark_used();
    fcond_bsun(fpsr, cc);
    __wrg(GPC, pc + len);
    if (t) __gfault(7);
    __gexit();
  }
  if (mode == 7 && reg >= 2) __gfault(11);
  u32 v = 0;                                        // FScc <ea>
  if (t) v = 0xff;
  if (mode == 0) {
    u32 d = __rdg(reg);
    mark_used();
    fcond_bsun(fpsr, cc);
    __wrg(reg, (d & 0xffffff00u) | v);
    __wrg(GPC, pc + 4);
    __gexit();
  }
  ea_t e = ea_calc(mode, reg, 1, 4, e01, e23, pc);
  __st_8_gd(e.a, v);
  mark_used();
  fcond_bsun(fpsr, cc);
  if (e.wb) __wrg(A0 + reg, e.newA);
  __wrg(GPC, pc + e.len);
  __gexit();
}

// ---------------------------------------------------------------------------
// FBcc (FNOP is FBF.W 0)

entry void fpd_bcc(void) {
  u32 op = __opword();
  u32 e01 = __ext01();
  u32 pc = __rdg(GPC);
  u32 cc = op & 0x3f;
  u32 d;
  u32 len;
  if (op & 0x40) {
    d = e01;
    len = 6;
  } else {
    d = (s16)(e01 >> 16);
    len = 4;
  }
  if (d & 1) {                                      // an odd target: address error, at the gexit
    __wrg(GPC, pc + 2 + d);
    __gexit();
  }
  u32 fpsr = __csrr(CSR_FPSR);
  u32 t = fcond(fpsr, cc);
  mark_used();
  fcond_bsun(fpsr, cc);
  if (t) __wrg(GPC, pc + 2 + d);
  else __wrg(GPC, pc + len);
  __gexit();
}

// ---------------------------------------------------------------------------
// FSAVE (q800sim exec_fsave): a null frame until the FPU is used, then an idle
// one; after an unimplemented operation or data type the 68040's frame for it
// (stash() below), whose fields are at offsets from its end. FRESTORE is in
// fpd_gen.

// an operand's tag, bits 31:29: 0 normal, 1 zero, 2 infinity, 3 NaN, 4
// denormalized or unnormalized
u32 ftag(u32 w0, u32 w1, u32 w2) {
  if ((w0 << 1) >= 0xfffe0000u) {
    if ((w1 << 1) | w2) return 3u << 29;
    return 2u << 29;
  }
  if ((w1 | w2) == 0) return 1u << 29;
  if (w1 >> 31) return 0;
  return 4u << 29;
}

entry void fpd_save(void) {
  u32 op = __opword();
  u32 pc = __rdg(GPC);
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 ctl = mode == 2 || mode == 5 || mode == 6 || (mode == 7 && reg <= 1);
  if (!(ctl || mode == 4)) __gfault(4);
  if (!(__rdg(GSR) & 0x2000)) __gfault(8);
  u32 used = __csrr(CSR_FPUSED);
  u32 n = 4;
  if (used & FPP_UNIMP) n = 52;
  if (used & FPP_BUSY) n = 100;
  u32 a;
  u32 npc = pc + 2;
  if (mode == 4) a = __rdg(A0 + reg) - n;
  else {
    ea_res e = ea_addr(op & 63, 4, 2);
    a = e.addr;
    npc = e.next_pc;
  }
  u32 v = 0;
  if (used) v = 0x41000000 | ((n - 4) << 16);
  __st_32_gd(a, v);
  if (n != 4) {
    u32 end = a + n;
    for (u32 b = a + 4; b != end; b = b + 4) __st_32_gd(b, 0);
    u32 cmd = __fgetlo(13);
    u32 out = (cmd >> 13) == 3;
    u32 w0 = __fgethi(12);
    u32 w1 = __fgetlo(12);
    u32 w2 = __fgethi(13);
    if (n == 100) __st_32_gd(end - 60, __csrr(CSR_FPIAR));                        // FPIARCU
    __st_32_gd(end - 48, ((cmd & 0x3c3) | ((cmd & 0x38) >> 1) | ((cmd & 4) << 3)) << 16);   // CMDREG3B
    __st_32_gd(end - 36, cmd << 16);                                               // CMDREG1B
    u32 e1 = 0;
    if (out) e1 = 0x04100000;
    if (used & FPP_PACKED) {
      e1 = 0x04000000;
      __st_32_gd(end - 40, 7u << 29);                                              // STAG
      __st_32_gd(end - 16, w0);                                                    // FPTEMP's last word
    } else {
      __st_32_gd(end - 40, ftag(w0, w1, w2));
      __st_32_gd(end - 12, w0);                                                    // ETEMP
    }
    __st_32_gd(end - 8, w1);
    __st_32_gd(end - 4, w2);
    __st_32_gd(end - 28, e1);                                                      // E1, T
    if (!out) {
      u32 d0 = __fgethi(14);
      u32 d1 = __fgethi(15);
      u32 d2 = __fgetlo(15);
      __st_32_gd(end - 32, ftag(d0, d1, d2));                                      // DTAG
      if (!(used & FPP_PACKED)) {
        __st_32_gd(end - 24, d0);                                                  // FPTEMP
        __st_32_gd(end - 20, d1);
        __st_32_gd(end - 16, d2);
      }
    }
    __csrw(CSR_FPUSED, 1);
  }
  if (mode == 4) __wrg(A0 + reg, a);
  __wrg(GPC, npc);
  __gexit();
}
