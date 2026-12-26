// The 68k FPU on the FP ops (spec FP section): FPU-gen (F200-F23F), FScc /
// FDBcc / FTRAPcc (F240-F27F), FBcc (F280-F2FF), FSAVE (F300-F33F) and
// FRESTORE (F340-F37F).
//
// Compiled by ucc (compiler/). The semantics are q800sim's (fpu.cc: Berkeley
// SoftFloat-3 binary64 with the 68881's rules), not a 68881's: the FP
// registers hold IEEE doubles (f0-f7), every operation runs in double
// precision on the FP ops under the FPCR's rounding mode, and single
// precision (the FPCR's, or an FS* form) rounds the double result to single
// (double rounding). Extended values are converted at the memory boundary
// (fpd_num.h ext_to_d / d_to_ext). The 68881's rules (MC68881UM 4.5.4, 6.1):
//   - NaN operands are handled here, before any FP op runs: the result is
//     the NaN operand, quieted, sign and payload kept (the destination's
//     when both are NaNs); a signalling one sets SNAN (not OPERR); no
//     rounding precision is applied to it, no other flag is set;
//   - an invalid operation gives the default NaN, all ones (the FP ops'
//     default NaN), with OPERR;
//   - UNFL for every tiny result, exact or not (the FP ops' UF), AUNFL only
//     with INEX2;
//   - FINT / FINTRZ set INEX2; FSCALE chops its source (no flag), an
//     infinite source is OPERR; FGETEXP / FGETMAN of an infinity is OPERR;
//   - FSGLMUL / FSGLDIV truncate the operands to single and round the
//     result to single, the exponent range a double's (fpd_num.h);
//   - FCMP and FTST set no flag but SNAN, and FCMP never sets I;
//   - FMOVE to an integer of a NaN writes the top bits of its significand
//     (OPERR, or SNAN for a signalling one); FMOVE.S / .D / .X out of a
//     signalling NaN quiets it (SNAN).
//   - FTRAPcc, FScc etc. as q800sim; enabled exception traps are not taken.
// A register holds a NaN as it is (no canonical NaN).
//
// Every load of an extended value is rounded to a double, as q800sim's: FMOVE.X
// (and an X operand) to nearest (to_d before begin_op), FMOVEM.X with the
// FPCR's rounding mode (q800sim sets it around to_d there), neither touching
// the FPSR. Extended precision is double everywhere (user decision).
//
// The transcendentals, FMOD / FREM and packed decimal trap to the system's
// software, as on a 68040 (vectors 11 and 55), which finds the operands in
// FSAVE's frame and resumes a packed decimal operation with FRESTORE.

#include "fpd_num.h"

// CSR_FPUSED beside its bit 0, the FPU used: what the next FSAVE reports
const u32 FPP_UNIMP = 2;     // an unimplemented operation: a 52-byte frame
const u32 FPP_BUSY = 4;      // an unsupported data type: a 100-byte frame
const u32 FPP_PACKED = 8;    // the source operand is packed decimal

const u32 FPSR_BSUN = 0x8000;
const u32 FPSR_SNAN = 0x4000;
const u32 FPSR_OPERR = 0x2000;
const u32 FPSR_OVFL = 0x1000;
const u32 FPSR_UNFL = 0x0800;
const u32 FPSR_DZ = 0x0400;
const u32 FPSR_INEX2 = 0x0200;
const u32 FPSR_INEX1 = 0x0100;

// ---------------------------------------------------------------------------
// FP registers

