/* locals reached through pointers: an address in the middle of an array is used to walk down it */
void result(unsigned);
static __attribute__((noinline)) int down(int a, int b, int c, int d, int n) {
  int v[4] = {a, b, c, d}, s = 0;
  const int *p = &v[3];
  do { s = s * 3 + *p--; } while(--n);
  return s;
}
static __attribute__((noinline)) void fill(int *end, int n) { while(n--) { *--end = n * 5 + 1; } }
static __attribute__((noinline)) int filled(int n) {
  int v[6];
  v[0] = 7; v[1] = 8;
  fill(v + 6, n);
  return v[0] * 100 + v[1] * 10 + v[2] + v[5];
}
int main(void) {
  unsigned h = 1;
  for(int i = 0; i < 50; i++) { h = h * 31 + down(i, h, 3, i * i, 1 + (i & 3)); h = h * 31 + filled(i % 7); }
  result(h);
  return 0;
}
