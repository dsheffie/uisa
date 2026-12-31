// The bit-field instructions that write their field:
// BFCHG / BFCLR / BFSET <ea>{offset:width} and BFINS Dn,<ea>{offset:width}.
//
// Flags: N and Z from the old field (BFCHG/BFCLR/BFSET) or from the inserted
// value (BFINS); V = C = 0; X unchanged. A Dn field wraps around the register
// (offset mod 32). A memory field starts offset bits (signed, from Dn) past
// the EA byte and touches 1-5 bytes, all of which are read and rewritten.

struct bf_new {
  u32 field;
  u32 mask;
};

// v has the field at bit 31, width bits of it: the flags, the word with the
// field changed, and the field's mask there
bf_new bf_change(u32 op, u32 ext, u32 width, u32 v) {
  u32 mask = 0xffffffffu << (32 - width);
  u32 k = (op >> 8) & 7;                 // ea chg, ec clr, ee set, ef ins
  u32 f = v & mask;
  if (k == 7) f = __rdg((ext >> 12) & 7) << (32 - width);
  __wrccr(ccr_nz(f));
  bf_new n;
  n.mask = mask;
  if (k == 2) n.field = v ^ mask;
  else if (k == 4) n.field = v & ~mask;
  else if (k == 6) n.field = v | mask;
  else n.field = (v & ~mask) | f;
  return n;
}

// a write fault on byte a's page, if there is one, before anything changes:
// the byte is stored back unchanged
inline void bf_touch(u32 a) { __st_8_gd(a, __ld_8u_gd(a)); }

entry void bfwrite(void) {
  u32 op = __opword();
  u32 ext = __ext01() >> 16;
  u32 offset = (ext & 0x800) ? __rdg((ext >> 6) & 7) : (ext >> 6) & 31;
  u32 width = ((ext & 0x20) ? __rdg(ext & 7) : ext) & 31;
  if (width == 0) width = 32;
  if ((op & 0x38) == 0) {
    u32 v = __rol(__rdg(op & 7), offset & 31);
    bf_new n = bf_change(op, ext, width, v);
    __wrg(op & 7, __ror(n.field, offset & 31));
    done(__next_pc());
  }
  ea_res r = ea_addr(op & 0x3f, 1, 4, __ext01(), __ext23(), __next_pc());
  u32 a = r.addr + ((s32)offset >> 3);   // the field's first byte
  u32 bit = offset & 7;
  u32 n = (bit + width + 7) >> 3;        // bytes touched: 1-5
  u32 w = 0;                             // bytes 0-3, left-aligned
  u32 b4 = 0;                            // byte 4
  u32 sh = 24;
  for (u32 k = 0; k != n && k != 4; k = k + 1) {
    w = w | (__ld_8u_gd(a + k) << sh);
    sh = sh - 8;
  }
  if (n == 5) b4 = __ld_8u_gd(a + 4);
  // A field can cross into a second page, and a fault restarts the
  // instruction: BFCHG would flip the bytes already stored back. So both
  // pages must be writable before the flags or any byte change. On one that
  // is not, storing a byte back unchanged takes the fault, where the stores
  // in order would: at the field's first byte, or the second page's.
  __probe_w_us_gd(a);
  if (!__u()) bf_touch(a);
  u32 last = a + n - 1;
  __probe_w_us_gd(last);
  if (!__u()) bf_touch(last & 0xfffff000u);
  u32 v = w << bit;
  if (bit) v = v | (b4 >> (8 - bit));
  bf_new f = bf_change(op, ext, width, v);
  u32 new = f.field & f.mask;
  w = (w & ~(f.mask >> bit)) | (new >> bit);
  if (n == 5) {                          // (bit >= 1 here)
    b4 = (b4 & ~((f.mask << (32 - bit)) >> 24)) | ((new << (32 - bit)) >> 24);
    __st_8_gd(a + 4, b4);
  }
  sh = 24;
  for (u32 k = 0; k != n && k != 4; k = k + 1) {
    __st_8_gd(a + k, w >> sh);
    sh = sh - 8;
  }
  done(r.next_pc);
}
