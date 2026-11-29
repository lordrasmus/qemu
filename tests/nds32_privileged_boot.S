	.section .text
	.globl _start
_start:
	movi $r8, #0
	sethi $r9, #0xf0300
	ori $r9, $r9, #0x20

	/* PSW.POM == 1 in kernel mode. */
	mfsr $r1, $psw
	andi $r1, $r1, #0x8
	beqz $r1, 1f
	j 2f
1:	ori $r8, $r8, #0x1
2:
	/* CPU_VER is the modelled N13 value. */
	mfsr $r1, $cpu_ver
	sethi $r2, #0xd0c0
	ori $r2, $r2, #0x003
	beq $r1, $r2, 3f
	ori $r8, $r8, #0x2
3:
	/* IVB writes base and ESZ; both must read back. */
	sethi $r1, #0x20004
	mtsr $r1, $ivb
	mfsr $r2, $ivb
	beq $r1, $r2, 4f
	ori $r8, $r8, #0x4
4:
	/* setgie.e / setgie.d toggle PSW.GIE. */
	setgie.e
	mfsr $r1, $psw
	andi $r1, $r1, #1
	beqz $r1, 5f
	j 6f
5:	ori $r8, $r8, #0x8
6:
	setgie.d
	mfsr $r1, $psw
	andi $r1, $r1, #1
	beqz $r1, 7f
	ori $r8, $r8, #0x10
7:
	/* CCTL tag read returns zero; maintenance forms must decode. */
	cctl $r4, $r2, l1d_ix_rtag
	or $r8, $r8, $r4
	cctl l1d_invalall
	cctl $r2, l1d_va_wb, 1level
	/* TLB maintenance must decode. */
	tlbop flushall

	/* Print failure mask as six binary digits. */
	movi $r1, #0x4e
	swi $r1, [$r9]
	movi $r1, #0x50
	swi $r1, [$r9]
	movi $r1, #0x52
	swi $r1, [$r9]
	movi $r1, #0x56
	swi $r1, [$r9]
	movi $r5, #0x30
	andi $r4, $r8, #0x20
	beqz $r4, 11f
	addi $r5, $r5, #1
11:	swi $r5, [$r9]
	movi $r5, #0x30
	andi $r4, $r8, #0x10
	beqz $r4, 12f
	addi $r5, $r5, #1
12:	swi $r5, [$r9]
	movi $r5, #0x30
	andi $r4, $r8, #0x8
	beqz $r4, 13f
	addi $r5, $r5, #1
13:	swi $r5, [$r9]
	movi $r5, #0x30
	andi $r4, $r8, #0x4
	beqz $r4, 14f
	addi $r5, $r5, #1
14:	swi $r5, [$r9]
	movi $r5, #0x30
	andi $r4, $r8, #0x2
	beqz $r4, 15f
	addi $r5, $r5, #1
15:	swi $r5, [$r9]
	movi $r5, #0x30
	andi $r4, $r8, #0x1
	beqz $r4, 16f
	addi $r5, $r5, #1
16:	swi $r5, [$r9]
	movi $r1, #0x0a
	swi $r1, [$r9]
	/* Exercise the privileged IT jump form after reporting. */
	sethi $r7, #0xc
	ori $r7, $r7, #0x134
	jral.iton $r7, $r7
	mfsr $r1, $psw
	andi $r1, $r1, #0x40
	beqz $r1, 10f
	j 11f
10:	j 10b
11:	movi $r2, #0x40
	xor $r1, $r1, $r2
	mtsr $r1, $psw
	standby wait_done
12:	j 12b