// FPn as bits (the register number at run time: one case per register)
inline u64 fr_get(u32 n) {
  u32 hi;
  u32 lo;
  switch (n & 7) {
    case 0: hi = __fgethi(0); lo = __fgetlo(0); break;
    case 1: hi = __fgethi(1); lo = __fgetlo(1); break;
    case 2: hi = __fgethi(2); lo = __fgetlo(2); break;
    case 3: hi = __fgethi(3); lo = __fgetlo(3); break;
    case 4: hi = __fgethi(4); lo = __fgetlo(4); break;
    case 5: hi = __fgethi(5); lo = __fgetlo(5); break;
    case 6: hi = __fgethi(6); lo = __fgetlo(6); break;
    default: hi = __fgethi(7); lo = __fgetlo(7); break;
  }
  return ((u64)hi << 32) | lo;
}
inline void fr_put(u32 n, u64 v) {
  u32 hi = (u32)(v >> 32);
  u32 lo = (u32)v;
  switch (n & 7) {
    case 0: __fsethi(0, hi); __fsetlo(0, lo); break;
    case 1: __fsethi(1, hi); __fsetlo(1, lo); break;
    case 2: __fsethi(2, hi); __fsetlo(2, lo); break;
    case 3: __fsethi(3, hi); __fsetlo(3, lo); break;
    case 4: __fsethi(4, hi); __fsetlo(4, lo); break;
    case 5: __fsethi(5, hi); __fsetlo(5, lo); break;
    case 6: __fsethi(6, hi); __fsetlo(6, lo); break;
    default: __fsethi(7, hi); __fsetlo(7, lo); break;
  }
}
// FMOVEM.X's staging temporaries f8-f15 (temp n is f8 + n)
inline void ft_put(u32 n, u64 v) {
  u32 hi = (u32)(v >> 32);
  u32 lo = (u32)v;
  switch (n & 7) {
    case 0: __fsethi(8, hi); __fsetlo(8, lo); break;
    case 1: __fsethi(9, hi); __fsetlo(9, lo); break;
    case 2: __fsethi(10, hi); __fsetlo(10, lo); break;
    case 3: __fsethi(11, hi); __fsetlo(11, lo); break;
    case 4: __fsethi(12, hi); __fsetlo(12, lo); break;
    case 5: __fsethi(13, hi); __fsetlo(13, lo); break;
    case 6: __fsethi(14, hi); __fsetlo(14, lo); break;
    default: __fsethi(15, hi); __fsetlo(15, lo); break;
  }
}
// FPn = temp n
inline void ft_commit(u32 n) {
  switch (n & 7) {
    case 0: __fmov_d(0, 8); break;
    case 1: __fmov_d(1, 9); break;
    case 2: __fmov_d(2, 10); break;
    case 3: __fmov_d(3, 11); break;
    case 4: __fmov_d(4, 12); break;
    case 5: __fmov_d(5, 13); break;
    case 6: __fmov_d(6, 14); break;
    default: __fmov_d(7, 15); break;
  }
}

inline void f8_put(u64 v) { __fsethi(8, (u32)(v >> 32)); __fsetlo(8, (u32)v); }
inline void f9_put(u64 v) { __fsethi(9, (u32)(v >> 32)); __fsetlo(9, (u32)v); }
inline u64 f10_get() { return ((u64)__fgethi(10) << 32) | __fgetlo(10); }
inline u64 f11_get() { return ((u64)__fgethi(11) << 32) | __fgetlo(11); }

// ---------------------------------------------------------------------------
// FPSR

// the exception byte from the FP ops' IEEE flags (q800sim end_op)
inline u32 exc_of(u32 fl) {
  u32 x = 0;
  if (fl & FL_NV) x = x | FPSR_OPERR;
  if (fl & FL_OF) x = x | FPSR_OVFL;
  if (fl & FL_UF) x = x | FPSR_UNFL;
  if (fl & FL_DZ) x = x | FPSR_DZ;
  if (fl & FL_NX) x = x | FPSR_INEX2;
  return x;
}
// the accrued byte from the exception byte (q800sim end_op)
inline u32 accrue(u32 fpsr) {
  if (fpsr & (FPSR_BSUN | FPSR_SNAN | FPSR_OPERR)) fpsr = fpsr | 0x80;
  if (fpsr & FPSR_OVFL) fpsr = fpsr | 0x40;
  if ((fpsr & FPSR_UNFL) && (fpsr & FPSR_INEX2)) fpsr = fpsr | 0x20;
  if (fpsr & FPSR_DZ) fpsr = fpsr | 0x10;
  if (fpsr & (FPSR_INEX1 | FPSR_INEX2 | FPSR_OVFL)) fpsr = fpsr | 0x08;
  return fpsr;
}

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

