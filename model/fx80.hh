#ifndef __FX80_HH__
#define __FX80_HH__
/* The 68040's extended-precision arithmetic, exactly, in integers: every
 * result is made in full (a 64-bit significand, 64 more bits below it with the
 * last one sticky) and rounded once.
 *
 * The format is the 68881's, not the x87's: exponent 0 has the bias of the
 * others (16383), with the integer bit a digit like any other, so numbers
 * go down to 2^-16383 normalized and 2^-16446 denormalized.  (An x87 reads
 * exponent 0 as 1.)  An infinity's integer bit is a don't care, 0 when made
 * here; unnormals are read by their value.
 *
 * Rounding to single or double (the FPCR's precision, FS* / FD*) limits the
 * exponent's range as well as the significand: Motorola's FPSP, util.S ovf_res
 * (SGL_PLRG, DBL_PLRG) and round.S denorm (sgl_thresh, dbl_thresh).  A tiny
 * result is denormalized at that threshold, then rounded.  FSGLMUL and
 * FSGLDIV round to single in the extended range (x_unfl.S unf_sgl, ovf_fsgl).
 *
 * No NaN comes in: fpu.cc deals with them first. */
#include <cstdint>

namespace fx80 {
typedef unsigned __int128 u128;
struct num_t {
  uint16_t se = 0;                /* sign and 15-bit exponent */
  uint64_t m = 0;                 /* significand, its integer bit explicit */
};

enum : uint32_t { F_OPERR = 1u << 13, F_OVFL = 1u << 12, F_UNFL = 1u << 11, F_DZ = 1u << 10, F_INEX2 = 1u << 9 };   /* the FPSR's bits */
enum { P_X = 0, P_S = 1, P_D = 2 };             /* the FPCR's precisions */
enum { RN = 0, RZ = 1, RM = 2, RP = 3 };        /* and its modes */

static const num_t DNAN = {0x7fff, ~0ull};

static inline bool neg(const num_t &x) { return x.se >> 15; }
static inline int expo(const num_t &x) { return x.se & 0x7fff; }
static inline bool special(const num_t &x) { return expo(x) == 0x7fff; }
static inline bool is_nan(const num_t &x) { return special(x) && (x.m << 1); }
static inline bool is_inf(const num_t &x) { return special(x) && !(x.m << 1); }
static inline bool is_zero(const num_t &x) { return !special(x) && x.m == 0; }
static inline num_t mk(bool s, int e, uint64_t m) { num_t r; r.se = (uint16_t)((s ? 0x8000 : 0) | e); r.m = m; return r; }
static inline num_t zero(bool s) { return mk(s, 0, 0); }
static inline num_t inf(bool s) { return mk(s, 0x7fff, 0); }

/* a finite nonzero number: |x| = sig 2^(e - 16383 - 63), sig's top bit set */
static inline void unpack(const num_t &x, int &e, uint64_t &sig) {
  int lz = __builtin_clzll(x.m);
  e = expo(x) - lz;
  sig = x.m << lz;
}
static inline u128 shr_jam(u128 v, int n) {
  if(n <= 0) {
    return v;
  }
  if(n > 127) {
    return v != 0;
  }
  return (v >> n) | ((v << (128 - n)) != 0);
}

/* v (its top bit set; bit 0 may be sticky) 2^(e - 16383 - 127), rounded to
 * prec's significand in range's exponents */
static inline num_t round_pack(bool s, int e, u128 v, int prec, int range, int mode, uint32_t &fl) {
  static const int nb[3] = {64, 24, 53}, emin[3] = {0, 0x3f81, 0x3c01}, emax[3] = {0x7ffe, 0x407e, 0x43fe};
  const int n = nb[prec];
  if(e < emin[range]) {
    fl |= F_UNFL;                 /* tiny before rounding, exact or not */
    v = shr_jam(v, emin[range] - e);
    e = emin[range];
  }
  u128 q = v >> (128 - n), rem = v << n;
  const u128 half = (u128)1 << 127;
  if(rem != 0) {
    fl |= F_INEX2;
    bool up = (mode == RN) ? (rem > half || (rem == half && (q & 1))) : (mode == RM) ? s : (mode == RP) ? !s : false;
    q += up;
    if(q >> n) {
      q >>= 1;
      e++;
    }
  }
  if(q == 0) {
    return zero(s);
  }
  if(e > emax[range]) {
    fl |= F_OVFL;                 /* (INEX2 only for bits lost: MC68881UM 6.1.7) */
    if(mode == RN || (mode == RM && s) || (mode == RP && !s)) {
      return inf(s);
    }
    return mk(s, emax[range], ~0ull << (64 - nb[range]));   /* (all ones for FSGLMUL: EXT_PLRG) */
  }
  uint64_t m = (uint64_t)q << (64 - n);
  int lz = __builtin_clzll(m);
  if(lz > e) {
    lz = e;
  }
  return mk(s, e - lz, m << lz);
}
static inline num_t norm_round(bool s, int e, u128 v, int prec, int range, int mode, uint32_t &fl) {
  int lz = (v >> 64) ? __builtin_clzll((uint64_t)(v >> 64)) : 64 + __builtin_clzll((uint64_t)v);
  return round_pack(s, e - lz, v << lz, prec, range, mode, fl);
}
/* a number itself, rounded (FMOVE, FABS, FNEG; stores to single and double) */
static inline num_t round(const num_t &x, int prec, int range, int mode, uint32_t &fl) {
  if(special(x)) {
    return x;
  }
  if(x.m == 0) {
    return zero(neg(x));
  }
  int e;
  uint64_t a;
  unpack(x, e, a);
  return round_pack(neg(x), e, (u128)a << 64, prec, range, mode, fl);
}

static inline num_t add(const num_t &x, const num_t &y, int prec, int mode, uint32_t &fl) {
  const bool sx = neg(x), sy = neg(y);
  if(special(x) || special(y)) {
    if(special(x) && special(y) && sx != sy) {
      fl |= F_OPERR;
      return DNAN;
    }
    return inf(special(x) ? sx : sy);
  }
  if(x.m == 0 && y.m == 0) {
    return zero(sx == sy ? sx : mode == RM);
  }
  if(x.m == 0 || y.m == 0) {
    return round(x.m ? x : y, prec, prec, mode, fl);
  }
  int ex, ey;
  uint64_t a, b;
  unpack(x, ex, a);
  unpack(y, ey, b);
  bool s = sx, t = sy;
  if(ey > ex || (ey == ex && b > a)) {
    int te = ex; ex = ey; ey = te;
    uint64_t tm = a; a = b; b = tm;
    s = sy;
    t = sx;
  }
  /* a bit of room for the carry; 63 below for the alignment */
  u128 A = (u128)a << 63, B = shr_jam((u128)b << 63, ex - ey);
  u128 r = (s == t) ? A + B : A - B;
  if(r == 0) {
    return zero(mode == RM);
  }
  return norm_round(s, ex + 1, r, prec, prec, mode, fl);
}
static inline num_t negate(const num_t &x) { num_t r = x; r.se ^= 0x8000; return r; }
static inline num_t sub(const num_t &x, const num_t &y, int prec, int mode, uint32_t &fl) { return add(x, negate(y), prec, mode, fl); }

/* x's and y's special cases for a product; true when r is the answer */
static inline bool mul_special(const num_t &x, const num_t &y, num_t &r, uint32_t &fl) {
  const bool s = neg(x) != neg(y);
  if((is_inf(x) && is_zero(y)) || (is_zero(x) && is_inf(y))) {
    fl |= F_OPERR;
    r = DNAN;
  }
  else if(special(x) || special(y)) {
    r = inf(s);
  }
  else if(x.m == 0 || y.m == 0) {
    r = zero(s);
  }
  else {
    return false;
  }
  return true;
}
static inline bool div_special(const num_t &x, const num_t &y, num_t &r, uint32_t &fl) {
  const bool s = neg(x) != neg(y);
  if((is_inf(x) && is_inf(y)) || (is_zero(x) && is_zero(y))) {
    fl |= F_OPERR;
    r = DNAN;
  }
  else if(is_inf(x)) {
    r = inf(s);
  }
  else if(is_zero(y)) {
    fl |= F_DZ;
    r = inf(s);
  }
  else if(is_inf(y) || is_zero(x)) {
    r = zero(s);
  }
  else {
    return false;
  }
  return true;
}
static inline num_t mul(const num_t &x, const num_t &y, int prec, int mode, uint32_t &fl) {
  num_t r;
  if(mul_special(x, y, r, fl)) {
    return r;
  }
  int ex, ey;
  uint64_t a, b;
  unpack(x, ex, a);
  unpack(y, ey, b);
  return norm_round(neg(x) != neg(y), ex + ey - 16383 + 1, (u128)a * b, prec, prec, mode, fl);
}
/* a / b for normalized significands: 64 quotient bits with the top one set, the
 * remainder's place around half below them; e drops by one when a < b */
static inline u128 div_sig(uint64_t a, uint64_t b, int &e) {
  u128 n = (a < b) ? (u128)a << 64 : (u128)a << 63;
  e -= a < b;
  uint64_t q = (uint64_t)(n / b);
  u128 r2 = (n % b) << 1;
  uint64_t x = r2 == 0 ? 0 : r2 < b ? 1 : r2 == b ? (1ull << 63) : (1ull << 63) | 1;
  return ((u128)q << 64) | x;
}
static inline num_t div(const num_t &x, const num_t &y, int prec, int mode, uint32_t &fl) {
  num_t r;
  if(div_special(x, y, r, fl)) {
    return r;
  }
  int ex, ey;
  uint64_t a, b;
  unpack(x, ex, a);
  unpack(y, ey, b);
  int e = ex - ey + 16383;
  u128 v = div_sig(a, b, e);
  return round_pack(neg(x) != neg(y), e, v, prec, prec, mode, fl);
}
/* FSGLMUL / FSGLDIV (MC68881UM 4.5.5.2): the operands' significands truncated
 * to single, the result's rounded to it, the range extended */
static inline num_t sglmul(const num_t &x, const num_t &y, int mode, uint32_t &fl) {
  num_t r;
  if(mul_special(x, y, r, fl)) {
    return r;
  }
  int ex, ey;
  uint64_t a, b;
  unpack(x, ex, a);
  unpack(y, ey, b);
  a &= ~0ull << 40;
  b &= ~0ull << 40;
  return norm_round(neg(x) != neg(y), ex + ey - 16383 + 1, (u128)a * b, P_S, P_X, mode, fl);
}
static inline num_t sgldiv(const num_t &x, const num_t &y, int mode, uint32_t &fl) {
  num_t r;
  if(div_special(x, y, r, fl)) {
    return r;
  }
  int ex, ey;
  uint64_t a, b;
  unpack(x, ex, a);
  unpack(y, ey, b);
  int e = ex - ey + 16383;
  u128 v = div_sig(a & (~0ull << 40), b & (~0ull << 40), e);
  return round_pack(neg(x) != neg(y), e, v, P_S, P_X, mode, fl);
}
static inline num_t sqrt(const num_t &x, int prec, int mode, uint32_t &fl) {
  if(is_zero(x)) {
    return zero(neg(x));
  }
  if(neg(x)) {
    fl |= F_OPERR;
    return DNAN;
  }
  if(special(x)) {
    return inf(false);
  }
  int e;
  uint64_t a;
  unpack(x, e, a);
  int k = e - 16383;                      /* x = a 2^(k - 63), 1 <= a/2^63 < 2 */
  u128 n = (k & 1) ? (u128)a << 64 : (u128)a << 63;
  uint64_t q = 0;
  u128 rem = n;                           /* n - q^2 */
  for(int i = 63; i >= 0; i--) {
    /* (q + 2^i)^2 - q^2 = 2^(i+1) q + 2^2i; its top bit can only be lost for
     * i = 63, where q = 0 */
    u128 t = ((u128)q << (i + 1)) + ((u128)1 << (2 * i));
    if(t <= rem) {
      rem -= t;
      q |= 1ull << i;
    }
  }
  /* the root is irrational or exact: never half way */
  uint64_t lo = rem == 0 ? 0 : (rem > q) ? (1ull << 63) | 1 : 1;
  return round_pack(false, ((k - (k & 1)) / 2) + 16383, ((u128)q << 64) | lo, prec, prec, mode, fl);
}
/* to an integral value */
static inline num_t rint(const num_t &x, int mode, uint32_t &fl) {
  if(special(x) || x.m == 0) {
    return special(x) ? x : zero(neg(x));
  }
  int e;
  uint64_t a;
  unpack(x, e, a);
  const int k = e - 16383;                /* the integer part has k + 1 bits */
  if(k >= 63) {
    return mk(neg(x), e, a);
  }
  u128 v = shr_jam((u128)a << 64, 63 - k);
  uint64_t q = (uint64_t)(v >> 64), r = (uint64_t)v;
  if(r) {
    fl |= F_INEX2;
    const uint64_t half = 1ull << 63;
    q += (mode == RN) ? (r > half || (r == half && (q & 1))) : (mode == RM) ? neg(x) : (mode == RP) ? !neg(x) : false;
  }
  if(q == 0) {
    return zero(neg(x));
  }
  int lz = __builtin_clzll(q);
  return mk(neg(x), 16383 + 63 - lz, q << lz);
}
/* x 2^n */
static inline num_t scale(const num_t &x, int n, int prec, int mode, uint32_t &fl) {
  int e;
  uint64_t a;
  unpack(x, e, a);
  return round_pack(neg(x), e + n, (u128)a << 64, prec, prec, mode, fl);
}

static inline num_t from_i32(int32_t v) {
  if(v == 0) {
    return zero(false);
  }
  uint64_t m = v < 0 ? (uint64_t)-(int64_t)v : (uint64_t)v;
  int lz = __builtin_clzll(m);
  return mk(v < 0, 16383 + 63 - lz, m << lz);
}
/* single and double to extended, exactly, NaNs unchanged (EB exponent bits, FB
 * fraction bits, bias B) */
static inline num_t from_ieee(uint64_t v, int EB, int FB) {
  const int emax = (1 << EB) - 1, bias = emax >> 1;
  const bool s = (v >> (EB + FB)) & 1;
  const int e = (int)(v >> FB) & emax;
  const uint64_t f = v & ((1ull << FB) - 1);
  if(e == emax) {
    return f ? mk(s, 0x7fff, (1ull << 63) | (f << (63 - FB))) : inf(s);
  }
  if(e) {
    return mk(s, e - bias + 16383, (1ull << 63) | (f << (63 - FB)));
  }
  if(f == 0) {
    return zero(s);
  }
  int lz = __builtin_clzll(f);
  return mk(s, 16383 + 1 - bias - FB + 63 - lz, f << lz);
}
static inline num_t from_s(uint32_t v) { return from_ieee(v, 8, 23); }
static inline num_t from_d(uint64_t v) { return from_ieee(v, 11, 52); }
/* and back, of a number round() has made fit (a NaN is truncated) */
static inline uint64_t to_ieee(const num_t &x, int EB, int FB) {
  const int emax = (1 << EB) - 1, bias = emax >> 1;
  const uint64_t s = (uint64_t)neg(x) << (EB + FB);
  if(special(x)) {
    return s | ((uint64_t)emax << FB) | ((x.m << 1) >> (64 - FB));
  }
  if(x.m == 0) {
    return s;
  }
  int e;
  uint64_t a;
  unpack(x, e, a);
  e += bias - 16383;
  if(e <= 0) {
    return s | (a >> (63 - FB + 1 - e));
  }
  return s | ((uint64_t)e << FB) | ((a << 1) >> (64 - FB));
}
static inline uint32_t to_s(const num_t &x) { return (uint32_t)to_ieee(x, 8, 23); }
static inline uint64_t to_d(const num_t &x) { return to_ieee(x, 11, 52); }
}
#endif
