/* arrays of every width, walked by pointer: post-increments, sign extensions, bit fields */
void result(unsigned);
short a[12][12], b[12][12]; int c[12][12]; signed char s[200]; unsigned char u[200];
static __attribute__((noinline)) void mul(void) { for(int i = 0; i < 12; i++) { for(int j = 0; j < 12; j++) { int t = 0; for(int k = 0; k < 12; k++) { int p = a[i][k] * b[k][j]; t += ((p >> 2) & 15) * ((p >> 5) & 127) + p; } c[i][j] = t; } } }
static __attribute__((noinline)) int bytes(const signed char *p, unsigned char *q, int n) { int t = 0; while(n-- > 0) { t += *p; *q++ = *p++ ^ t; } return t; }
static __attribute__((noinline)) int clamp(int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; }
int main(void) {
  unsigned h = 7;
  for(int i = 0; i < 144; i++) { a[0][i] = i * 37 - 2000; b[0][i] = 900 - i * 13; }
  for(int i = 0; i < 200; i++) { s[i] = i * 29; }
  for(int k = 0; k < 8; k++) {
    mul(); h += bytes(s, u, 200 - k);
    for(int i = 0; i < 144; i++) { h = h * 33 ^ clamp(c[0][i], -30000, 30000); a[0][i] += c[0][i] >> 7; }
    for(int i = 0; i < 200; i++) { h = (h << 5 | h >> 27) + u[i]; }
  }
  result(h);
  return 0;
}
