/* a scanner: branches that repeat (jump threading), variable arguments, 64-bit sums, arguments on the stack */
#include <stdarg.h>
void result(unsigned);
static const char *const T[] = {"5012", "1234", "-874", "+122", "35.54400", ".1234500", "-110.700", "+0.64400", "5.500e+3", "-.123e-2", "T0.3e-1F", "-T.T++Tq", "1T3.4e4z", "34.0e-T^"};
enum { START, INT, FLOAT, EXP, SCI, BAD };
static __attribute__((noinline)) int scan(const char *p, unsigned *n) {
  int st = START;
  for(; *p && st != BAD; p++) {
    const int d = *p >= '0' && *p <= '9';
    switch(st) {
    case START: st = d || *p == '+' || *p == '-' ? INT : *p == '.' ? FLOAT : BAD; break;
    case INT: st = d ? INT : *p == '.' ? FLOAT : BAD; break;
    case FLOAT: st = d ? FLOAT : *p == 'e' || *p == 'E' ? EXP : BAD; break;
    case EXP: st = *p == '+' || *p == '-' ? SCI : BAD; break;
    default: st = d ? SCI : BAD; break;
    }
    n[st]++;
  }
  return st;
}
static __attribute__((noinline)) int sum(int n, ...) { va_list v; int t = 0; va_start(v, n); while(n--) { t = t * 3 + va_arg(v, int); } va_end(v); return t; }
static __attribute__((noinline)) int ten(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j) { return a - b + c * d - e + (f ^ g) - h + i * 5 - j * 11; }
int main(void) {
  unsigned n[6] = {0}, h = 1; unsigned long long q = 1;
  for(int k = 0; k < 400; k++) { const int s = scan(T[(k * 5 + (h & 3)) % 14], n); h = h * 17 + s; q += (unsigned long long)h * n[s]; }
  h ^= sum(12, 1, 2, 3, 4, 5, 6, 7, 8, 9, (int)n[1], (int)n[5], (int)h); h += ten(h, 2, 3, n[2], 5, 6, n[3], 8, 9, h >> 3);
  result(h ^ (unsigned)(q >> 32) ^ (unsigned)q);
  return 0;
}
