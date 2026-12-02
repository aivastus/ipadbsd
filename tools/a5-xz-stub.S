/*
 * Bare-metal entry stub for direct kloader -> NetBSD XZ self-extraction.
 *
 * Linked at 0x9f000000 (unused 2 MiB iBootIm carveout 0x9f000000..0x9f1fffff).
 * Places an 8-entry ARM exception vector table at +0x00 and a5_xz_hdr at +0x20:
 *   +0x20: compressed_size
 *   +0x24: uncompressed_size
 *   +0x28: dest_addr (0x80000000)
 *   +0x2c: total_image_size (stub + inline payload)
 *   +0x30: sg_page_count (0 = inline, >0 = 2-pass RAM gather)
 *   +0x34: sg_session_id (nonce for 4 KB page tag)
 */

	.syntax unified
	.arch armv7-a
	.arm

#define	PL310_BASE	0x3e000000

	.section .text.start, "ax", %progbits
	.global _start
	.global a5_xz_hdr
	.global a5_mmu_enable
	.global a5_mmu_disable_and_jump

_start:
	b	reset_entry		@ +0x00 Reset
	b	fault_halt		@ +0x04 Undefined Instruction
	b	fault_halt		@ +0x08 SVC
	b	fault_halt		@ +0x0c Prefetch Abort
	b	fault_halt		@ +0x10 Data Abort
	b	fault_halt		@ +0x14 Hyp / Reserved
	b	fault_halt		@ +0x18 IRQ
	b	fault_halt		@ +0x1c FIQ

	.balign 4
a5_xz_hdr:
	.word	0		@ +0x20: compressed_size
	.word	0		@ +0x24: uncompressed_size
	.word	0x80000000	@ +0x28: dest_addr
	.word	0		@ +0x2c: total_image_size
	.word	0		@ +0x30: sg_page_count
	.word	0		@ +0x34: sg_session_id

reset_entry:
	cpsid	aif, #0x13	@ SVC mode, IRQ/FIQ/async-abort masked

	@ Park secondary cores (MPIDR & 0xff != 0)
	mrc	p15, 0, r0, c0, c0, 5
	tst	r0, #0xff
	bne	park_secondary

	@ Save entry SCTLR in r9; if D-cache was active, clean+invalidate L1
	@ BEFORE disabling SCTLR.C so we never discard dirty lines.
	mrc	p15, 0, r9, c1, c0, 0
	tst	r9, #4
	beq	1f
	bic	r0, r9, #4		@ clear C first
	bic	r0, r0, #0x800		@ clear Z
	mcr	p15, 0, r0, c1, c0, 0
	dsb	sy
	isb
	bl	l1_clean_inv_all