// one copy, called: the extended loads (FMOVE.X, FMOVEM.X, a resumed frame)
u64 ext_load(u32 se, u64 m, u32 mode) { return ext_to_d_rm(se, m, mode); }
// and the extended image of a double: its first longword and its significand
u32 ext_w0(u64 d) {
  u32 se;
  u64 m;
  d_to_ext(d, se, m);
  return se << 16;
}
u64 ext_m(u64 d) {
  u32 se;
  u64 m;
  d_to_ext(d, se, m);
  return m;
}

// ---------------------------------------------------------------------------
// FMOVECR's constants (q800sim rom_constant): the nearest doubles
inline u64 rom_constant(u32 off) {
  switch (off) {
    case 0x00: return 0x400921fb54442d18ull;   // pi
    case 0x0b: return 0x3fd34413509f79ffull;   // log10(2)
    case 0x0c: return 0x4005bf0a8b145769ull;   // e
    case 0x0d: return 0x3ff71547652b82feull;   // log2(e)
    case 0x0e: return 0x3fdbcb7b1526e50eull;   // log10(e)
    case 0x30: return 0x3fe62e42fefa39efull;   // ln(2)
    case 0x31: return 0x40026bb1bbb55516ull;   // ln(10)
    case 0x32: return 0x3ff0000000000000ull;   // 1e0
    case 0x33: return 0x4024000000000000ull;
    case 0x34: return 0x4059000000000000ull;
    case 0x35: return 0x40c3880000000000ull;
    case 0x36: return 0x4197d78400000000ull;
    case 0x37: return 0x4341c37937e08000ull;   // 1e16
    case 0x38: return 0x4693b8b5b5056e17ull;
    case 0x39: return 0x4d384f03e93ff9f5ull;
    case 0x3a: return 0x5a827748f9301d32ull;
    case 0x3b: return 0x75154fdd7f73bf3cull;   // 1e256
    case 0x3c: case 0x3d: case 0x3e: case 0x3f: return D_INF;   // 1e512.. overflow a double
  }
  return 0;
}

