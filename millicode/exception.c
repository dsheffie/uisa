// 68040 exception processing: the exception and interrupt entry points, the
// instructions that raise exceptions (TRAP, TRAPV, TRAPcc, ILLEGAL, line A),
// and RTE.
//
// The order matters: the m68k core takes code from `exception` up to `trap`
// for exception entry (a fault there is a double fault; a gsr write there
// ends a trace), and from `interrupt` up to `trap` for interrupt entry.
//
// The frame's longwords at word (not longword) offsets -- the PC at 2, the
// format 2 address at 8 -- are stored and loaded as two words: a 68k stack
// pointer is only word-aligned in general (an exception frame alone moves it
// by 8 or 12), and an implementation may require natural alignment for a
// longword access.

// the SR to stack; then the supervisor stack (M's)
inline u32 exc_enter(void) {
  u32 gsr = __rdg(GSR);
  u32 sr = __rdccr() | gsr;
  if (!(gsr & SR_S)) {
    __csrw(CSR_USP, __rdg(A7));
    if (gsr & SR_M) __wrg(A7, __csrr(CSR_MSP));
    else __wrg(A7, __csrr(CSR_ISP));
  }
  return sr;
}

inline u32 exc_vector(u32 vector) { return __ld_32_gd(__csrr(CSR_VBR) + (vector << 2)); }

// move the stack pointer down by a frame's n bytes
inline void exc_push(u32 n) { __wrg(A7, __rdg(A7) - n); }

// a frame's first four words
inline void exc_frame(u32 sr, u32 pc, u32 fv) {
  __st_16_gd(__rdg(A7), sr);
  __st_16_gd(__rdg(A7) + 2, pc >> 16);
  __st_16_gd(__rdg(A7) + 4, pc);
  __st_16_gd(__rdg(A7) + 6, fv);
}

// Exception entry (spec/uisa.yaml, entry point `exception`), reached by
// gfault / gfaultr or a decode-time condition; the return stack is empty:
//   vector (128 + 11, an unimplemented FP operation, and 128 + 55, packed
//     decimal to memory, from fpd.c: the frame's address is the operand's,
//     in f14's low half)
//   pc: the PC to stack (gpc when the exception was raised: the
//     instruction's own address for faults, the next instruction for traps)
//   ia: the address of the instruction that raised it (format 2's address)
// An access fault (vector 2) takes its format 7 fields from the fault_* and
// wb* CSRs.
entry void exception(void) {
  u32 vector = __opword();
  u32 pc = __ext01();
  u32 ia = __ext23();
  u32 sr = exc_enter();
  __wrg(GSR, (__rdg(GSR) & (SR_M | SR_I)) | SR_S);   // M and the interrupt mask stay
  if (vector >= 10 && vector < 128) {    // the common format 0: TRAP, line A, ...
    u32 handler = exc_vector(vector);
    exc_push(8);
    exc_frame(sr, pc, vector << 2);
    done(handler);
  }
  u32 fp = vector & 0x80;
  vector = vector & 0x7f;
  u32 handler = exc_vector(vector);
  u32 fv = vector << 2;                  // the format in 15:12, the vector's offset
  if (fp) {
    fv |= 0x2000;
    if (vector == 55) fv |= 0x1000;
    ia = __fgetlo(14);
  } else if ((0x2e8 >> vector) & 1) {
    fv |= 0x2000;                        // 3 address error, 5 zero divide, 6 CHK, 7 TRAPV / TRAPcc, 9 trace
  }
  if (vector == 2) {                     // access error: format 7, 30 words
    exc_push(60);
    fv |= 0x7000;
    __st_32_gd(__rdg(A7) + 8, __csrr(CSR_FAULT_EA));
    __st_16_gd(__rdg(A7) + 12, __csrr(CSR_FAULT_STATUS));   // SSW
    __st_16_gd(__rdg(A7) + 14, __csrr(CSR_WB3_STATUS));
    __st_16_gd(__rdg(A7) + 16, __csrr(CSR_WB2_STATUS));
    __st_16_gd(__rdg(A7) + 18, 0);              // WB1S
    u32 fa = __csrr(CSR_FAULT_ADDR);
    __st_32_gd(__rdg(A7) + 20, fa);
    __st_32_gd(__rdg(A7) + 24, fa);             // WB3A
    __st_32_gd(__rdg(A7) + 28, __csrr(CSR_WB3_DATA));
    __st_32_gd(__rdg(A7) + 32, __csrr(CSR_WB2_ADDR));
    __st_32_gd(__rdg(A7) + 36, 0);              // WB2D
    __st_32_gd(__rdg(A7) + 40, 0);              // WB1A
    __st_32_gd(__rdg(A7) + 44, __csrr(CSR_FAULT_PD0));      // WB1D / PD0
    __st_32_gd(__rdg(A7) + 48, __csrr(CSR_FAULT_PD1));
    __st_32_gd(__rdg(A7) + 52, __csrr(CSR_FAULT_PD2));
    __st_32_gd(__rdg(A7) + 56, __csrr(CSR_FAULT_PD3));
  } else if (fv & 0x2000) {              // formats 2 and 3: six words
    exc_push(12);
    __st_16_gd(__rdg(A7) + 8, ia >> 16);
    __st_16_gd(__rdg(A7) + 10, ia);
  } else {
    exc_push(8);
  }
  exc_frame(sr, pc, fv);
  done(handler);
}

