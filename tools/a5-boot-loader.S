/*
 * Minimal loader for the NetBSD A5 bundle.
 *
 * iBEC loads the bundle at 0x80000000 and branches here.  SVC with IRQ/FIQ
 * masked and r0-r3 not meaningful; the MMU and caches may be either way,
 * because iBEC's upgrade path starts a Mach-O with caches off while autogo
 * enters from the USB callback with them on.  This loader:
 *
 *   - installs an 8-entry vector table at 0x80000000 and parks the secondary
 *     core at 0x80000020 (below 0x80000040, so the trampoline's relocation of
 *     the NetBSD kernel to 0x80000040 never overwrites the parked loop),
 *   - cleans and invalidates L1 D-cache and (on Cortex-A9) the PL310 L2 cache
 *     before disabling the MMU, D-cache, I-cache and branch prediction and
 *     invalidating I-cache, BTB and TLB,
 *   - arms the A5 watchdog at physical 0x3f103020 so a failed hand-off
 *     returns to iOS instead of parking the iPad,
 *   - prints a compact banner on the UART (0x32500000) and a non-destructive
 *     framebuffer checkpoint at 0x9f6fc000 (reading physical CLCD 0x3a104000
 *     and scanline counter 0x39200054 only on Cortex-A9),
 *   - sets the ARM boot registers (r0 = 0, r1 = ~0, r2 = DTB) and immediately
 *     enters the trampoline at 0x80008000, which relocates NetBSD to 0x80000040.
 *
 * Position dependent: linked to run at 0x80000000, and only uses absolute
 * literals and local PC-relative branches (no relocations), <= 0x8000 bytes.
 */

	.syntax unified
	.arm

#ifndef UART_BASE
#define UART_BASE 0x32500000
#endif
#ifndef LOADER_WDT_SECONDS
#define LOADER_WDT_SECONDS 120
#endif
#if LOADER_WDT_SECONDS <= 0 || LOADER_WDT_SECONDS > 178
#error "LOADER_WDT_SECONDS must be between 1 and 178 (32-bit 24 MHz limit)"
#endif
#ifndef LOADER_HOLD_SECONDS
#define LOADER_HOLD_SECONDS 1
#endif
#if LOADER_HOLD_SECONDS < 0 || LOADER_HOLD_SECONDS >= LOADER_WDT_SECONDS
#error "LOADER_HOLD_SECONDS must be smaller than LOADER_WDT_SECONDS"
#endif
#ifndef LOADER_DTB
#define LOADER_DTB 0x82000000
#endif
#ifndef LOADER_ENTRY
#define LOADER_ENTRY 0x80008000
#endif
#ifndef LOADER_STACK_TOP
#define LOADER_STACK_TOP 0x80007000
#endif
#ifndef LOADER_FB_BASE
#define LOADER_FB_BASE 0x9f6fc000
#endif
#define	LOADER_FB_STRIDE	4096
#define	LOADER_FB_WIDTH		1024
#define	LOADER_FB_FILL_ROWS	384
#define	PL310_BASE		0x3e000000
#define	CLCD_L0_CTRL		0x3a104040
#define	CLCD_L0_BASE		0x3a104044
#define	CLCD_SCAN_POS		0x39200054

#define LOGO_DEFS
#include "a5-boot-logo.inc"
#undef LOGO_DEFS

	@ BL to a named symbol emits a link-time relocation, which this flat
	@ binary never sees resolved; set lr with adr and branch directly.
	.macro	call target
	adr	lr, 99f
	b	\target
99:
	.endm

	.section .text.start, "ax", %progbits
	.global	a5_boot_start
a5_boot_start:
	b	a5_reset_entry		@ 0x80000000 Reset
	b	a5_park_secondary	@ 0x80000004 Undef
	b	a5_park_secondary	@ 0x80000008 SVC
	b	a5_park_secondary	@ 0x8000000c Prefetch Abort
	b	a5_park_secondary	@ 0x80000010 Data Abort
	b	a5_park_secondary	@ 0x80000014 Reserved
	b	a5_park_secondary	@ 0x80000018 IRQ
	b	a5_park_secondary	@ 0x8000001c FIQ

	@ Vector table (0x00..0x1c), park loop (0x20..0x28), and reset/MPIDR
	@ check (0x2c..0x3c) all fit strictly below NetBSD's 0x80000040 load
	@ address so the trampoline never overwrites CPU1's WFI loop or entry.
a5_park_secondary:
	cpsid	if
	wfi
	b	a5_park_secondary

