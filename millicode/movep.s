; Millicode for MOVEP.  Entry convention as in system.s.

; ---------------------------------------------------------------------------
; MOVEP (d16,Ay),Dx / Dx,(d16,Ay): bytes at every other address, high byte
; first.  A fault restarts it, so it may store its first bytes again.
; ---------------------------------------------------------------------------
movep:
        andi    x5, x1, 7
        addi    x5, x5, 8               ; Ay
        rdg     x10, x5
        srli    x6, x2, 16
        sext16  x6, x6
        add     x10, x10, x6
        srli    x8, x1, 9
        andi    x8, x8, 7               ; Dx
        rdg     x11, x8
        andi    x5, x1, 0x40            ; .L
        andi    x6, x1, 0x80            ; Dx to memory
        b.ne    x6, x0, movep_st
        ld.8u.gd x12, 0(x10)
        ld.8u.gd x13, 2(x10)
        slli    x12, x12, 8
        or      x12, x12, x13
        b.ne    x5, x0, movep_ld_l
        mrg16   x12, x11, x12
        wrg     x8, x12
        jal     x0, exit
movep_ld_l:
        ld.8u.gd x13, 4(x10)
        ld.8u.gd x14, 6(x10)
        slli    x12, x12, 8
        or      x12, x12, x13
        slli    x12, x12, 8
        or      x12, x12, x14
        wrg     x8, x12
        jal     x0, exit
movep_st:
        b.eq    x5, x0, movep_st_w
        srli    x12, x11, 24
        st.8.gd x12, 0(x10)
        srli    x12, x11, 16
        st.8.gd x12, 2(x10)
        addi    x10, x10, 4
movep_st_w:
        srli    x12, x11, 8
        st.8.gd x12, 0(x10)
        st.8.gd x11, 2(x10)
        jal     x0, exit
