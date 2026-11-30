/*
 * Minimal loader for the NetBSD A5 bundle.
 *
 * iBEC loads the bundle at 0x80000000 and branches here.  SVC with IRQ/FIQ
 * masked and r0-r3 not meaningful; the MMU and caches may be either way,
 * because iBEC's upgrade path starts a Mach-O the way it starts a kernel
 * (on), while the probe at 0x80000000 reports the state as it found it.
 * This loader:
 *
 *   - turns the MMU, D-cache, I-cache and branch prediction off, the same
 *     teardown Cascadia's loader performs, so the entry state does not
 *     matter,
 *   - parks the secondary core (the loader was observed to run twice over
 *     itself otherwise),
 *   - arms the A5 watchdog so a failed hand-off returns to iOS instead of
 *     parking the iPad,
 *   - prints one banner on the UART iBoot left configured, so there is
 *     evidence the bundle ran even if the NetBSD console never starts,
 *   - sets the ARM boot registers and enters the trampoline at 0x80008000,
 *     which relocates the kernel to 0x80000040.
 *
 * Position dependent: it is linked to run at 0x80000000, and only uses
 * absolute literals and local branches, so it must stay below 0x8000 bytes.
 *
 * Build (tools/build-a5-bundle.py does this):
 *   clang --target=armv7-none-eabi -march=armv7-a -mfloat-abi=soft \
 *     -DLOADER_WDT_SECONDS=120 -c tools/a5-boot-loader.S -o loader.o
 *   python3 tools/elf-section.py .text.start loader.o loader.bin
 */

	.syntax unified
	.arm

#ifndef UART_BASE
#define UART_BASE 0x32500000
#endif
#ifndef LOADER_WDT_SECONDS
#define LOADER_WDT_SECONDS 120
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
#define	LOADER_FB_FILL_ROWS	384

	.section .text.start, "ax", %progbits
	.global	a5_boot_start
a5_boot_start:
	b	a5_boot_main

	@ BL to a named symbol is emitted as a link-time relocation, which this
	@ flat binary never sees resolved; branch and set lr by hand instead.
	.macro	call target
	adr	lr, 99f
	b	\target
99:
	.endm

	.balign	4
m_banner:
	.asciz	"A5BOOT netbsd\r\n"

	.balign	4
fb_draw:
	push	{lr}
	mov	r0, #8
	mov	r1, #0
	call	fb_setcursor
	adr	r0, 10f
	b	11f
10:	.asciz	"B="
	.balign	4
11:	call	fb_puts
	ldr	r0, =0xa104044
	ldr	r0, [r0]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	" P="
	.balign	4
11:	call	fb_puts
	ldr	r0, =0xa104054
	ldr	r0, [r0]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	"\nS="
	.balign	4
11:	call	fb_puts
	ldr	r0, =0xa104040
	ldr	r0, [r0]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	" R2="
	.balign	4
11:	call	fb_puts
	mov	r0, r6
	call	fb_hex
	call	fb_regs
	pop	{pc}

	@ Dump the CLCD block while it is still scanning: 0x00..0x7c, four
	@ words a line.  This is the state iBEC leaves behind, i.e. the one the
	@ kernel's display driver has to put back when the panel goes dark at
	@ the hand-off.  Nothing reads it back any other way without a cable.
fb_regs:
	push	{lr}
	mov	r4, #0
2:	ldr	r6, =0xa104000
	ldr	r0, [r6, r4]
	call	fb_hex
	adr	r0, 10f
	b	11f
10:	.asciz	" "
	.balign	4
11:	call	fb_puts
	add	r4, r4, #4
	ands	r0, r4, #0x0f
	bne	3f
	adr	r0, 10f
	b	11f
10:	.asciz	"\n"
	.balign	4
11:	call	fb_puts
3:	cmp	r4, #0x80
	bne	2b
	pop	{pc}






	.balign	4
