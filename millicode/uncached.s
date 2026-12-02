; Uncached instructions (m68k docs/FE68K.md "Uncached instructions in
; millicode"). The front end enters these routines for a 68k instruction
; that reached uncached memory: after the core's B0 trap (GFAULT_FLOW, no
; access made) and, once its pc is learned, at decode. They replace B0's
; serialized re-run of the PLA flow.
;
; Each access is a one-uop word. A word is its own ICQ instruction, and a
; guest access that is the first uop of its instruction waits for the ROB
; head and never traps (B0's rule), so every access happens exactly once,
; in program order. A misaligned or page-crossing access takes the MA
; re-run of its own word (earlier words have retired: an earlier device
; read is not repeated). An access fault takes W5's assist, which re-runs
; the whole instruction, as q800sim does (its RTE re-executes the
; instruction and repeats an earlier device access). Faults before commits:
; the flags, the destination register and the (An)+ / -(An) updates are
; written after the last access.

; ---------------------------------------------------------------------------
; MOVE.B / .W / .L <ea>,<ea> (not MOVEA: the front end sends only MOVEs with
; a data-alterable destination). NZ from the value, VC cleared, X unchanged.
; Registers: x21 size in bytes; x11 the value; x7 / x8 / x9 the source's
; (An)+ / -(An) update (x9 = 1: x7 into register x8); x27 x4 before the
; source's EA (a full-format extension word lengthens x4).
; A destination whose base or index is the source's updated An sees the
; update (from x7, or adjusted by its step: no register is written before
; the last access).
; ---------------------------------------------------------------------------
unc_move:
        add     x9, x0, x0
        add     x7, x0, x0
        add     x8, x0, x0
        srli    x5, x1, 12
        andi    x5, x5, 3               ; size code: 1 = B, 3 = W, 2 = L
        addi    x21, x0, 1
        addi    x6, x0, 3
        b.ne    x5, x6, unc_move_nw
        addi    x21, x0, 2
unc_move_nw:
        addi    x6, x0, 2
        b.ne    x5, x6, unc_move_nl
        addi    x21, x0, 4
unc_move_nl:
        andi    x20, x1, 0x3f           ; the source EA
        addi    x22, x0, 2              ; its extension words at offset 2
        add     x27, x4, x0
        srli    x6, x20, 3              ; mode
        b.eq    x6, x0, unc_move_sdn
        addi    x16, x0, 1
        b.eq    x6, x16, unc_move_san
        addi    x16, x0, 0x3c
        b.eq    x20, x16, unc_move_simm
        call    ea_addr                 ; x23 = the source address
        add     x9, x26, x0
        b.eq    x26, x0, unc_move_sld
        add     x7, x24, x0             ; the (An)+ / -(An) paths wrote x24 and x25
        add     x8, x25, x0
unc_move_sld:
        call    unc_load                ; x11 = [x23], x21 bytes
        jal     x0, unc_move_dst
unc_move_sdn:
        andi    x16, x20, 7
        rdg     x11, x16
        jal     x0, unc_move_dst
unc_move_san:
        andi    x16, x20, 7
        addi    x16, x16, 8
        rdg     x11, x16
        jal     x0, unc_move_dst
unc_move_simm:
        call    get_ext                 ; x18 = the word at offset 2
        add     x11, x18, x0
        addi    x16, x0, 4
        b.ne    x21, x16, unc_move_dst
        slli    x11, x11, 16
        addi    x22, x0, 4
        call    get_ext
        or      x11, x11, x18
; the destination: its extension words follow the source's
unc_move_dst:
        call    unc_extlen              ; x16 = the source's brief-format extension bytes
        addi    x22, x16, 2
        sub     x16, x4, x27            ; plus a full-format word's extra length
        add     x22, x22, x16
        srli    x20, x1, 3
        andi    x20, x20, 0x38          ; destination mode (bits 8:6) to 5:3
        srli    x16, x1, 9
        andi    x16, x16, 7             ; destination register (bits 11:9)
        or      x20, x20, x16
        srli    x6, x20, 3
        b.eq    x6, x0, unc_move_ddn
        b.eq    x9, x0, unc_move_dea    ; no source update: the plain EA
        addi    x16, x0, 6
        b.eq    x6, x16, unc_move_d6
        addi    x16, x0, 7
        b.eq    x6, x16, unc_move_dea   ; absolute: no register
        call    ea_addr                 ; (An), (An)+, -(An), d16(An)
        ; the source updated an An: a destination on the same An sees the
        ; updated value (the source EA is complete first)
        andi    x16, x20, 7
        addi    x16, x16, 8
        b.ne    x16, x8, unc_move_store
        rdg     x17, x8
        sub     x17, x7, x17            ; the update's step
        add     x23, x23, x17
        b.eq    x26, x0, unc_move_store
        add     x24, x24, x17           ; the destination's own update, from the updated An
        jal     x0, unc_move_store
unc_move_dea:
        call    ea_addr                 ; x23 = the destination address (x24-x26 its update)
        jal     x0, unc_move_store
; d8(An,Xi) / full format after an (An)+ / -(An) source: ea_index from the
; base, the updated An when it is the source's. An index that is the
; updated An adds its scaled step: to the base (plain and pre-indexed: the
; index is added before any indirection) or to the result (post-indexed)
unc_move_d6:
        add     x10, x0, x0             ; added after ea_index (post-indexed)
        andi    x16, x20, 7
        addi    x16, x16, 8
        rdg     x23, x16
        b.ne    x16, x8, unc_move_d6x
        add     x23, x7, x0
unc_move_d6x:
        call    get_ext                 ; x18 = the extension word (at x22)
        srli    x13, x18, 12            ; Xi: 0-7 Dn, 8-15 An
        b.ne    x13, x8, unc_move_d6go
        andi    x14, x18, 0x100
        b.eq    x14, x0, unc_move_d6i   ; brief format: the index is used
        andi    x13, x18, 0x40          ; IS: index suppressed
        b.ne    x13, x0, unc_move_d6go
unc_move_d6i:
        rdg     x13, x8                 ; Xi's old value
        add     x15, x7, x0             ; and its updated one
        andi    x17, x18, 0x800
        b.ne    x17, x0, unc_move_d6l
        sext16  x13, x13                ; Xi.W
        sext16  x15, x15
unc_move_d6l:
        sub     x15, x15, x13
        srli    x13, x18, 9
        andi    x13, x13, 3
        sll     x15, x15, x13           ; times the scale
        b.eq    x14, x0, unc_move_d6pre
        andi    x13, x18, 7             ; full format, I/IS: 0 no indirection,
        b.eq    x13, x0, unc_move_d6post ; 1-3 pre-indexed, 5-7 post-indexed
        andi    x13, x18, 4
        b.ne    x13, x0, unc_move_d6post
        andi    x13, x18, 0x80          ; pre-indexed: to the base, unless suppressed
        b.eq    x13, x0, unc_move_d6pre
        brk     7                       ; [bd, Xi] with Xi the updated An, base suppressed: not handled
unc_move_d6post:
        add     x10, x15, x0
        jal     x0, unc_move_d6go
unc_move_d6pre:
        add     x23, x23, x15
unc_move_d6go:
        add     x26, x0, x0             ; (no destination update for commit_an)
        call    ea_index
        add     x23, x23, x10
unc_move_store:
        call    unc_store               ; [x23] = x11, x21 bytes
        call    unc_flags
        call    unc_commit_src
        call    commit_an
        jal     x0, exit
unc_move_ddn:
        andi    x16, x20, 7
        rdg     x12, x16
        addi    x6, x0, 1
        b.ne    x21, x6, unc_move_ddn_nb
        mov.8   x12, x11
        jal     x0, unc_move_ddn_w
unc_move_ddn_nb:
        addi    x6, x0, 2
        b.ne    x21, x6, unc_move_ddn_l
        mov.16  x12, x11
        jal     x0, unc_move_ddn_w
unc_move_ddn_l:
        mov.32  x12, x11
unc_move_ddn_w:
        call    unc_commit_src
        andi    x16, x20, 7
        wrg     x16, x12
        jal     x0, exit

; x11 = the x21-byte operand at x23 (zero-extended)
unc_load:
        addi    x6, x0, 1
        b.eq    x21, x6, unc_load_b
        addi    x6, x0, 2
        b.eq    x21, x6, unc_load_w
        ld.32.gd x11, 0(x23)
        ret
unc_load_w:
        ld.16u.gd x11, 0(x23)
        ret
unc_load_b:
        ld.8u.gd x11, 0(x23)
        ret

; [x23] = the low x21 bytes of x11
unc_store:
        addi    x6, x0, 1
        b.eq    x21, x6, unc_store_b
        addi    x6, x0, 2
        b.eq    x21, x6, unc_store_w
        st.32.gd x11, 0(x23)
        ret
unc_store_w:
        st.16.gd x11, 0(x23)
        ret
unc_store_b:
        st.8.gd x11, 0(x23)
        ret

; NZ from the low x21 bytes of x11, VC cleared (MOVE / TST)
unc_flags:
        addi    x6, x0, 1
        b.eq    x21, x6, unc_flags_b
        addi    x6, x0, 2
        b.eq    x21, x6, unc_flags_w
        mov.32  x0, x11
        ret
unc_flags_w:
        mov.16z x0, x11
        ret
unc_flags_b:
        mov.8z  x0, x11
        ret

; the source's (An)+ / -(An) update (x9 = 1: register x8 = x7)
unc_commit_src:
        b.eq    x9, x0, unc_commit_src_done
        wrg     x8, x7
unc_commit_src_done:
        ret

; x16 = the brief-format extension bytes of EA x20 (x21 bytes for #imm)
unc_extlen:
        srli    x16, x20, 3
        addi    x17, x0, 5
        b.ltu   x16, x17, unc_extlen_0  ; Dn, An, (An), (An)+, -(An)
        addi    x17, x0, 7
        b.ne    x16, x17, unc_extlen_2  ; d16(An), d8(An,Xi)
        andi    x16, x20, 7
        addi    x17, x0, 1
        b.eq    x16, x17, unc_extlen_4  ; abs.L
        addi    x17, x0, 4
        b.ne    x16, x17, unc_extlen_2  ; abs.W, d16(PC), d8(PC,Xi)
        b.ne    x21, x17, unc_extlen_2  ; #imm .B / .W
unc_extlen_4:
        addi    x16, x0, 4
        ret
unc_extlen_2:
        addi    x16, x0, 2
        ret
unc_extlen_0:
        add     x16, x0, x0
        ret
