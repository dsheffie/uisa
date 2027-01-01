/* Must be refused: setjmp returns twice, and longjmp takes sp and the saved registers from memory. */
void result(unsigned);
int setjmp(unsigned *) __attribute__((returns_twice));
void longjmp(unsigned *, int) __attribute__((noreturn));
#define REGS(OP) #OP " ra,0(a0)\n" #OP " s0,4(a0)\n" #OP " s1,8(a0)\n" #OP " s2,12(a0)\n" #OP " s3,16(a0)\n" \
  #OP " s4,20(a0)\n" #OP " s5,24(a0)\n" #OP " s6,28(a0)\n" #OP " s7,32(a0)\n" #OP " s8,36(a0)\n" #OP " s9,40(a0)\n" \
  #OP " s10,44(a0)\n" #OP " s11,48(a0)\n" #OP " sp,52(a0)\n"
__asm__(".text\n.globl setjmp\n.type setjmp,@function\nsetjmp:\n" REGS(sw) "li a0,0\nret\n.size setjmp,.-setjmp\n"
        ".globl longjmp\n.type longjmp,@function\nlongjmp:\n" REGS(lw) "seqz a0,a1\nadd a0,a0,a1\nret\n.size longjmp,.-longjmp\n");
static unsigned jb[14];
volatile int jump;		/* 0: the check run never gets to longjmp, so this must be seen in the code */
static __attribute__((noinline)) void deep(int n, int v) { if(n == 0) { if(jump) { longjmp(jb, v); } return; } deep(n - 1, v + n); }
int main(void) {
  volatile unsigned h = 1;
  for(volatile int i = 1; i < 20; i++) {
    int r = setjmp(jb);
    if(r == 0) { deep(i & 3, i); }
    h = h * 31 + r;
  }
  result(h);
  return 0;
}
