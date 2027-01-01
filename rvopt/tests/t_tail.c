/* calls in tail position, direct and through pointers, with locals and saved registers around them */
void result(unsigned);
typedef unsigned (*op_t)(unsigned, unsigned);
static __attribute__((noinline)) unsigned add(unsigned a, unsigned b) { return a + b * 3; }
static __attribute__((noinline)) unsigned mix(unsigned a, unsigned b) { return (a ^ b) * 7 + 1; }
static __attribute__((noinline)) unsigned twice(unsigned a, unsigned b) { return mix(add(a, b), a); }
static const op_t ops[] = {add, mix, twice};
op_t hook = mix;
static __attribute__((noinline)) unsigned go(unsigned k, unsigned a) { return ops[k % 3](a, k); }
static __attribute__((noinline)) unsigned maybe(unsigned a, unsigned b) { unsigned t = twice(a, b) + twice(b, a); return hook ? hook(t, a) : t; }
int main(void) {
  unsigned h = 1;
  for(unsigned i = 0; i < 40; i++) { h = h * 31 + go(i, h); h = maybe(h, i); hook = ops[i % 3]; }
  result(h);
  return 0;
}
