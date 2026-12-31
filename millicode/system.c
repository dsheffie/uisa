// System-state instructions.

// the common end of an instruction with nothing to do (NOP forms, STOP)
entry void exit(void) { done(__next_pc()); }

// MOVE from SR / from CCR / to CCR / to SR, and MOVE USP
entry void move_sr(void) {
  u32 op = __opword();
  u32 ea = op & 0x3f;
  u32 npc = __next_pc();
  u32 v;
  switch ((op >> 9) & 7) {
    case 0:                              // 40c0: from SR
      privileged();
      v = __rdccr() | __rdg(GSR);
      break;
    case 1:                              // 42c0: from CCR
      v = __rdccr();
      break;
    case 2:                              // 44c0: to CCR
      __wrccr(src_word(op, __ext01(), __ext23(), npc));
      done(npc);
    case 3:                              // 46c0: to SR
      privileged();
      set_sr(src_word(op, __ext01(), __ext23(), npc));
      done(npc);
    case 7:                              // 4e6x: USP
      privileged();
      if (op & 8) __wrg(A0 + (op & 7), __csrr(CSR_USP));
      else __csrw(CSR_USP, __rdg(A0 + (op & 7)));
      done(npc);
    default: __brk(1);
  }
  if (ea < 8) {
    __wrg(ea, __mrg16(__rdg(ea), v));
    done(npc);
  }
  ea_res r = ea_addr(ea, 2, 2, __ext01(), __ext23(), npc);
  __st_16_gd(r.addr, v);
  commit_an(ea, 2, r.addr);
  done(r.next_pc);
}

// ORI / ANDI / EORI #imm to CCR (byte) or SR (word, privileged)
entry void logic_sr(void) {
  u32 op = __opword();
  u32 imm = __ext01() >> 16;
  u32 sr = __rdccr();
  u32 to_sr = op & 0x40;
  if (to_sr) {
    privileged();
    sr |= __rdg(GSR);
  }
  u32 k = (op >> 9) & 7;                 // 0 = OR, 1 = AND, 5 = EOR
  if (k == 0) sr = sr | imm;
  else if (k == 1) sr = sr & imm;
  else sr = sr ^ imm;
  if (to_sr) set_sr(sr);
  else __wrccr(sr);
  done(__next_pc());
}

// A control register by its code's bit 11 and bits 2:0. The active stack
// pointer, MSP or ISP by M, is in a7.
inline u32 ctl_reg_read(u32 k) {
  switch (k & 15) {
    case 0: return __csrr(CSR_SFC);
    case 1: return __csrr(CSR_DFC);
    case 2: return __csrr(CSR_CACR);
    case 3: return __csrr(CSR_TC);
    case 4: return __csrr(CSR_ITT0);
    case 5: return __csrr(CSR_ITT1);
    case 6: return __csrr(CSR_DTT0);
    case 7: return __csrr(CSR_DTT1);
    case 8: return __csrr(CSR_USP);
    case 9: return __csrr(CSR_VBR);
    case 11: return (__rdg(GSR) & SR_M) ? __rdg(A7) : __csrr(CSR_MSP);
    case 12: return (__rdg(GSR) & SR_M) ? __csrr(CSR_ISP) : __rdg(A7);
    case 13: return __csrr(CSR_MMUSR);
    case 14: return __csrr(CSR_URP);
    case 15: return __csrr(CSR_SRP);
    default: __brk(1);
  }
  return 0;
}
inline void ctl_reg_write(u32 k, u32 v) {
  switch (k & 15) {
    case 0: __csrw(CSR_SFC, v); break;
    case 1: __csrw(CSR_DFC, v); break;
    case 2: __csrw(CSR_CACR, v); break;
    case 3: __csrw(CSR_TC, v); break;
    case 4: __csrw(CSR_ITT0, v); break;
    case 5: __csrw(CSR_ITT1, v); break;
    case 6: __csrw(CSR_DTT0, v); break;
    case 7: __csrw(CSR_DTT1, v); break;
    case 8: __csrw(CSR_USP, v); break;
    case 9: __csrw(CSR_VBR, v); break;
    case 11:
      if (__rdg(GSR) & SR_M) __wrg(A7, v);
      else __csrw(CSR_MSP, v);
      break;
    case 12:
      if (__rdg(GSR) & SR_M) __csrw(CSR_ISP, v);
      else __wrg(A7, v);
      break;
    case 13: __csrw(CSR_MMUSR, v); break;
    case 14: __csrw(CSR_URP, v); break;
    case 15: __csrw(CSR_SRP, v); break;
    default: __brk(1);
  }
}

// MOVEC Rc,Rn (4e7a) and MOVEC Rn,Rc (4e7b)
entry void movec(void) {
  privileged();
  u32 ext = __ext01() >> 16;
  u32 rn = ext >> 12;                    // 0-7 Dn, 8-15 An
  if (ext & 0x7f8) __gfault(4);          // codes 000-007 and 800-807 but 802
  u32 k = ((ext >> 8) & 8) | (ext & 7);
  if (k == 10) __gfault(4);
  if (__opword() & 1) ctl_reg_write(k, __rdg(rn));
  else __wrg(rn, ctl_reg_read(k));
  done(__next_pc());
}

// RESET (privileged): hold the reset output for 512 cycles (M68040 UM 7.10).
// Only the pin: no register, cache or ATC of the processor changes. The
// decrements are one dependence chain, so they take at least a cycle each,
// and both CSR writes serialize.
entry void reset_insn(void) {
  privileged();
  __cpush(0, 0);                         // no cache: only wait for the older stores
  __csrw(CSR_RSTO, 1);
  for (u32 n = 512; n != 0; n = n - 1) {}
  __csrw(CSR_RSTO, 0);
  done(__next_pc());
}
