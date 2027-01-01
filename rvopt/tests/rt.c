/* The little a bare-metal test program needs: start.S checksums __console, where printf leaves its first value */
#include <stdarg.h>
unsigned char __console[4];
unsigned __console_len = 4;
void result(unsigned x) { __console[0] = x >> 24; __console[1] = x >> 16; __console[2] = x >> 8; __console[3] = x; }
int printf(const char *f, ...) {		/* csmith's "checksum = %llx" */
  va_list v;
  va_start(v, f);
  result(va_arg(v, unsigned long long));
  va_end(v);
  return 0;
}
void *memcpy(void *d, const void *s, unsigned n) { char *a = d; const char *b = s; while(n--) { *a++ = *b++; } return d; }
void *memset(void *d, int c, unsigned n) { char *a = d; while(n--) { *a++ = c; } return d; }
void *memmove(void *d, const void *s, unsigned n) {
  char *a = d;
  const char *b = s;
  if(a < b) { while(n--) { *a++ = *b++; } }
  else { while(n--) { a[n] = b[n]; } }
  return d;
}
int strcmp(const char *a, const char *b) { for(; *a == *b && *a; a++, b++) { } return *(const unsigned char*)a - *(const unsigned char*)b; }
