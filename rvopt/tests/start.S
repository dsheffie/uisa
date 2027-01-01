	.section .text.start,"ax"
	.globl	_start
	.type _start,@function
_start:	lui	sp, %hi(__stack_top)
	addi	sp, sp, %lo(__stack_top)
	call	main
	lui	a0, %hi(__console)
	addi	a0, a0, %lo(__console)
	lui	a1, %hi(__console_len)
	lw	a1, %lo(__console_len)(a1)
	li	a2, 0
	li	a4, 0
1:	lbu	a3, 0(a0)
	slli	a5, a2, 5
	add	a2, a2, a5
	add	a2, a2, a3
	addi	a0, a0, 1
	addi	a4, a4, 1
	bne	a4, a1, 1b
	ebreak
	.size _start,.-_start