a5_boot_main:
	cpsid	if
	ldr	sp, =LOADER_STACK_TOP
	@ Capture what iBEC handed over.  r4-r9 keep it across the drawing:
	@ every fb_ routine saves and restores them.  cpsid alone leaves the
	@ mode iBEC was in (HYP/Monitor), so force SVC with IRQ and FIQ masked
	@ as well: the kernel wants SVC, and a late interrupt from iBEC's
	@ handler must not land in the middle of the drawing.
	mrs	r8, cpsr
	msr	cpsr_c, #0xd3
	mov	r4, r0
	mov	r5, r1
	mov	r6, r2
	mov	r7, r3
	mrc	p15, 0, r9, c1, c0, 0

	@ The trampoline, its cache maintenance and NetBSD all assume the MMU and
	@ caches are off.  iBEC's upgrade boot enters the bundle the way it enters
	@ a kernel, so clear them here; if they are already off this changes
	@ nothing.  The mappings are identity, so execution continues at the same
	@ physical address after M is cleared.
	mrc	p15, 0, r0, c1, c0, 0		@ SCTLR
	bic	r0, r0, #1			@ M: MMU
	bic	r0, r0, #4			@ C: D-cache
	bic	r0, r0, #0x1000		@ I: I-cache
	bic	r0, r0, #0x800			@ Z: branch prediction
	mcr	p15, 0, r0, c1, c0, 0
	dsb
	isb
	mcr	p15, 0, r0, c7, c5, 0		@ invalidate I-cache and BTB
	dsb
	isb

	@ Only the boot core continues.  The other spins here rather than
	@ running the hand-off a second time.
	mrc	p15, 0, r0, c0, c0, 5		@ MPIDR
	ands	r0, r0, #0xff
	bne	9f

	@ Watchdog: disable, clear, reload, interrupt off, enable with a 1:1
	@ divider -- the sequence Cascadia's loader and the probe both use.
	ldr	r0, =0x3f103020
	mov	r1, #0
	str	r1, [r0, #0x0c]
	dsb
	str	r1, [r0, #0x00]
	ldr	r1, =(LOADER_WDT_SECONDS * 24000000)
	str	r1, [r0, #0x04]
	mov	r1, #0
	str	r1, [r0, #0x08]
	mov	r1, #4
	str	r1, [r0, #0x0c]
	dsb

	@ Report before anything slow: the panel only scans one more
	@ frame after the hand-off, so the text has to be in DRAM within
	@ the first milliseconds.
	call	fb_draw

	adr	r0, m_banner			@ adr, not ldr =sym: no relocation
	call	puts

	@ Paint the bottom half of the panel.  Without a UART cable this is
	@ the only evidence that the bundle ran if the kernel dies before its
	@ framebuffer or USB console attaches: the screen turns dark teal and
	@ stays that way until the watchdog resets.  The top half is left
	@ untouched -- the emulator's framebuffer check samples it, and the
	@ kernel console draws its first lines there.
	ldr	r0, =LOADER_FB_BASE
	ldr	r3, =(LOADER_FB_FILL_ROWS * LOADER_FB_STRIDE)
	add	r0, r0, r3
	ldr	r1, =(LOADER_FB_FILL_ROWS * LOADER_FB_WIDTH)
	ldr	r2, =0x00008080		@ x8r8g8b8, dark teal
6:	str	r2, [r0], #4
	subs	r1, r1, #1
	bne	6b

	@ Corner to corner, so one glance says drawing reaches the whole panel
	@ and not just the top-left block.
	call	fb_diag

	@ Hold the frame before handing over: the panel freezes on the
	@ last frame it scanned, so this keeps the report readable and
	@ separates loader output from whatever the kernel does next.
	ldr	r0, =0x20000000
7:	subs	r0, r0, #1
	bne	7b

	@ ARM boot registers for the trampoline: r0 = 0, r1 = ~0, r2 = DTB.
	mov	r0, #0
	mvn	r1, #0
	ldr	r2, =LOADER_DTB
	ldr	r3, =LOADER_ENTRY
	bx	r3

9:	wfi
	b	9b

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

@ r0 = character
@
@ The banner is best effort.  If the UART is not the one iBoot configured,
@ UFSTAT can read back as all ones and the TX-full bit would never clear;
@ waiting forever there would stop the hand-off, so the wait is bounded.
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
	b	5f			@ give up on this byte
4:	str	r4, [r5, #0x20]		@ UTXH
5:	pop	{r4, r5, r6, pc}

	.ltorg

@ ---------------------------------------------------------- framebuffer text
@ 5x7 glyphs for ASCII 32..90, five bytes each, one byte a row, bits 2..0
@ left to right.  Drawn at 6x6 pixels a dot, white on whatever is there.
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
	ldr	r2, =0x00ffffff
fb_bl_col:
	str	r2, [r1], #4
	subs	r0, r0, #1
	bne	fb_bl_col
	add	r6, r6, #4096
	subs	r7, r7, #1
	bne	fb_bl_row
	pop	{r4-r7, pc}

fb_diag:			@ (0,0) to (1020,765), 3x3 blocks
	push	{r4-r7, lr}
	mov	r6, #0
1:	mov	r4, r6, lsl #2		@ x = 4i
	mov	r5, r6, lsl #1
	add	r5, r5, r6			@ y = 3i
	mov	r0, r4
	mov	r1, r5
	call	fb_block
	add	r6, r6, #1
	cmp	r6, #256
	blt	1b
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
