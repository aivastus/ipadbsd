/*
 * Emulator harness for the Apple A5 trampoline payload.
 *
 * Used by tools/test-a5-qemu.py, which runs the payload under
 * qemu-system-arm.  The real loader hands the trampoline to 0x80008000 with
 * the caches in whatever state it leaves them; to exercise the trampoline's
 * cache maintenance this harness turns the MMU, D-cache and I-cache on
 * first, then enters the trampoline with the same registers.
 *
 * Runs from wherever the loader device places it (0x70000000); it only uses
 * PC-relative branches and literals, so its own address does not matter.
 */

	.syntax unified
	.arm

	.equ	TABLES,		0x70100000
	.equ	SVC_STACK,	0x70200000

	@ Address the harness enters after setting the hand-off registers.  The
	@ driver overrides this for payloads that are already at their final
	@ address; the default is the trampoline's load address.
#ifndef ENTRY_ADDR
#define ENTRY_ADDR 0x80008000
#endif

	.section .text.start, "ax", %progbits
	.global	a5_emu_start
a5_emu_start:
	cpsid	aif
	ldr	sp, =SVC_STACK

	@ Identity-map all 4 GiB with 1 MiB sections, normal write-back memory
	@ (TEX=0, C=1, B=1) with full access from domain 0.  Bits[1:0] = 0b10
	@ mark a section; 0xC0C alone would be a fault entry.
	ldr	r0, =TABLES
	ldr	r1, =0x00000C0E
	mov	r2, #0
	mov	r3, #4096
1:	orr	r4, r1, r2, lsl #20
	str	r4, [r0], #4
	add	r2, r2, #1
	subs	r3, r3, #1
	bne	1b

	mov	r0, #0
	mcr	p15, 0, r0, c2, c0, 2		@ TTBCR = 0
	ldr	r0, =TABLES
	mcr	p15, 0, r0, c2, c0, 0		@ TTBR0 = tables
	ldr	r0, =0x55555555
	mcr	p15, 0, r0, c3, c0, 0		@ DACR: all domains client
	dsb
	mcr	p15, 0, r0, c8, c7, 0		@ TLBIALL
	dsb
	isb

	mrc	p15, 0, r0, c1, c0, 0
	orr	r0, r0, #0x00000005		@ M | C
	orr	r0, r0, #0x00001000		@ I
	mcr	p15, 0, r0, c1, c0, 0
	isb
	mrc	p15, 0, r0, c1, c0, 0		@ read back: the bits must survive

	@ Fail loudly if the MMU or caches did not actually turn on.
	tst	r0, #0x00000005
	beq	9f
	tst	r0, #0x00001000
	beq	9f

	ldr	r1, =msg_on
	mov	r0, #4				@ SYS_WRITE0
	svc	#0x123456

	@ Hand-off registers the loader promises.
	mov	r0, #0
	mvn	r1, #0
	ldr	r2, =0x81000000			@ DTB
	ldr	r3, =ENTRY_ADDR
	bx	r3

9:	ldr	r1, =msg_off
	mov	r0, #4				@ SYS_WRITE0
	svc	#0x123456
	ldr	r1, =0x20023			@ ADP_Stopped_RunTimeErrorUnknown
	mov	r0, #0x18			@ SYS_EXIT
	svc	#0x123456
	b	.

	.align	2
msg_on:	.asciz	"a5emu: MMU, D-cache and I-cache enabled; entering image\n"
msg_off:
	.asciz	"a5emu: FAIL: MMU/caches did not stay enabled\n"