a5_reset_entry:
	cpsid	if
	msr	cpsr_c, #0xd3
	mrc	p15, 0, r12, c0, c0, 5		@ MPIDR
	tst	r12, #0xff
	bne	a5_park_secondary

a5_boot_main:
	b	a5_boot_main_high

	@ iBEC (iBoot-2261.30.37 @ 0x9ff1bade -> 0x9ff204b4) overwrites the
	@ 16 bytes at 0x80000090..0x8000009f with an AES-derived random seed
	@ after loading the Mach-O and right before jumping to 0x80000000.
	@ Reserve 0x44..0xff so no loader code or literal ever lands there.
	.if (. - a5_boot_start) > 0x44
	.error "entry stub grew past 0x44 into iBEC random-seed reservation"
	.endif
	.org	0x100
a5_boot_main_high:
	@ Capture entry SCTLR in r9 for the diagnostic header and cache check.
	@ Do not touch the stack until L1 and PL310 L2 are flushed and disabled
	@ so dirty stack lines cannot be evicted back over uncached writes.
	mrc	p15, 0, r9, c1, c0, 0

	@ Ensure low ARM exception vectors (V=0, TE=0) and point VBAR at
	@ 0x80000000 before anything can fault.
	bic	r0, r9, #0x2000			@ V: low vectors (use VBAR)
	bic	r0, r0, #0x40000000		@ TE: ARM exception state
	mcr	p15, 0, r0, c1, c0, 0
	mov	r0, #0x80000000
	mcr	p15, 0, r0, c12, c0, 0		@ VBAR
	isb

	@ Arm the watchdog at physical 0x3f103020 before any cache/L2 polling
	@ so a hang returns to iOS instead of parking the iPad.  Clear
	@ CUR_TIME (allowing 24 MHz clock-domain sync between retries) and
	@ verify room for the full interval before enabling reset output.
	ldr	r0, =0x3f103020
	mov	r1, #0
	str	r1, [r0, #0x0c]
	dsb
	ldr	r3, =(LOADER_WDT_SECONDS * 24000000)
	mov	r4, #256
.Lwdt_clr:
	mov	r1, #0
	str	r1, [r0, #0x00]
	dsb
	mov	r2, #64
.Lwdt_sync:
	subs	r2, r2, #1
	bne	.Lwdt_sync
	ldr	r2, [r0, #0x00]
	adds	r1, r2, r3
	bcc	.Lwdt_arm
	subs	r4, r4, #1
	bne	.Lwdt_clr
	b	.Lwdt_done			@ clear failed; do not arm short bite
.Lwdt_arm:
	str	r1, [r0, #0x04]
	mov	r1, #0
	str	r1, [r0, #0x08]
	dsb
	mov	r1, #4
	str	r1, [r0, #0x0c]
	dsb
	ldr	r1, [r0, #0x0c]
.Lwdt_done:

	@ On ARM Cortex-A9 < r3p0 (Apple A5 is 0x412fc095/8, entered by iBEC in
	@ secure SVC), apply errata 743622 (store buffer hazard, diag bit 6)
	@ and 751472 (ICIALLUIS hang, diag bit 11).  Check both implementer
	@ (0x41) and part (0xc09); skip entirely on r3p0+ and non-A9 cores.
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ldr	r1, =0xff00fff0
	and	r1, r0, r1
	ldr	r2, =0x4100c090			@ ARM Cortex-A9
	cmp	r1, r2
	bne	0f
	ubfx	r1, r0, #20, #4			@ variant (rX)
	cmp	r1, #3
	bhs	0f
	mrc	p15, 0, r2, c15, c0, 1		@ diagnostic control (secure)
	cmp	r1, #2
	orreq	r2, r2, #(1 << 6)		@ erratum 743622 (r2p*)
	orr	r2, r2, #(1 << 11)		@ erratum 751472 (< r3p0)
	mcr	p15, 0, r2, c15, c0, 1
	isb
0:
	@ Clean+invalidate L1 D-cache if SCTLR.C was on (skipped when caches off).
	tst	r9, #4
	beq	1f
	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #4			@ C: stop L1 D-cache allocation
	bic	r0, r0, #0x800			@ Z: branch prediction
	mcr	p15, 0, r0, c1, c0, 0
	dsb
	isb
	call	v7_flush_dcache_all
1:
	@ On Cortex-A9 (Apple A5), clean and invalidate PL310 L2 if enabled.
	mov	r8, #0
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ubfx	r0, r0, #4, #12
	movw	r1, #0xc09			@ Cortex-A9
	cmp	r0, r1
	bne	2f
	call	l2x0_clean_inv_all
2:
	@ Disable MMU, D-cache, I-cache and branch prediction.
	mrc	p15, 0, r0, c1, c0, 0		@ SCTLR
	bic	r0, r0, #1			@ M: MMU
	bic	r0, r0, #4			@ C: D-cache
	bic	r0, r0, #0x1000		@ I: I-cache
	bic	r0, r0, #0x800			@ Z: branch prediction
	mcr	p15, 0, r0, c1, c0, 0
	dsb
	isb

	@ Invalidate I-cache, branch predictor and unified TLB.
	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0		@ ICIALLU
	mcr	p15, 0, r0, c7, c5, 6		@ BPIALL
	mcr	p15, 0, r0, c8, c7, 0		@ TLBIALL
	dsb
	isb

	@ Disable PL310 if it was enabled (NetBSD APPLE_A5 has no PL310 driver).
	cmp	r8, #0
	beq	3f
	ldr	r0, =PL310_BASE
	mov	r1, #0
	str	r1, [r0, #0x100]		@ CONTROL = 0
	dsb
3:
	ldr	sp, =LOADER_STACK_TOP

	@ Print UART banner (best effort, bounded poll).
	adr	r0, m_banner
	call	puts

	@ Paint the portrait NetBSD flag splash on the 1024x768 a8r8g8b8
	@ framebuffer (caches off, Home button at bottom).
	call	fb_draw_logo
	dsb

	@ Briefly hold the loader checkpoint on Cortex-A9 hardware before
	@ NetBSD's genfb clears the screen for the kernel console.
#if LOADER_HOLD_SECONDS > 0
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ldr	r1, =0xff00fff0
	and	r0, r0, r1
	ldr	r1, =0x4100c090			@ ARM Cortex-A9
	cmp	r0, r1
	bne	8f
	ldr	r0, =0x3f103020
	ldr	r1, [r0, #0x00]			@ start tick
	ldr	r2, =(LOADER_HOLD_SECONDS * 24000000)
	ldr	r4, =0x04000000			@ safety iteration cap
7:	ldr	r3, [r0, #0x00]
	sub	r3, r3, r1
	cmp	r3, r2
	bhs	8f
	subs	r4, r4, #1
	bne	7b
8:
#endif
	@ Enter the trampoline immediately: r0 = 0, r1 = ~0, r2 = DTB.
	mov	r0, #0
	mvn	r1, #0
	ldr	r2, =LOADER_DTB
	ldr	r3, =LOADER_ENTRY
	bx	r3

	.balign	4
m_banner:
	.asciz	"A5BOOT netbsd\r\n"

	.balign	4
	@ Stackless clean and invalidate of all architectural D-cache levels
	@ by set/way.  Preserves r9 (entry SCTLR) and lr; clobbers r0-r7,r10-r11.
v7_flush_dcache_all:
	dmb
	mrc	p15, 1, r0, c0, c0, 1		@ CLIDR
	ands	r3, r0, #0x07000000
	mov	r3, r3, lsr #23			@ LoC * 2
	beq	.Ldc_done
	mov	r10, #0
.Ldc_level:
	add	r2, r10, r10, lsr #1
	mov	r1, r0, lsr r2
	and	r1, r1, #7
	cmp	r1, #2
	blt	.Ldc_skip
	mcr	p15, 2, r10, c0, c0, 0		@ CSSELR
	isb
	mrc	p15, 1, r1, c0, c0, 0		@ CCSIDR
	and	r2, r1, #7
	add	r2, r2, #4			@ log2(line size)
	movw	r4, #0x3ff
	ands	r4, r4, r1, lsr #3		@ max way
	clz	r5, r4
	movw	r7, #0x7fff
	ands	r7, r7, r1, lsr #13		@ max set
.Ldc_way:
	mov	r6, r7
.Ldc_set:
	orr	r11, r10, r4, lsl r5
	orr	r11, r11, r6, lsl r2
	mcr	p15, 0, r11, c7, c14, 2		@ DCCISW
	subs	r6, r6, #1
	bge	.Ldc_set
	subs	r4, r4, #1
	bge	.Ldc_way
.Ldc_skip:
	add	r10, r10, #2
	cmp	r3, r10
	bgt	.Ldc_level
.Ldc_done:
	mov	r10, #0
	mcr	p15, 2, r10, c0, c0, 0
	dsb
	isb
	bx	lr

	@ Stackless clean and invalidate of PL310 L2 if enabled.  On timeout,
	@ parks with PL310 untouched so the armed watchdog resets cleanly.
	@ Sets r8 = 1 if PL310 was enabled and flushed; preserves r9 and lr.
l2x0_clean_inv_all:
	ldr	r0, =PL310_BASE
	ldr	r1, [r0]			@ CACHE_ID
	ubfx	r2, r1, #6, #4			@ PART_NUMBER [9:6]
	cmp	r2, #3
	cmpne	r2, #2
	cmpne	r2, #1
	bne	.Ll2_done
	ldr	r1, [r0, #0x100]		@ CONTROL
	tst	r1, #1
	beq	.Ll2_done
	ldr	r1, [r0, #0x104]		@ AUX_CTRL
	tst	r1, #(1 << 16)			@ bit 16: 1=16-way, 0=8-way
	movwne	r1, #0xffff
	movweq	r1, #0x00ff
	str	r1, [r0, #0x7fc]		@ clean+inv by way
	mov	r2, #0x01000000
.Ll2_wait:
	ldr	r3, [r0, #0x7fc]
	tst	r3, r1
	beq	.Ll2_waited
	subs	r2, r2, #1
	bne	.Ll2_wait
	b	a5_park_secondary		@ timed out; let WDT reset
.Ll2_waited:
	mov	r1, #0
	str	r1, [r0, #0x730]		@ cache sync
	mov	r2, #0x01000000
.Ll2_sync:
	ldr	r3, [r0, #0x730]
	tst	r3, #1
	beq	.Ll2_synced
	subs	r2, r2, #1
	bne	.Ll2_sync
	b	a5_park_secondary		@ timed out; let WDT reset
.Ll2_synced:
	mov	r8, #1
	dsb
.Ll2_done:
	bx	lr

@ r0 = NUL-terminated string
puts:
	push	{r4, lr}
	mov	r4, r0
1:	ldrb	r0, [r4], #1
	cmp	r0, #0
	beq	2f
	call	putc
	b	1b
2:	pop	{r4, pc}

@ r0 = character (bounded TX-FIFO-full wait so a silent UART cannot hang boot)
putc:
	push	{r4, r5, r6, lr}
	mov	r4, r0
	ldr	r5, =UART_BASE
	ldr	r6, =0x10000
3:	ldr	r0, [r5, #0x18]		@ UFSTAT
	tst	r0, #0x200			@ TX FIFO full
	beq	4f
	subs	r6, r6, #1
	bne	3b
	b	5f
4:	str	r4, [r5, #0x20]		@ UTXH
5:	pop	{r4, r5, r6, pc}

	.ltorg

	.balign	4
fb_draw_logo:
	push	{r4-r9, lr}

	@ If a5-xz-stub already filled the framebuffer with LOGO_BG_COLOR and
	@ drew the identical logo, skip the uncached 3 MiB clear+redraw pause.
	ldr	r0, =LOADER_FB_BASE
	ldr	r2, =LOGO_BG_COLOR
	ldr	r3, [r0]
	cmp	r3, r2
	beq	.Llogo_done

	@ Fill the full 1024x768 framebuffer with LOGO_BG_COLOR (8 words/iter).
	ldr	r1, =(1024 * 768 / 8)
	mov	r3, r2
	mov	r4, r2
	mov	r5, r2
	mov	r6, r2
	mov	r7, r2
	mov	r8, r2
	mov	r9, r2
.Lbg_fill:
	stmia	r0!, {r2-r9}
	subs	r1, r1, #1
	bne	.Lbg_fill

	@ Blit the centered portrait NetBSD flag logo (hybrid 16-color RLE).
	adr	r0, logo_rle
	adr	r2, logo_palette
	ldr	r3, =(LOADER_FB_BASE + LOGO_RAW_Y0 * LOADER_FB_STRIDE + LOGO_RAW_X0 * 4)
	mov	r4, r3
	ldr	r5, =LOGO_RAW_W
	ldr	r6, =LOGO_RAW_H
.Llogo_tok:
	ldrb	r7, [r0], #1
	and	r8, r7, #0x0f
	ldr	r8, [r2, r8, lsl #2]
	tst	r7, #0x80
	ldrbne	r7, [r0], #1
	moveq	r7, r7, lsr #4
	addeq	r7, r7, #1
	cmp	r7, #0
	beq	.Llogo_tok
.Llogo_run:
	str	r8, [r4], #4
	subs	r5, r5, #1
	bne	.Llogo_next
	subs	r6, r6, #1
	beq	.Llogo_done
	add	r3, r3, #LOADER_FB_STRIDE
	mov	r4, r3
	ldr	r5, =LOGO_RAW_W
.Llogo_next:
	subs	r7, r7, #1
	bne	.Llogo_run
	b	.Llogo_tok
.Llogo_done:
	pop	{r4-r9, pc}

	.ltorg

#include "a5-boot-logo.inc"