// q800sim round_prec: single precision (1) rounds r to single and back (the
// conversion's flags count); a NaN is left as it is. r is in f10; the result
// is returned.
inline u64 round_prec(u32 prec) {
  if (prec == 1 && !d_isnan(f10_get())) {
    __fcvt_s_d(11, 10);
    __fcvt_d_s(10, 11);
  }
  return f10_get();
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
// FMOVEM of the data registers (opclass 110 / 111): raw 80-bit images in
// memory, doubles in the registers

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
      u64 d = fr_get(r);
      u64 m = ext_m(d);
      __st_32_gd(b, ext_w0(d));
      __st_32_gd(b + 4, (u32)(m >> 32));
      __st_32_gd(b + 8, (u32)m);
      b = b + 12;
    }
    mark_used();
  } else {
    // load and convert every register into a temporary first: an access
    // fault leaves no register written.  q800sim rounds each image to a
    // double with the FPCR's rounding mode (to_d under it), no FPSR change
    u32 b = a;
    u32 rmode = (__csrr(CSR_FPCR) >> 4) & 3;
    for (u32 r = 0; r < 8; r++) {
      if (!(list & (0x80u >> r))) continue;
      u32 se = __ld_32_gd(b) >> 16;
      u64 m = ((u64)__ld_32_gd(b + 4) << 32) | __ld_32_gd(b + 8);
      ft_put(r, ext_load(se, m, rmode));   // (a NaN keeps its payload, signalling or not)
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

inline void fmove_out(u32 op, u32 cmd, u32 e01, u32 e23, u32 pc) {
  u32 mode = (op >> 3) & 7;
  u32 reg = op & 7;
  u32 fmt = (cmd >> 10) & 7;
  if (mode == 1 || (mode == 7 && reg >= 2)) __gfault(11);
  if (mode == 0 && (fmt == FMT_X || fmt == FMT_D)) __gfault(11);
  u64 v = fr_get((cmd >> 7) & 7);
  u32 rmode = (__csrr(CSR_FPCR) >> 4) & 3;
  u32 size;
  switch (fmt) {
    case FMT_L: case FMT_S: size = 4; break;
    case FMT_W: size = 2; break;
    case FMT_B: size = 1; break;
    case FMT_D: size = 8; break;
    default: size = 12; break;
  }
  // the value (begin_op .. end_op): the exception byte is this instruction's
  u32 exc = 0;
  u32 w32 = 0;
  if (fmt == FMT_L) w32 = (u32)d_to_int(v, rmode, (s32)0x80000000u, 0x7fffffff, 32, exc);
  else if (fmt == FMT_W) w32 = (u32)d_to_int(v, rmode, -32768, 32767, 16, exc) & 0xffff;
  else if (fmt == FMT_B) w32 = (u32)d_to_int(v, rmode, -128, 127, 8, exc) & 0xff;
  else if (d_isnan(v)) {
    // S / D / X: truncated (S: sign and upper payload), quieted
    if (d_issnan(v)) exc = FPSR_SNAN;
    v = v | D_QBIT;
    w32 = ((u32)(v >> 32) & 0x80000000u) | 0x7f800000u | (u32)((v & D_FRAC) >> 29);
  } else if (fmt == FMT_S) {
    __csrw(CSR_FFLAGS, 0);
    f8_put(v);
    __fcvt_s_d(10, 8);
    w32 = __fgetlo(10);
    exc = exc_of(__csrr(CSR_FFLAGS));
  }
  ea_t e;
  e.a = 0;
  e.len = 4;
  e.newA = 0;
  e.wb = 0;
  e.imm = 0;
  if (mode != 0) {
    e = ea_calc(mode, reg, size, 4, e01, e23, pc);
    if (fmt == FMT_D) {
      __st_32_gd(e.a, (u32)(v >> 32));
      __st_32_gd(e.a + 4, (u32)v);
    } else if (fmt == FMT_X) {
      u64 m = ext_m(v);
      __st_32_gd(e.a, ext_w0(v));
      __st_32_gd(e.a + 4, (u32)(m >> 32));
      __st_32_gd(e.a + 8, (u32)m);
    } else if (size == 4) {
      __st_32_gd(e.a, w32);
    } else if (size == 2) {
      __st_16_gd(e.a, w32);
    } else {
      __st_8_gd(e.a, w32);
    }
  }
  // commit
  u32 fpsr = (__csrr(CSR_FPSR) & ~0xff00u) | exc;
  __csrw(CSR_FPSR, accrue(fpsr));
  __csrw(CSR_FPIAR, pc);
  mark_used();
  if (mode == 0) {
    u32 d = __rdg(reg);
    if (size == 4) d = w32;
    else if (size == 2) d = (d & 0xffff0000u) | w32;
    else d = (d & 0xffffff00u) | w32;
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

// FSIN, FCOS, FTAN and FSINCOS of |x| >= 32 (q800sim trig_reduce, which has
// the reasons): the operand's extended image modulo 2 pi into [-pi, pi], with
// the 66-bit pi of Motorola's package. In units of 2^-63 the operand is m 2^e
// and 2 pi is $3243F6A8885A308D3 = 3 2^64 + PL
const u64 TWO_PI_L = 0x243f6a8885a308d3ull;
struct ext96 {
  u32 w0;
  u64 m;
};
inline ext96 trig_reduce(u32 w0, u64 m) {
  ext96 x;
  x.w0 = w0;
  x.m = m;
  s32 e = (s32)((w0 >> 16) & 0x7fff) - 16383;
  if (e < 5 || e == 16384) return x;
  if (e > 127) e = 127;
  u32 hi = 0;
  u64 lo = m;
  do {
    hi = (hi << 1) | ((u32)(lo >> 32) >> 31);
    lo = lo << 1;
    u32 b = lo < TWO_PI_L;
    if (hi >= 3 + b) {
      hi = hi - 3 - b;
      lo = lo - TWO_PI_L;
    }
    e = e - 1;
  } while (e != 0);
  u32 sign = w0 & 0x80000000u;
  u64 nlo = TWO_PI_L - lo;
  u32 nhi = 3 - hi - (TWO_PI_L < lo);
  if (hi > nhi || (hi == nhi && lo > nlo)) {
    hi = nhi;
    lo = nlo;
    sign = sign ^ 0x80000000u;
  }
  u32 k = 16384;
  if (hi) {
    lo = (lo >> 1) | 0x8000000000000000ull;
  } else {
    u32 lz = clz64(lo);
    lo = lo << lz;
    k = 16383 - lz;
  }
  x.w0 = sign | (k << 16);
  x.m = lo;
  return x;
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
        for (u32 r = 0; r < 8; r++) fr_put(r, D_DNAN);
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
        __fsethi(12, w0);
        __fsetlo(12, w1);
        __fsethi(13, w2);
        __fsetlo(13, c);
        __fsethi(14, d0);
        __fsethi(15, d1);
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
    // FMOVECR: the constant, rounded to the FPCR's precision
    u64 c = rom_constant(cmd & 0x7f);
    __csrw(CSR_FFLAGS, 0);
    f8_put(c);
    __fmov_d(10, 8);
    u64 r = round_prec((__csrr(CSR_FPCR) >> 6) & 3);
    u32 fl = __csrr(CSR_FFLAGS);
    u32 fpsr = (__csrr(CSR_FPSR) & 0xf0ff00ffu) | d_fpcc(r) | exc_of(fl);
    __csrw(CSR_FPSR, accrue(fpsr));
    __csrw(CSR_FPIAR, pc);
    mark_used();
    fr_put(dn, r);
    __wrg(GPC, pc + 4);
    __gexit();
  }

  u32 o = cmd & 0x7f;
  if (o & 0x40) {
    if (o == 0x41 || o == 0x45) o = 0x04;   // FSSQRT / FDSQRT
    else o = o & 0x3b;
  }
  u32 out = cls == 3;          // FMOVE.P FPn,<ea>
  u32 packed = out || (cls == 2 && fmt == FMT_P);
  if (!out && !implemented(o) && ((cmd & 0x40) || !unimplemented(o))) __gfault(11);

  // the source operand (q800sim load_src: no flags)
  u64 src = 0;
  ea_t e;
  e.a = 0;
  e.len = 4;
  e.newA = 0;
  e.wb = 0;
  e.imm = 0;
  if (cls == 0) {
    src = fr_get(fmt);
  } else if (mode == 0 && !rframe) {
    u32 d = __rdg(reg);
    if (fmt == FMT_L) src = i32_to_d((s32)d);
    else if (fmt == FMT_S) src = s_to_d(d);
    else if (fmt == FMT_W) src = i32_to_d((s16)d);
    else if (fmt == FMT_B) src = i32_to_d((s8)d);
    else __gfault(11);
  } else {
    if (mode == 1 || (out && mode == 7 && reg >= 2)) __gfault(11);
    u32 size;
    switch (fmt) {
      case FMT_L: case FMT_S: size = 4; break;
      case FMT_W: size = 2; break;
      case FMT_B: size = 1; break;
      case FMT_D: size = 8; break;
      default: size = 12; break;
    }
    if (rframe) {
      e.a = rframe + 88;
      e.len = rnpc - pc;
      e.newA = rframe + 100;
      if (mode == 3) e.wb = 1;
    } else {
      e = ea_calc(mode, reg, size, 4, e01, e23, pc);
    }
    if (packed) {
      if (!out) {
        __fsethi(12, ld32(e, 0));                          // (temporaries: no commit)
        __fsetlo(12, ld32(e, 4));
        __fsethi(13, ld32(e, 8));
      }
    } else if (fmt == FMT_L) src = i32_to_d((s32)ld32(e, 0));
    else if (fmt == FMT_S) src = s_to_d(ld32(e, 0));
    else if (fmt == FMT_X) {
      u32 se = ld32(e, 0) >> 16;
      u64 m = ((u64)ld32(e, 4) << 32) | ld32(e, 8);
      src = ext_load(se, m, 0);
    } else if (fmt == FMT_D) {
      src = ((u64)ld32(e, 0) << 32) | ld32(e, 4);
    } else if (fmt == FMT_W) {
      u32 w;
      if (e.imm) w = __ld_16u_gp(e.a);
      else w = __ld_16u_gd(e.a);
      src = i32_to_d((s16)w);
    } else {
      u32 b;
      if (e.imm) b = __ld_16u_gp(e.a - 1) & 0xff;   // (the word, as fetched)
      else b = __ld_8u_gd(e.a);
      src = i32_to_d((s8)b);
    }
  }
  u64 dst = fr_get(dn);

  u32 unimp = !out && !implemented(o);
  if (unimp || packed) {
    // an unimplemented operation (vector 11, format 2) or packed decimal
    // (vector 55: format 0 for a source, 3 for a destination), past the
    // instruction, the operands kept for FSAVE in f12-f15. A 68040 holds a
    // packed source's trap until the next FP instruction; here it is taken at
    // once, with the same stacked PC when that instruction comes next
    if (out || !packed) {
      ext96 x;
      if (out) src = dst;
      x.w0 = ext_w0(src);
      x.m = ext_m(src);
      if (o == 0x0e || o == 0x0f || o == 0x1d || o >= 0x30) {
        if (unimp) x = trig_reduce(x.w0, x.m);
      }
      __fsethi(12, x.w0);
      __fsetlo(12, (u32)(x.m >> 32));
      __fsethi(13, (u32)x.m);
    }
    u32 used = 1 | FPP_UNIMP;
    if (!unimp) {
      used = 1 | FPP_BUSY;
      if (!out && o == 4) cmd = cmd | 1;                   // FSQRT: Motorola's package looks at bit 0
    }
    if (packed && !out) used = used | FPP_PACKED;
    u64 dm = ext_m(dst);
    __fsetlo(13, cmd);
    __fsethi(14, ext_w0(dst));
    if (cls == 0 || mode == 0 || e.imm) e.a = 0;
    __fsetlo(14, e.a);
    __fsethi(15, (u32)(dm >> 32));
    __fsetlo(15, (u32)dm);
    __csrw(CSR_FPUSED, used);
    __csrw(CSR_FPIAR, pc);
    if (e.wb) __wrg(A0 + reg, e.newA);
    __wrg(GPC, pc + e.len);
    if (unimp) __gfault(139);                              // 128 + 11, 128 + 55: exception.s exc_fp
    if (out) __gfault(183);
    __gfault(55);
  }
  u32 fpcr = __csrr(CSR_FPCR);
  u32 rmode = (fpcr >> 4) & 3;
  u32 prec = (fpcr >> 6) & 3;
  if (cmd & 0x40) {                                        // an FS* / FD* form
    prec = 1;
    if (cmd & 4) prec = 2;
  }

  // the operation (begin_op .. end_op)
  __csrw(CSR_FFLAGS, 0);
  u32 swfl = 0;                // the flags of the operations done in software
  u32 xexc = 0;                // exception bits set directly (SNAN, OPERR)
  u32 store = 1;
  u32 hwfl = 1;                // the FP ops' flags count (not FCMP's)
  if (o == 0x38 || o == 0x3a) store = 0;
  u32 dy = (o >= 0x20 && o <= 0x28) || o == 0x38;
  u64 r = 0;
  if ((dy && (d_isnan(dst) || d_isnan(src))) || (!dy && d_isnan(src))) {
    // NaN operands (MC68881UM 4.5.4): no rounding precision, no other flag
    if (dy && d_isnan(dst)) r = dst;
    else r = src;
    if (d_issnan(src) || (dy && d_issnan(dst))) xexc = FPSR_SNAN;
    r = r | D_QBIT;
    u32 fpsr = (__csrr(CSR_FPSR) & 0xf0ff00ffu) | d_fpcc(r) | xexc;
    if (o == 0x38) fpsr = fpsr & ~0x02000000u;
    __csrw(CSR_FPSR, accrue(fpsr));
    if (!(op & 0x100)) __csrw(CSR_FPIAR, pc);
    mark_used();
    if (store) fr_put(dn, r);
    if (e.wb) __wrg(A0 + reg, e.newA);
    __wrg(GPC, pc + e.len);
    __gexit();
  }
  f8_put(src);
  f9_put(dst);
  u64 sw = 0;                  // a result computed in software
  u32 is_sw = 1;
  switch (o) {
    case 0x00: is_sw = 0; __fmov_d(10, 8); break;            // FMOVE
    case 0x01: sw = d_rint(src, rmode, swfl); break;          // FINT
    case 0x03: sw = d_rint(src, 1, swfl); break;              // FINTRZ
    case 0x04: is_sw = 0; __fsqrt_d(10, 8); break;           // FSQRT
    case 0x18: is_sw = 0; __fabs_d(10, 8); break;            // FABS
    case 0x1a: is_sw = 0; __fneg_d(10, 8); break;            // FNEG
    case 0x1e:                                                // FGETEXP
      if (d_isinf(src)) xexc = FPSR_OPERR;
      sw = d_getexp(src);
      break;
    case 0x1f:                                                // FGETMAN
      if (d_isinf(src)) xexc = FPSR_OPERR;
      sw = d_getman(src);
      break;
    case 0x20: is_sw = 0; __fdiv_d(10, 9, 8); break;         // FDIV: dst / src
    case 0x22: is_sw = 0; __fadd_d(10, 9, 8); break;         // FADD
    case 0x23: is_sw = 0; __fmul_d(10, 9, 8); break;         // FMUL
    case 0x24: case 0x27: {                                   // FSGLDIV, FSGLMUL
      u64 sg = (dst ^ src) & D_SIGN;
      u32 zd = d_iszero(dst);
      u32 zs = d_iszero(src);
      u32 id = d_isinf(dst);
      u32 is = d_isinf(src);
      u32 inv = 0;
      if (o == 0x24) inv = (zd && zs) || (id && is);
      else inv = (zd && is) || (id && zs);
      if (inv) {
        xexc = FPSR_OPERR;
        sw = D_DNAN;
      } else if (o == 0x24 && zs) {
        swfl = swfl | FL_DZ;
        sw = sg | D_INF;
      } else if (id || (o == 0x27 && is)) {
        sw = sg | D_INF;
      } else if (zd || zs || is) {
        sw = sg;
      } else if (o == 0x24) {
        sw = d_sgldiv(dst, src, rmode, swfl);
      } else {
        sw = d_sglmul(dst, src, rmode, swfl);
      }
      break;
    }
    case 0x26:                                                // FSCALE
      if (d_isinf(src)) {
        xexc = FPSR_OPERR;
        sw = D_DNAN;
      } else {
        sw = d_scalbn(dst, d_chop14(src), rmode, swfl);
      }
      break;
    case 0x28: is_sw = 0; __fsub_d(10, 9, 8); break;         // FSUB: dst - src
    case 0x38: {                                              // FCMP: dst - src (its sign and zero only)
      hwfl = 0;
      if (d_isinf(dst) && d_isinf(src) && ((dst ^ src) & D_SIGN) == 0) {
        sw = dst & D_SIGN;
      } else {
        is_sw = 0;
        __fsub_d(10, 9, 8);
      }
      break;
    }
    default:                                                  // 0x3a FTST
      is_sw = 0;
      __fmov_d(10, 8);
      break;
  }
  if (is_sw) {
    __fsethi(10, (u32)(sw >> 32));
    __fsetlo(10, (u32)sw);
  }
  if (store) r = round_prec(prec);
  else r = f10_get();
  u32 fl = swfl;
  if (hwfl) fl = fl | __csrr(CSR_FFLAGS);

  // commit: FPSR (condition codes, exception and accrued
  // bytes), FPIAR, the register, An
  u32 fpsr = (__csrr(CSR_FPSR) & 0xf0ff00ffu) | d_fpcc(r) | exc_of(fl) | xexc;
  if (o == 0x38) fpsr = fpsr & ~0x02000000u;
  __csrw(CSR_FPSR, accrue(fpsr));
  if (!(op & 0x100)) __csrw(CSR_FPIAR, pc);
  mark_used();
  if (store) fr_put(dn, r);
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

// an operand's tag, bits 31:29: 0 normal, 1 zero, 2 infinity, 3 NaN
u32 ftag(u32 w0, u32 w1, u32 w2) {
  if ((w0 << 1) >= 0xfffe0000u) {
    if ((w1 << 1) | w2) return 3u << 29;
    return 2u << 29;
  }
  if (w1 | w2) return 0;
  return 1u << 29;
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
