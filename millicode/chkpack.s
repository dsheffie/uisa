; Millicode for CHK, CHK2 / CMP2, PACK and UNPK.  Entry convention as in
; system.s.

; ---------------------------------------------------------------------------
; CHK.W / CHK.L <ea>,Dn: trap (vector 6, format 2) if Dn < 0 or Dn > <ea>,
; signed.  N is set or cleared by the failing compare and kept when in
; bounds; Z = (Dn == 0), V = C = 0, as q800sim (all but N undefined).
; ---------------------------------------------------------------------------
chk:
        andi    x5, x1, 0x80            ; .W
        b.eq    x5, x0, chk_l
        call    src_word
        sext16  x11, x10
        call    chk_dn
        sext16  x12, x12
        jal     x0, chk_test
chk_l:
        srli    x5, x1, 3
        andi    x5, x5, 7
        b.eq    x5, x0, chk_l_dn
        andi    x20, x1, 0x3f
        add     x11, x2, x0             ; #imm: the two extension words
        addi    x6, x0, 0x3c
        b.eq    x20, x6, chk_l_reg
        addi    x21, x0, 4
        addi    x22, x0, 2
        call    ea_addr
        ld.32.gd x11, 0(x23)
        call    commit_an
        jal     x0, chk_l_reg
chk_l_dn:
        andi    x6, x1, 7
        rdg     x11, x6
chk_l_reg:
        call    chk_dn
chk_test:                               ; x12 = Dn, x11 = the bound, both 32 bits
        rdccr   x13
        andi    x13, x13, 0x18          ; X, N
        b.ne    x12, x0, chk_nz
        ori     x13, x13, 4
chk_nz:
        b.lt    x12, x0, chk_neg
        b.lt    x11, x12, chk_above
        wrccr   x13
        jal     x0, exit
chk_neg:
        ori     x13, x13, 8
        jal     x0, chk_trap
chk_above:
        andi    x13, x13, 0x14
chk_trap:
        wrccr   x13
        add     gpc, x4, x0             ; the next instruction is stacked
        gfault  6
chk_dn:
        srli    x12, x1, 9
        andi    x12, x12, 7
        rdg     x12, x12
        ret

; ---------------------------------------------------------------------------
; CMP2 / CHK2 <ea>,Rn: Z = Rn equals a bound, C = Rn outside them (N and V,
; undefined, are kept); CHK2 traps on C.  The bounds and a Dn sign-extend to
; 32 bits, an An is whole.  Outside is (Rn - lower) > (upper - lower),
; unsigned: one compare for signed and for unsigned bounds.
; ---------------------------------------------------------------------------
chk2:
        srli    x10, x2, 16             ; extension word
        srli    x8, x10, 12             ; Rn index 0-15
        srli    x9, x1, 9
        andi    x9, x9, 3               ; size: 0 = B, 1 = W, 2 = L
        addi    x6, x0, 1
        sll     x21, x6, x9
        andi    x20, x1, 0x3f
        addi    x22, x0, 4
        call    ea_addr
        rdg     x13, x8
        slti    x14, x8, 8              ; Rn is a Dn
        b.eq    x9, x0, chk2_b
        b.eq    x9, x6, chk2_w
        ld.32.gd x11, 0(x23)
        ld.32.gd x12, 4(x23)
        jal     x0, chk2_test
chk2_w:
        ld.16s.gd x11, 0(x23)
        ld.16s.gd x12, 2(x23)
        b.eq    x14, x0, chk2_test
        sext16  x13, x13
        jal     x0, chk2_test
chk2_b:
        ld.8s.gd x11, 0(x23)
        ld.8s.gd x12, 1(x23)
        b.eq    x14, x0, chk2_test
        sext8   x13, x13
chk2_test:
        rdccr   x15
        andi    x15, x15, 0x1a          ; X, N, V
        b.eq    x13, x11, chk2_z
        b.ne    x13, x12, chk2_nz
chk2_z:
        ori     x15, x15, 4
chk2_nz:
        sub     x13, x13, x11
        sub     x12, x12, x11
        sltu    x12, x12, x13           ; outside
        or      x15, x15, x12
        wrccr   x15
        srli    x10, x10, 11            ; CHK2
        and     x10, x10, x12
        b.eq    x10, x0, chk2_exit
        add     gpc, x4, x0
        gfault  6
chk2_exit:
        jal     x0, exit

; ---------------------------------------------------------------------------
; PACK / UNPK Dy,Dx,#adj and -(Ay),-(Ax),#adj.  The flags are unaffected.
; Both registers are written after the store, so a fault restarts it.
; ---------------------------------------------------------------------------
pack:
        call    pack_regs
        b.ne    x7, x0, pack_mem
        rdg     x11, x8
        add     x11, x11, x10
        call    pack_byte
        rdg     x12, x9
        mrg8    x12, x12, x11
        wrg     x9, x12
        jal     x0, exit
pack_mem:
        rdg     x23, x8                 ; Ay
        addi    x23, x23, -2
        ld.16u.gd x11, 0(x23)
        add     x11, x11, x10
        call    pack_byte
        call    pack_ax                 ; x24 = Ax
        addi    x21, x0, 1
        add     x25, x9, x0
        call    ea_incr
        sub     x24, x24, x17
        st.8.gd x11, 0(x24)
        jal     x0, pack_commit

unpk:
        call    pack_regs
        b.ne    x7, x0, unpk_mem
        rdg     x11, x8
        call    unpk_word
        rdg     x12, x9
        mrg16   x12, x12, x11
        wrg     x9, x12
        jal     x0, exit
unpk_mem:
        rdg     x23, x8                 ; Ay
        addi    x21, x0, 1
        add     x25, x8, x0
        call    ea_incr
        sub     x23, x23, x17
        ld.8u.gd x11, 0(x23)
        call    unpk_word
        call    pack_ax
        addi    x24, x24, -2
        st.16.gd x11, 0(x24)
pack_commit:
        wrg     x8, x23
        wrg     x9, x24                 ; (Ax last: it wins when Ay = Ax)
        jal     x0, exit

; x10 = the adjustment word, x7 = opword bit 3 (memory), x8 / x9 = the
; indices of y / x
pack_regs:
        srli    x10, x2, 16
        andi    x8, x1, 7
        srli    x9, x1, 9
        andi    x9, x9, 7
        andi    x7, x1, 8
        b.eq    x7, x0, pack_regs_done
        addi    x8, x8, 8
        addi    x9, x9, 8
pack_regs_done:
        ret
; x24 = Ax before its own decrement: Ay's new value when they are one register
pack_ax:
        add     x24, x23, x0
        b.eq    x8, x9, pack_ax_done
        rdg     x24, x9
pack_ax_done:
        ret
; x11 = digits 11:8 and 3:0 of x11 as a byte
pack_byte:
        srli    x12, x11, 4
        andi    x12, x12, 0xf0
        andi    x11, x11, 0xf
        or      x11, x11, x12
        ret
; x11 = the two digits of x11's byte as a word, plus x10
unpk_word:
        slli    x12, x11, 4
        andi    x12, x12, 0xf00
        andi    x11, x11, 0xf
        or      x11, x11, x12
        add     x11, x11, x10
        ret
