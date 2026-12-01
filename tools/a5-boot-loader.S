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
#define LOADER_HOLD_SECONDS 2
#endif
#if LOADER_HOLD_SECONDS < 0 || LOADER_HOLD_SECONDS >= LOADER_WDT_SECONDS
#error "LOADER_HOLD_SECONDS must be smaller than LOADER_WDT_SECONDS"
#endif
#ifndef LOADER_DTB
#define LOADER_DTB 0x81000000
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
#define	LOADER_FB_BAND_ROWS	64
#define	LOADER_FB_TEAL_START	480
#define	LOADER_FB_TEAL_ROWS	(768 - LOADER_FB_TEAL_START)
#define	PL310_BASE		0x3e000000
#define	CLCD_L0_CTRL		0x3a104040
#define	CLCD_L0_BASE		0x3a104044
#define	CLCD_SCAN_POS		0x39200054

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
	b	a5_exc_undef		@ 0x80000004 Undef
	b	a5_park_secondary	@ 0x80000008 SVC
	b	a5_exc_pabt		@ 0x8000000c Prefetch Abort
	b	a5_exc_dabt		@ 0x80000010 Data Abort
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
	@ Capture entry SCTLR in r9 for the diagnostic header and cache check.
	@ Do not touch the stack until L1 and PL310 L2 are flushed and disabled
	@ so dirty stack lines cannot be evicted back over uncached writes.
	mrc	p15, 0, r9, c1, c0, 0

	@ Checkpoint 0 (RED): entered 0x80000000 on CPU0 (before VBAR/WDT/MMU).
	mov	r0, #0
	ldr	r1, =0xffff0000
	call	fb_band

	@ Ensure low ARM exception vectors (V=0, TE=0) and point VBAR at
	@ 0x80000000 before anything can fault.
	bic	r0, r9, #0x2000			@ V: low vectors (use VBAR)
	bic	r0, r0, #0x40000000		@ TE: ARM exception state
	mcr	p15, 0, r0, c1, c0, 0
	isb

	@ Checkpoint 1 (ORANGE): SCTLR updated (V=0, TE=0).
	mov	r0, #1
	ldr	r1, =0xffff8000
	call	fb_band

	mov	r0, #0x80000000
	mcr	p15, 0, r0, c12, c0, 0		@ VBAR
	isb

	@ Checkpoint 2 (YELLOW): VBAR = 0x80000000 installed.
	mov	r0, #2
	ldr	r1, =0xffffff00
	call	fb_band

	@ Arm the watchdog at physical 0x3f103020 before any cache/L2 polling
	@ so a hang returns to iOS instead of parking the iPad.  Clear
	@ CUR_TIME (allowing 24 MHz clock-domain sync between retries) and
	@ verify room for the full interval before enabling reset output.
	ldr	r0, =0x3f103020
	mov	r1, #0
	str	r1, [r0, #0x0c]
	dsb
	str	r1, [r0, #0x00]
	dsb

	@ Checkpoint 3 (LIME): WDT_CTRL=0 and WDT_CUR=0 stores completed.
	mov	r0, #3
	ldr	r1, =0xff80ff00
	call	fb_band

	ldr	r0, =0x3f103020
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
	@ CUR_TIME did not clear below UINT32_MAX - delta; still arm before
	@ wrap if CUR_TIME is a real live counter (not unmodeled 0xffffffff)
	@ with at least ~11s remaining.
	cmp	r2, #0xf0000000
	bhs	.Lwdt_done
	ldr	r1, =0xffffff00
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

	@ Checkpoint 4 (GREEN): WDT armed.
	mov	r0, #4
	ldr	r1, =0xff00ff00
	call	fb_band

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
	@ Checkpoint 5 (TEAL): Cortex-A9 errata done.
	mov	r0, #5
	ldr	r1, =0xff00ff80
	call	fb_band

	@ Follow ARMv7 cache teardown order: clear SCTLR.C and Z first (while
	@ keeping MMU M=1 if it was on) so no new L1 D-cache lines can allocate
	@ during L1 or L2 maintenance, then clean+invalidate L1 (if C was on)
	@ and PL310 L2 to DRAM before disabling MMU and I-cache.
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
	@ On Cortex-A9 (Apple A5; QEMU virt runs cortex-a7/a15), clean and
	@ invalidate PL310 L2 to DRAM BEFORE turning off MMU/I-cache so all
	@ loader instructions, literal pools, kernel and DTB are visible in
	@ DRAM.  Returns r8 = 1 if PL310 was enabled (and needs disabling).
	mov	r8, #0
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ubfx	r0, r0, #4, #12
	movw	r1, #0xc09			@ Cortex-A9
	cmp	r0, r1
	bne	2f
	call	l2x0_clean_inv_all
2:
	@ Disable MMU, D-cache, I-cache and branch prediction (zero stores or
	@ L1 allocations happened after the L1/L2 cleans above).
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

	@ Now that L1 D-cache is off, disable PL310 if it was enabled (NetBSD
	@ APPLE_A5 has no PL310 driver).
	cmp	r8, #0
	beq	3f
	ldr	r0, =PL310_BASE
	mov	r1, #0
	str	r1, [r0, #0x100]		@ CONTROL = 0
	dsb
3:
	@ Checkpoint 6 (CYAN): L1/L2 flush + MMU/caches/PL310 off.
	mov	r0, #6
	ldr	r1, =0xff00ffff
	call	fb_band

	ldr	sp, =LOADER_STACK_TOP

	@ Print UART banner (best effort, bounded poll).
	adr	r0, m_banner
	call	puts

	@ Checkpoint 7 (SKY BLUE): UART0 banner completed.
	mov	r0, #7
	ldr	r1, =0xff0080ff
	call	fb_band

	@ Paint a compact status header on band 10 (row 648) with opaque white.
	call	fb_draw

	@ Hold the loader frame for LOADER_HOLD_SECONDS using the 24 MHz WDT
	@ counter on real ARM Cortex-A9 hardware so the diagnostic text and
	@ checkpoint bands are visible on the panel before NetBSD's genfb clears
	@ the screen.  Bounded by a loop cap so a non-incrementing counter
	@ exits cleanly, and skipped on non-A9 cores (QEMU).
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
	@ Checkpoint 8 (BLUE): exiting loader, jumping to trampoline 0x80008000.
	mov	r0, #8
	ldr	r1, =0xff0000ff
	call	fb_band

	@ Enter the trampoline immediately: r0 = 0, r1 = ~0, r2 = DTB.
	mov	r0, #0
	mvn	r1, #0
	ldr	r2, =LOADER_DTB
	ldr	r3, =LOADER_ENTRY
	bx	r3

	@ Exception indicators on rightmost band 11 (rows 704..767):
	@ WHITE = Undef, GRAY = Prefetch Abort, PINK = Data Abort.
a5_exc_undef:
	cpsid	if
	mov	r0, #11
	ldr	r1, =0xffffffff
	call	fb_band
	b	a5_park_secondary
a5_exc_pabt:
	cpsid	if
	mov	r0, #11
	ldr	r1, =0xff808080
	call	fb_band
	b	a5_park_secondary
a5_exc_dabt:
	cpsid	if
	mov	r0, #11
	ldr	r1, =0xffff40c0
	call	fb_band
	b	a5_park_secondary

	.balign	4
	@ Stackless framebuffer band painter: r0 = band index (0..11),
	@ r1 = opaque a8r8g8b8 color.  Clobbers r0, r2, r3; preserves r4-r11.
fb_band:
	ldr	r2, =LOADER_FB_BASE
	add	r2, r2, r0, lsl #18		@ band * 64 rows * 4096 stride
	mov	r3, #(LOADER_FB_BAND_ROWS * LOADER_FB_WIDTH)
.Lfb_band_loop:
	str	r1, [r2], #4
	subs	r3, r3, #1
	bne	.Lfb_band_loop
	dsb
	bx	lr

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
fb_draw:
	push	{r4-r9, lr}
	mov	r0, #8
	mov	r1, #648
	call	fb_setcursor
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ubfx	r0, r0, #4, #12
	movw	r1, #0xc09			@ Cortex-A9 (real A5)
	cmp	r0, r1
	bne	fb_draw_emu
	adr	r0, 10f
	b	11f
10:	.asciz	"B="
	.balign	4
11:	call	fb_puts
	ldr	r0, =CLCD_L0_BASE
	ldr	r0, [r0]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	" P="
	.balign	4
11:	call	fb_puts
	ldr	r0, =CLCD_SCAN_POS
	ldr	r0, [r0]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	"\nS="
	.balign	4
11:	call	fb_puts
	ldr	r0, =CLCD_L0_CTRL
	ldr	r0, [r0]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	" M="
	.balign	4
11:	call	fb_puts
	mov	r0, r9
	call	fb_hex
	pop	{r4-r9, pc}

fb_draw_emu:
	adr	r0, 10f
	b	11f
10:	.asciz	"A5BOOT M="
	.balign	4
11:	call	fb_puts
	mov	r0, r9
	call	fb_hex
	pop	{r4-r9, pc}

	.ltorg

@ ---------------------------------------------------------- framebuffer text
@ 3x5 glyphs for ASCII 32..90, five bytes each, one byte a row, bits 2..0
@ left to right.  Drawn at 3x3 pixels a dot, white on whatever is there.
m_font:
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x07, 0x05, 0x05, 0x05, 0x07, 0x02, 0x06, 0x02, 0x02, 0x07, 0x07, 0x01, 0x07, 0x04, 0x07, 0x07
	.byte	0x01, 0x07, 0x01, 0x07, 0x05, 0x05, 0x07, 0x01, 0x01, 0x07, 0x04, 0x07, 0x01, 0x07, 0x07, 0x04
	.byte	0x07, 0x05, 0x07, 0x07, 0x01, 0x01, 0x02, 0x02, 0x07, 0x05, 0x07, 0x05, 0x07, 0x07, 0x05, 0x07
	.byte	0x01, 0x07, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x07, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x05, 0x07, 0x05, 0x05, 0x06, 0x05, 0x06, 0x05, 0x06, 0x07
	.byte	0x04, 0x04, 0x04, 0x07, 0x06, 0x05, 0x05, 0x05, 0x06, 0x07, 0x04, 0x07, 0x04, 0x07, 0x07, 0x04
	.byte	0x07, 0x04, 0x04, 0x07, 0x04, 0x05, 0x05, 0x07, 0x05, 0x05, 0x07, 0x05, 0x05, 0x07, 0x02, 0x02
	.byte	0x02, 0x07, 0x01, 0x01, 0x01, 0x05, 0x07, 0x05, 0x05, 0x06, 0x05, 0x05, 0x04, 0x04, 0x04, 0x04
	.byte	0x07, 0x05, 0x07, 0x07, 0x05, 0x05, 0x05, 0x07, 0x07, 0x07, 0x05, 0x07, 0x05, 0x05, 0x05, 0x07
	.byte	0x07, 0x05, 0x07, 0x04, 0x04, 0x07, 0x05, 0x05, 0x07, 0x03, 0x06, 0x05, 0x06, 0x05, 0x05, 0x07
	.byte	0x04, 0x07, 0x01, 0x07, 0x07, 0x02, 0x02, 0x02, 0x02, 0x05, 0x05, 0x05, 0x05, 0x07, 0x05, 0x05
	.byte	0x05, 0x05, 0x02, 0x05, 0x05, 0x07, 0x07, 0x05, 0x05, 0x05, 0x02, 0x05, 0x05, 0x05, 0x05, 0x02
	.byte	0x02, 0x02, 0x07, 0x01, 0x02, 0x04, 0x07

	.balign	4
m_fb_x:	.word	0
m_fb_y:	.word	24

fb_setcursor:			@ r0 = x, r1 = y
	adr	r2, m_fb_x
	str	r0, [r2]
	str	r1, [r2, #4]
	bx	lr

fb_putc:			@ r0 = character
	push	{r4-r11, lr}
	adr	r4, m_fb_x
	ldr	r5, [r4, #4]		@ y
	ldr	r4, [r4]		@ x
	cmp	r0, #10
	beq	fb_nl
	cmp	r0, #13
	beq	fb_ret
	cmp	r0, #32
	blt	fb_ret
	cmp	r0, #90
	bgt	fb_ret
	sub	r6, r0, #32
	add	r6, r6, r6, lsl #2		@ *5
	adr	r7, m_font
	add	r7, r7, r6
	mov	r8, #0			@ row
fb_row:
	ldrb	r9, [r7, r8]
	mov	r10, #2			@ bit
fb_bit:
	mov	r0, #1
	mov	r0, r0, lsl r10
	tst	r9, r0
	beq	fb_next
	rsb	r0, r10, #2
	add	r0, r0, r0, lsl #1		@ *3
	add	r0, r0, r4
	add	r1, r5, r8, lsl #1
	add	r1, r1, r8			@ row * 3
	call	fb_block
fb_next:
	subs	r10, r10, #1
	bpl	fb_bit
	add	r8, r8, #1
	cmp	r8, #5
	blt	fb_row
	add	r4, r4, #18
	cmp	r4, #1008
	blt	fb_store
fb_nl:
	mov	r4, #0
	add	r5, r5, #24
fb_store:
	adr	r6, m_fb_x
	str	r4, [r6]
	str	r5, [r6, #4]
fb_ret:
	pop	{r4-r11, pc}

fb_block:			@ r0 = x, r1 = y; 3x3 white
	push	{r4-r7, lr}
	mov	r4, r0
	mov	r5, r1
	ldr	r6, =LOADER_FB_BASE
	add	r6, r6, r5, lsl #12		@ y * 4096
	add	r6, r6, r4, lsl #2
	mov	r7, #3
fb_bl_row:
	mov	r0, #3
	mov	r1, r6
	ldr	r2, =0xffffffff
fb_bl_col:
	str	r2, [r1], #4
	subs	r0, r0, #1
	bne	fb_bl_col
	add	r6, r6, #4096
	subs	r7, r7, #1
	bne	fb_bl_row
	pop	{r4-r7, pc}

fb_hex:				@ r0 = value, eight digits
	push	{r4-r6, lr}
	mov	r4, r0
	mov	r5, #28
fb_hex_loop:
	mov	r0, r4, lsr r5
	and	r0, r0, #0xf
	cmp	r0, #9
	addgt	r0, r0, #55		@ 'A' - 10
	addle	r0, r0, #48
	call	fb_putc
	subs	r5, r5, #4
	bpl	fb_hex_loop
	pop	{r4-r6, pc}

fb_puts:			@ r0 = NUL-terminated string
	push	{r4, lr}
	mov	r4, r0
fb_ps_loop:
	ldrb	r0, [r4], #1
	cmp	r0, #0
	beq	fb_ps_done
	call	fb_putc
	b	fb_ps_loop
fb_ps_done:
	pop	{r4, pc}

	.ltorg