1:
	@ Sanitize SCTLR: clear M(0), A(1), C(2), Z(11), I(12), V(13), TRE(28), AFE(29), TE(30)
	mrc	p15, 0, r0, c1, c0, 0
	ldr	r1, =0x70003807
	bic	r0, r0, r1
	mcr	p15, 0, r0, c1, c0, 0
	dsb	sy
	isb

	@ Invalidate I-cache, BTB, and TLB
	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0	@ ICIALLU
	mcr	p15, 0, r0, c7, c5, 6	@ BPIALL
	mcr	p15, 0, r0, c8, c7, 0	@ TLBIALL
	dsb	sy
	isb

	@ On Cortex-A9 (MIDR part 0xc09), clean+invalidate+disable PL310 if active
	mrc	p15, 0, r0, c0, c0, 0
	ubfx	r0, r0, #4, #12
	movw	r1, #0xc09
	cmp	r0, r1
	bne	2f
	ldr	r0, =PL310_BASE
	ldr	r1, [r0, #0x100]	@ L2C_CTL
	tst	r1, #1
	beq	2f
	movw	r2, #0xffff		@ 16 ways
	str	r2, [r0, #0x7fc]	@ L2C_CLEAN_INV_WAY
3:	ldr	r1, [r0, #0x7fc]
	tst	r1, r2
	bne	3b
	mov	r1, #0
	str	r1, [r0, #0x730]	@ L2C_CACHE_SYNC
4:	ldr	r1, [r0, #0x730]
	tst	r1, #1
	bne	4b
	mov	r1, #0
	str	r1, [r0, #0x100]	@ L2C_CTL = 0
	dsb	sy
2:
	@ Install VBAR at current base (0x9f000000 after relocation if needed)
	adr	r4, _start
	mcr	p15, 0, r4, c12, c0, 0	@ VBAR
	isb

	@ Self-relocate to linked address 0x9f000000 only if loaded elsewhere
	@ (for non-overlapping load addresses such as 0x84000000 in QEMU tests)
	ldr	r5, =0x9f000000
	cmp	r4, r5
	beq	reloc_done
	ldr	r6, [r4, #0x2c]		@ total_image_size
	add	r6, r6, #3
	bic	r6, r6, #3
	mov	r0, r4
	mov	r1, r5
	add	r3, r4, r6
5:	cmp	r0, r3
	beq	6f
	ldr	r2, [r0], #4
	str	r2, [r1], #4
	b	5b
6:	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0	@ ICIALLU
	dsb	sy
	isb
	mcr	p15, 0, r5, c12, c0, 0	@ VBAR = 0x9f000000
	isb
	ldr	pc, =reloc_done

reloc_done:
	@ Zero .bss inside 0x9f024000..0x9f02ffff (never touches XNU DRAM!)
	ldr	r0, =_bss_start
	ldr	r1, =_bss_end
	mov	r2, #0
7:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	7b

	@ Stack inside 0x9f010000..0x9f01ffff (sp = 0x9f020000)
	ldr	sp, =0x9f020000
	bl	a5_xz_main

fault_halt:
park_secondary:
	wfe
	b	park_secondary

/*
 * Stackless L1 D-cache clean+invalidate by set/way (preserves r4, r5, r9, lr).
 */
l1_clean_inv_all:
	mov	r0, #0
	mcr	p15, 2, r0, c0, c0, 0	@ CSSELR = L1 D-cache
	isb
	mrc	p15, 1, r1, c0, c0, 0	@ CCSIDR
	and	r2, r1, #7
	add	r2, r2, #4		@ log2(line_len)
	movw	r3, #0x3ff
	and	r3, r3, r1, lsr #3	@ max way
	clz	r6, r3			@ way shift
	movw	r7, #0x7fff
	and	r7, r7, r1, lsr #13	@ max set
10:	mov	r8, r3
11:	mov	r12, r8, lsl r6
	orr	r12, r12, r7, lsl r2
	mcr	p15, 0, r12, c7, c14, 2	@ DCCISW
	subs	r8, r8, #1
	bge	11b
	subs	r7, r7, #1
	bge	10b
	dsb	sy
	bx	lr

/*
 * void a5_mmu_enable(uint32_t ttbr0)
 * 1. Invalidate L1 D-cache (DCISW) so post-S2R tag RAM garbage cannot corrupt.
 * 2. On Cortex-A9 (0xc09), set ACTLR.SMP (bit 6) | FW (bit 0) so L1 D-cache
 *    allocation actually works on real Cortex-A9 MPCore!
 * 3. Enable identity-mapped L1 section MMU with DACR = Client (0x1),
 *    TTBR0 = ttbr0 | 0x40 (Inner WB-WA, Outer Non-Cacheable), SCTLR M|C|Z|I.
 */
a5_mmu_enable:
	push	{r4-r11, lr}
	mov	r10, r0			@ save ttbr0

	@ Invalidate L1 D-cache (DCISW)
	mov	r0, #0
	mcr	p15, 2, r0, c0, c0, 0
	isb
	mrc	p15, 1, r1, c0, c0, 0
	and	r2, r1, #7
	add	r2, r2, #4
	movw	r4, #0x3ff
	and	r4, r4, r1, lsr #3
	clz	r5, r4
	movw	r7, #0x7fff
	and	r7, r7, r1, lsr #13
20:	mov	r9, r4
21:	mov	r11, r9, lsl r5
	orr	r11, r11, r7, lsl r2
	mcr	p15, 0, r11, c7, c6, 2	@ DCISW
	subs	r9, r9, #1
	bge	21b
	subs	r7, r7, #1
	bge	20b
	dsb	sy

	@ Enable ACTLR.SMP (bit 6) | FW (bit 0) on Cortex-A9 so L1D allocates
	mrc	p15, 0, r0, c0, c0, 0
	ubfx	r0, r0, #4, #12
	movw	r1, #0xc09
	cmp	r0, r1
	bne	22f
	mrc	p15, 0, r0, c1, c0, 1	@ ACTLR
	orr	r0, r0, #0x41		@ SMP (bit 6) | FW (bit 0)
	mcr	p15, 0, r0, c1, c0, 1
	isb
22:
	mov	r1, #0
	mcr	p15, 0, r1, c7, c5, 0	@ ICIALLU
	mcr	p15, 0, r1, c7, c5, 6	@ BPIALL
	mcr	p15, 0, r1, c8, c7, 0	@ TLBIALL
	mcr	p15, 0, r1, c2, c0, 2	@ TTBCR = 0
	orr	r0, r10, #0x40		@ Inner WB-WA, Outer Non-Cacheable (S=0)
	mcr	p15, 0, r0, c2, c0, 0	@ TTBR0
	mov	r1, #0x1		@ Domain 0 = Client (respects XN & AP!)
	mcr	p15, 0, r1, c3, c0, 0	@ DACR
	dsb	sy
	isb
	mrc	p15, 0, r1, c1, c0, 0
	orr	r1, r1, #0x0005		@ M | C
	orr	r1, r1, #0x1800		@ Z | I
	mcr	p15, 0, r1, c1, c0, 0
	dsb	sy
	isb
	pop	{r4-r11, pc}

/*
 * void a5_mmu_disable_and_jump(uint32_t entry_addr)
 * Proper ARMv7 teardown order:
 *   1. Clear SCTLR.C first (stop new D-cache allocations), dsb; isb.
 *   2. Clean + invalidate L1 D-cache (DCCISW), dsb.
 *   3. Clear ACTLR.SMP on Cortex-A9.
 *   4. Clear SCTLR.M | Z | I, dsb; isb.
 *   5. Invalidate I-cache, BTB, TLB, dsb; isb.
 *   6. Branch to entry_addr (0x80000000).
 */
a5_mmu_disable_and_jump:
	mov	r10, r0

	@ 1. Stop L1 D-cache allocations first
	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #4		@ C = 0
	mcr	p15, 0, r0, c1, c0, 0
	dsb	sy
	isb

	@ 2. Clean + invalidate L1 D-cache
	bl	l1_clean_inv_all

	@ 3. Clear ACTLR.SMP on Cortex-A9
	mrc	p15, 0, r0, c0, c0, 0
	ubfx	r0, r0, #4, #12
	movw	r1, #0xc09
	cmp	r0, r1
	bne	30f
	mrc	p15, 0, r0, c1, c0, 1
	bic	r0, r0, #0x40		@ SMP = 0
	mcr	p15, 0, r0, c1, c0, 1
	isb
30:
	@ 4. Disable MMU, branch prediction, I-cache
	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #1		@ M = 0
	bic	r0, r0, #0x1800		@ Z = 0, I = 0
	mcr	p15, 0, r0, c1, c0, 0
	dsb	sy
	isb

	@ 5. Invalidate I-cache, BTB, TLB
	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0
	mcr	p15, 0, r0, c7, c5, 6
	mcr	p15, 0, r0, c8, c7, 0
	dsb	sy
	isb

	@ 6. Enter a5-boot-loader at 0x80000000
	mov	r0, #0
	mov	r1, #0
	mov	r2, #0
	bx	r10

	.section .rodata, "a", %progbits
	.global logo_palette
	.global logo_rle
	.global logo_rle_end
#include "a5-boot-logo.inc"
