// Included by t_inline.c: small wide-integer helpers that return their results
// through reference parameters, and a two-field struct. Not a test by itself.
#pragma once

struct ext80 {
  u64 sig;
  u16 se;    // sign and exponent
};

inline void add_wide(u64 ah, u64 al, u64 bh, u64 bl, u64 &hi, u64 &lo) {
  u64 sum = al + bl;
  u64 top = ah + bh;
  if (sum < bl) top += 1;
  hi = top;
  lo = sum;
}

inline void sub_wide(u64 ah, u64 al, u64 bh, u64 bl, u64 &hi, u64 &lo) {
  u64 top = ah - bh;
  if (bl > al) top -= 1;
  hi = top;
  lo = al - bl;
}

// schoolbook, one 32-bit column at a time
inline void mul_wide(u64 x, u64 y, u64 &hi, u64 &lo) {
  u32 xl = (u32)x, xh = (u32)(x >> 32);
  u32 yl = (u32)y, yh = (u32)(y >> 32);
  u64 ll = (u64)xl * yl, lh = (u64)xl * yh, hl = (u64)xh * yl, hh = (u64)xh * yh;
  u64 col = (ll >> 32) + (u32)lh + (u32)hl;
  lo = (col << 32) | (u32)ll;
  hi = hh + (lh >> 32) + (hl >> 32) + (col >> 32);
}

// x >> n, with bit 0 set if a one was shifted out
inline void shr_sticky(u64 x, u32 n, u64 &out) {
  if (n >= 64) {
    out = (x != 0);
    return;
  }
  u64 kept = x >> n;
  if ((kept << n) != x) kept |= 1;
  out = kept;
}

inline ext80 make_ext(u32 neg, u32 exp, u64 sig) {
  ext80 r;
  r.sig = sig;
  r.se = (u16)((neg << 15) | exp);
  return r;
}

// shift x's leading one to bit 63; e is the exponent left for it, from 1
inline void left_justify(u64 x, s32 &e, u64 &sig) {
  u32 top = (u32)(x >> 32);
  s32 n;
  if (top != 0) n = __clz(top);
  else n = 32 + __clz((u32)x);
  sig = x << n;
  e = 1 - n;
}