// Interrupt entry (spec entry point `interrupt`), taken at an instruction
// boundary: level, vector. Format 0 frame with the next PC. With M = 1 that
// frame goes on the master stack; M is cleared and a throwaway copy (format
// 1, S set in its SR: RTE goes on to the master stack from it) on the
// interrupt stack.
entry void interrupt(void) {
  u32 level = __opword();
  u32 vector = __ext01();
  u32 pc = __rdg(GPC);
  u32 m = __rdg(GSR) & SR_M;
  u32 sr = exc_enter();
  __wrg(GSR, (level << 8) | SR_S);
  u32 handler = exc_vector(vector);
  u32 fv = vector << 2;
  exc_push(8);
  if (m) {
    exc_frame(sr, pc, fv);
    __csrw(CSR_MSP, __rdg(A7));
    __wrg(A7, __csrr(CSR_ISP));
    exc_push(8);
    sr |= SR_S;
    fv |= 0x1000;
  }
  exc_frame(sr, pc, fv);
  done(handler);
}

entry void trap(void) { trap_after(__next_pc(), (__opword() & 15) + 32); }

entry void trapv(void) {
  if (__rdccr() & CCR_V) trap_after(__next_pc(), 7);
  done(__next_pc());
}

entry void trapcc(void) {
  if (cond_holds((__opword() >> 8) & 15)) trap_after(__next_pc(), 7);
  done(__next_pc());
}

entry void illegal_insn(void) { __gfault(4); }

entry void line_a(void) { __gfault(10); }

// RTE: formats 0, 1 (throwaway), 2, 3, 4 and 7 (access error; restarts the
// instruction; with SSW.CT set, a trace exception follows).
entry void rte(void) {
  privileged();
  for (;;) {
    u32 sr = __ld_16u_gd(__rdg(A7));
    u32 pc = __ld_16u_gd(__rdg(A7) + 2) << 16;
    pc = pc | __ld_16u_gd(__rdg(A7) + 4);
    u32 fmt = __ld_16u_gd(__rdg(A7) + 6) >> 12;
    if (fmt == 0 && !(pc & 1)) {         // the common one, first
      __wrg(A7, __rdg(A7) + 8);                 // before set_sr: it may switch to the user stack
      set_sr(sr);
      done(pc);
    }
    if (fmt == 1) {
      // A throwaway frame: pop it, load its SR and go on with the frame on the
      // stack that SR selects. Its words are read first: a fault there must
      // find A7 and SR unchanged.
      u32 next = __rdg(A7) + 8;                 // the same stack
      if ((sr ^ __rdg(GSR)) & (SR_S | SR_M)) {
        if (!(sr & SR_S)) next = __csrr(CSR_USP);
        else if (sr & SR_M) next = __csrr(CSR_MSP);
        else next = __csrr(CSR_ISP);
      }
      __ld_16u_gd(next);
      __ld_16u_gd(next + 6);
      __wrg(A7, __rdg(A7) + 8);
      set_sr(sr);
      continue;
    }
    if (fmt > 4 && fmt != 7) __gfault(14);   // format error
    // an odd pc: an address error, taken at the gexit with nothing done
    if (pc & 1) done(pc);
    u32 n = 8;
    if (fmt) n = 12;
    if (fmt == 4) n = 16;
    if (fmt == 7) {
      n = 60;                            // CM (MOVEM continuation) restarts the MOVEM
      if (__ld_16u_gd(__rdg(A7) + 12) & 0x2000) {   // CT: continue a trace
        u32 ia = __ld_32_gd(__rdg(A7) + 8);     // the traced instruction (read before the pop)
        __wrg(A7, __rdg(A7) + 60);
        set_sr(sr);
        exception(9, pc, ia);            // not a gfault: ia is the frame's, not this RTE's
      }
    }
    __wrg(A7, __rdg(A7) + n);
    set_sr(sr);
    done(pc);
  }
}
