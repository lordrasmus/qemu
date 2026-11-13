	.section .text.start, "ax"
	.global _start
_start:
	mrs	r0, cpsr
	bic	r0, r0, #0x1f
	orr	r0, r0, #0xd3		@ SVC, IRQ/FIQ off
	msr	cpsr_c, r0
	ldr	sp, =0x000f0000
	bl	main_
1:	b	1b
