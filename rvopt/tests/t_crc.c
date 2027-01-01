/* bitwise CRCs and bit reversal: what gf2.cc rebuilds as tables */
void result(unsigned);
static __attribute__((noinline)) unsigned short crc8(unsigned char d, unsigned short c) {
  for(int i = 0; i < 8; i++) { int x = (d ^ c) & 1; d >>= 1; c >>= 1; if(x) { c ^= 0xa001; } }
  return c;
}
static __attribute__((noinline)) unsigned rev(unsigned x) {
  x = (x & 0x55555555) << 1 | (x >> 1 & 0x55555555); x = (x & 0x33333333) << 2 | (x >> 2 & 0x33333333);
  x = (x & 0x0f0f0f0f) << 4 | (x >> 4 & 0x0f0f0f0f); return __builtin_bswap32(x);
}
int main(void) {
  unsigned c = 0xffff, r = 1;
  for(int i = 0; i < 3000; i++) { c = crc8(i * 7 + (r >> 9), c); r = rev(r + i) ^ c; }
  result(c << 16 ^ r);
  return 0;
}
