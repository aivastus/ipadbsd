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
a5_boot_main:
	cpsid	if
	ldr	sp, =LOADER_STACK_TOP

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
