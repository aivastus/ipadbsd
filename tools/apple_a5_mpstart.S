/* $NetBSD$ */

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * Apple A5 (S5L8940X) secondary CPU entry trampoline and PMGR-safe idle.
 *
 * 1. apple_a5_mpstart:
 *    Secondary cores leave PMGR reset at physical 0x0 (alias of 0x80000000)
 *    with MMU and caches off.  Before entering NetBSD's generic cpu_mpstart,
 *    apply the Cortex-A9 secure diagnostic errata (743622 on r2p*, 751472
 *    before r3p0), invalidate this core's SCU duplicate tags, and enable
 *    ACTLR.SMP + ACTLR.FW so the core joins coherency before MMU/cache on.
 *
 * 2. apple_a5_cpu_sleep:
 *    On Apple A5, PMGR automatically power-gates CPU1 when it executes WFI
 *    and restarts it through physical 0x0 on the next interrupt, losing L1
 *    state, and WFE with CPSR.I=1 does not reliably wake on local AIC1 timer
 *    interrupts.  CPU1 therefore yields and dispatches irq_idle_entry directly,
 *    while CPU0 is not power-gated on WFI and continues to use WFI.
 */

#include "opt_multiprocessor.h"
#include <machine/asm.h>

	.arch	armv7a

#ifdef MULTIPROCESSOR
ENTRY_NP(apple_a5_mpstart)
	cpsid	if

	/*
	 * Cortex-A9 errata 743622 (r2p*, diag bit 6) and 751472 (< r3p0,
	 * diag bit 11).  The diagnostic register is secure-only; the kernel
	 * runs in Secure SVC mode on A5.
	 */
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ubfx	r1, r0, #20, #4			@ variant
	mrc	p15, 0, r2, c15, c0, 1		@ diagnostic register
	cmp	r1, #2
	orreq	r2, r2, #(1 << 6)
	cmp	r1, #3
	orrlt	r2, r2, #(1 << 11)
	mcr	p15, 0, r2, c15, c0, 1

	/*
	 * Invalidate this core's duplicate tags in the SCU (CBAR + 0x0c,
	 * four bits per core) before enabling SMP coherency.
	 */
	mrc	p15, 4, r0, c15, c0, 0		@ CBAR: SCU physical base
	mrc	p15, 0, r1, c0, c0, 5		@ MPIDR
	and	r1, r1, #3
	lsl	r1, r1, #2
	mov	r2, #0xf
	lsl	r2, r2, r1
	str	r2, [r0, #0x0c]			@ SCU_INV_ALL_REG
	dsb

	/*
	 * Join SMP coherency (ACTLR.SMP | ACTLR.FW) before cpu_mpstart's
	 * armv7_mmuinit turns on D-cache and MMU.
	 */
	mrc	p15, 0, r0, c1, c0, 1		@ ACTLR
	orr	r0, r0, #0x41			@ SMP (bit 6) | FW (bit 0)
	mcr	p15, 0, r0, c1, c0, 1
	dsb
	isb

	b	_C_LABEL(cpu_mpstart)
END(apple_a5_mpstart)
#endif /* MULTIPROCESSOR */

ENTRY(apple_a5_cpu_sleep)
	dsb
	mrc	p15, 0, r0, c0, c0, 5		@ MPIDR
	tst	r0, #3
	bne	1f
	wfi					@ CPU0: WFI (PMGR leaves CPU0 on)
	b	_C_LABEL(irq_idle_entry)
1:
	/*
	 * CPU1 cannot use WFI (PMGR power-gates it) and WFE with CPSR.I=1
	 * does not reliably wake on local AIC1 timer interrupts on A5.
	 * Yield and dispatch any pending IRQ/IPI immediately.
	 */
	yield
	b	_C_LABEL(irq_idle_entry)
END(apple_a5_cpu_sleep)
