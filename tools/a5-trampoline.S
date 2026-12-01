/*
 * Relocating trampoline for the Apple A5 NetBSD payload.
 *
 * The existing loader places the payload at 0x80008000 and branches there.
 * NetBSD's kernel must run at 0x80000040, so this code moves it down before
 * entering it with the ARM boot registers (r0 = 0, r1 = ~0, r2 = DTB).
 *
 * Stage 1 runs at 0x80008000. It copies stage 2 to scratch RAM above the
 * destination and jumps there, because the copy overwrites 0x80008000
 * partway through and stage 1 must not be executing when that happens.
 *
 * Stage 2 runs from scratch, reads a parameter block placed by the payload
 * builder at 0x80008fe0, copies the kernel image down (destination is below
 * the source, so an ascending copy is overlap-safe) and branches to it.
 *
 * Position independent: only PC-relative branches and movw/movt immediates.
 */

	.syntax unified
	.arm

	.equ	SCRATCH,	0x80400000
	.equ	PARAMS,		0x80008fe0

	.section .text.start, "ax", %progbits
	.global	a5_trampoline_start
a5_trampoline_start:
	cpsid	if
	mov	r8, r2			@ keep the DTB pointer
	mov	r9, r0
	mov	r10, r1

	@ copy stage 2 to scratch
	adr	r0, a5_stage2
	adr	r1, a5_stage2_end
	movw	r3, #(SCRATCH & 0xffff)
	movt	r3, #(SCRATCH >> 16)
1:	ldr	r4, [r0], #4
	str	r4, [r3], #4
	cmp	r0, r1
	blo	1b

	@ make the copied stage 2 visible before running it
	movw	r5, #(SCRATCH & 0xffff)
	movt	r5, #(SCRATCH >> 16)
	mov	r6, r3			@ end of the copied code
	add	r6, r6, #31
	bic	r6, r6, #31
2:	mcr	p15, 0, r5, c7, c14, 1	@ clean+invalidate D-cache line (by VA)
	add	r5, r5, #32
	cmp	r5, r6
	blo	2b
	dsb
	mcr	p15, 0, r0, c7, c5, 0	@ invalidate I-cache
	dsb
	isb

	movw	r3, #(SCRATCH & 0xffff)
	movt	r3, #(SCRATCH >> 16)
	bx	r3

	.align	2
a5_stage2:
	@ r0 = source, r1 = destination, r2 = length in bytes
	movw	r3, #(PARAMS & 0xffff)
	movt	r3, #(PARAMS >> 16)
	ldr	r0, [r3, #4]
	ldr	r1, [r3, #8]
	ldr	r2, [r3, #12]
	mov	r7, r1			@ entry; the parameter block is copied over below
	mov	r11, r1			@ destination start
	add	r12, r1, r2		@ destination end

	cmp	r2, #16
	blo	32f
3:	ldmia	r0!, {r3-r6}
	stmia	r1!, {r3-r6}
	sub	r2, r2, #16
	cmp	r2, #16
	bhs	3b
32:	cmp	r2, #0
	beq	33f
34:	ldrb	r3, [r0], #1
	strb	r3, [r1], #1
	subs	r2, r2, #1
	bne	34b
33:

	@ make the relocated image visible before entering it
	mov	r3, r11
	bic	r3, r3, #31
	add	r4, r12, #31
	bic	r4, r4, #31
4:	mcr	p15, 0, r3, c7, c14, 1	@ clean+invalidate D-cache line (by VA)
	add	r3, r3, #32
	cmp	r3, r4
	blo	4b
	dsb
	mcr	p15, 0, r0, c7, c5, 0	@ invalidate I-cache
	dsb
	isb

	@ Checkpoint 9 (MAGENTA, rows 576..639): kernel relocated to 0x80000040,
	@ entering NetBSD right now.
	movw	r3, #0xc000
	movt	r3, #0x9f93		@ 0x9f6fc000 + 9 * 0x40000 = 0x9f93c000
	mov	r4, #0x10000		@ 64 * 1024 pixels
	movw	r5, #0x00ff
	movt	r5, #0xffff		@ 0xffff00ff opaque magenta
5:	str	r5, [r3], #4
	subs	r4, r4, #1
	bne	5b
	dsb

	@ enter the relocated kernel
	mov	r0, r9
	mov	r1, r10
	mov	r2, r8
	mov	r12, r7			@ entry, saved before the copy
	bx	r12
a5_stage2_end:
