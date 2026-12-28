/* SPDX-License-Identifier: BSD-3-Clause */
/* Reference results for 68040 word divides and bit fields, for a randomized
 * test.  Written to be obviously right, not fast, from a description of the
 * instructions; behavior cross-referenced with Previous. */
#ifndef __REF68K_HH__
#define __REF68K_HH__

#include <cstdint>

/* DIVU.W / DIVS.W <src>,Dn.  src != 0.  Returns the new Dn and updates *ccr
 * (X=0x10 N=8 Z=4 V=2 C=1). */
static inline uint32_t ref_divw(bool is_signed, uint32_t dividend,
                                uint16_t divisor, uint16_t *ccr) {
  /* Divide magnitudes, in 64 bits so that negating the most negative number is
   * safe, and put the signs back afterwards. */
  int64_t n = dividend, d = divisor;
  if(is_signed && (dividend & 0x80000000u)) {
    n -= INT64_C(1) << 32;
  }
  if(is_signed && (divisor & 0x8000u)) {
    d -= INT64_C(1) << 16;
  }
  const bool neg_n = n < 0;
  const bool neg_q = neg_n != (d < 0);
  const int64_t mag_n = neg_n ? -n : n;
  const int64_t mag_d = d < 0 ? -d : d;
  const int64_t mag_q = mag_n / mag_d;
  const int64_t mag_r = mag_n % mag_d;

  /* A negative quotient reaches one further than a positive one. */
  const int64_t limit = !is_signed ? 0xffff : neg_q ? 0x8000 : 0x7fff;
  if(mag_q > limit) {
    *ccr = static_cast<uint16_t>((*ccr & ~0x1) | 0x2);
    return dividend;
  }

  const uint32_t q = static_cast<uint32_t>(neg_q ? -mag_q : mag_q) & 0xffff;
  const uint32_t r = static_cast<uint32_t>(neg_n ? -mag_r : mag_r) & 0xffff;
  *ccr = static_cast<uint16_t>((*ccr & ~0xf) | ((q & 0x8000) ? 0x8 : 0) |
                               (q == 0 ? 0x4 : 0));
  return (r << 16) | q;
}

struct ref_bitfield {
  int32_t offset;
  int width;       /* 1 to 32 */
};

/* A field's offset and width from the instruction's second word; d = D0-D7. */
static inline ref_bitfield ref_bf_decode(uint16_t ext, const uint32_t *d) {
  ref_bitfield f;
  if(ext & 0x800) {
    f.offset = static_cast<int32_t>(d[(ext >> 6) & 7]);
  }
  else {
    f.offset = (ext >> 6) & 31;
  }
  if(ext & 0x20) {
    f.width = static_cast<int>(d[ext & 7] & 31);
  }
  else {
    f.width = ext & 31;
  }
  if(f.width == 0) {
    f.width = 32;
  }
  return f;
}

/* the instruction's 3-bit kind, 0 to 7 */
enum class ref_bf_op { tst, extu, chg, exts, clr, ffo, set, ins };

struct ref_bf_result {
  uint32_t value;       /* data register result of extu, exts, ffo; else 0 */
  uint32_t field;       /* new field of chg, clr, set, ins; else 0 */
  bool writes_field;
  uint16_t ccr;
};

/* old and field are right-justified. */
static inline ref_bf_result ref_bf_eval(ref_bf_op op, uint32_t old, int width,
                                        int32_t offset, uint32_t src,
                                        uint16_t ccr) {
  const uint32_t mask = width == 32 ? 0xffffffffu : (1u << width) - 1;
  const uint32_t top = 1u << (width - 1);
  old &= mask;

  ref_bf_result r = {0, 0, false, 0};
  uint32_t tested = old;    /* what N and Z describe */
  switch(op)
    {
    case ref_bf_op::tst:
      break;
    case ref_bf_op::extu:
      r.value = old;
      break;
    case ref_bf_op::exts:
      r.value = (old & top) ? (old | ~mask) : old;
      break;
    case ref_bf_op::ffo:
      {
        int pos = 0;
        while(pos < width && ((old >> (width - 1 - pos)) & 1) == 0) {
          pos++;
        }
        /* unsigned, as the sum may wrap */
        r.value = static_cast<uint32_t>(offset) + static_cast<uint32_t>(pos);
      }
      break;
    case ref_bf_op::chg:
      r.field = ~old & mask;
      r.writes_field = true;
      break;
    case ref_bf_op::clr:
      r.field = 0;
      r.writes_field = true;
      break;
    case ref_bf_op::set:
      r.field = mask;
      r.writes_field = true;
      break;
    case ref_bf_op::ins:
      r.field = src & mask;
      r.writes_field = true;
      tested = r.field;
      break;
    }
  r.ccr = static_cast<uint16_t>((ccr & ~0xf) | ((tested & top) ? 0x8 : 0) |
                                (tested == 0 ? 0x4 : 0));
  return r;
}

/* The field in a register.  Bit offset 0 is bit 31; the offset is taken modulo
 * 32 and the field wraps around from bit 0 to bit 31. */
static inline uint32_t ref_bf_get_reg(uint32_t reg, int32_t offset, int width) {
  uint32_t field = 0;
  for(int i = 0; i < width; i++) {
    const uint32_t pos = (static_cast<uint32_t>(offset) + static_cast<uint32_t>(i)) & 31;
    field = (field << 1) | ((reg >> (31 - pos)) & 1);
  }
  return field;
}

static inline uint32_t ref_bf_put_reg(uint32_t reg, int32_t offset, int width,
                                      uint32_t field) {
  for(int i = 0; i < width; i++) {
    const uint32_t pos = (static_cast<uint32_t>(offset) + static_cast<uint32_t>(i)) & 31;
    const uint32_t b = (field >> (width - 1 - i)) & 1;
    reg = (reg & ~(1u << (31 - pos))) | (b << (31 - pos));
  }
  return reg;
}

/* The field in 5 bytes of memory, most significant bit first; bit = 0 to 7,
 * its offset into the first byte. */
static inline uint32_t ref_bf_get_mem(const uint8_t bytes[5], int bit, int width) {
  uint32_t field = 0;
  for(int i = 0; i < width; i++) {
    const int pos = bit + i;
    field = (field << 1) | ((bytes[pos / 8] >> (7 - pos % 8)) & 1u);
  }
  return field;
}

static inline void ref_bf_put_mem(uint8_t bytes[5], int bit, int width,
                                  uint32_t field) {
  for(int i = 0; i < width; i++) {
    const int pos = bit + i;
    const int shift = 7 - pos % 8;
    const uint32_t b = (field >> (width - 1 - i)) & 1;
    bytes[pos / 8] = static_cast<uint8_t>((bytes[pos / 8] & ~(1u << shift)) | (b << shift));
  }
}

#endif
