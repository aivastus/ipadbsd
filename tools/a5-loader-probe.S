/*
 * Loader hand-off probe for the Apple A5 NetBSD bring-up.
 *
 * Runs wherever the hand-off puts it (0x80000000 when it replaces the iBEC
 * bundle, 0x80008000 after Cascadia's bundle loader) and prints the state the
 * trampoline and the kernel start code depend on:
 *
 *   entry address, r0-r3, CPSR, SCTLR, TTBR0, TTBCR, MIDR, MPIDR
 *   and the first word at r2 when r2 is a plausible DRAM address (FDT magic)
 *
 * Console: the A5 UART at 0x32500000, polled, 8N1, whatever baud iBEC left.
 * The probe never reconfigures the UART and never touches the MMU, so it is
 * safe to run inside iBEC's USB completion callback, before the bundle loader
 * has torn anything down.
 *
 * Exit: on hardware it arms the A5 watchdog (the sequence Cascadia's loader
 * uses) so the iPad returns to iOS after PROBE_WDT_SECONDS; the emulator build
 * sets that to 0 and halts instead.
 *
 * Position independent.  The string table sits between the entry branch and
 * the code, and r11 points at it for the whole run: the assembler rejects the
 * longer ADR offsets, and not every offset is an encodable rotated immediate,
 * so every other string is reached by a small constant delta from r11.
 *
 * Hardware build:
 *   clang --target=armv7-none-eabi -march=armv7-a -mfloat-abi=soft \
 *     -c tools/a5-loader-probe.S -o a5-loader-probe.o
 *   python3 tools/elf-section.py .text.start a5-loader-probe.o a5-loader-probe.bin
 *
 * Emulator build (tools/test-a5-probe.py does this):
 *   ... -DUART_BASE=0x7F000000 -DPROBE_LOG_BASE=0x7F001000 -DPROBE_WDT_SECONDS=0
 */

	.syntax unified
	.arm

#ifndef UART_BASE
#define UART_BASE 0x32500000
#endif
#ifndef PROBE_LOG_BASE
#define PROBE_LOG_BASE 0
#endif
#ifndef PROBE_WDT_SECONDS
#define PROBE_WDT_SECONDS 30
#endif
#ifndef PROBE_STACK_TOP
#define PROBE_STACK_TOP 0x80007000
#endif

	.equ	PROBE_MAGIC,	0x424f5250	@ "PROB"

	@ BL to a named symbol is emitted as a link-time relocation, which this
	@ flat binary never sees resolved; branch and set lr by hand instead.
	.macro	call target
	adr	lr, 99f
	b	\target
99:
	.endm

	.section .text.start, "ax", %progbits
	.global	a5_probe_start
a5_probe_start:
	b	a5_probe_main

	.balign	4
probe_log_ptr:
	.word	PROBE_LOG_BASE + 8
m_banner:
	.asciz	"A5PROBE @"
m_r0:
	.asciz	" r0="
m_r1:
	.asciz	" r1="
m_r2:
	.asciz	" r2="
m_r3:
	.asciz	" r3="
m_cpsr:
	.asciz	"cpsr="
m_sctlr:
	.asciz	" sctlr="
m_ttbr0:
	.asciz	"ttbr0="
m_ttbcr:
	.asciz	" ttbcr="
m_midr:
	.asciz	"midr="
m_mpidr:
	.asciz	" mpidr="
m_dtb:
	.asciz	"dtb="

	@ Deltas from the r11 anchor.  All are small and encodable.
	.equ	M_LOGPTR,	probe_log_ptr - m_banner
	.equ	M_R0,		m_r0 - m_banner
	.equ	M_R1,		m_r1 - m_banner
	.equ	M_R2,		m_r2 - m_banner
	.equ	M_R3,		m_r3 - m_banner
	.equ	M_CPSR,		m_cpsr - m_banner
	.equ	M_SCTLR,	m_sctlr - m_banner
	.equ	M_TTBR0,	m_ttbr0 - m_banner
	.equ	M_TTBCR,	m_ttbcr - m_banner
	.equ	M_MIDR,		m_midr - m_banner
	.equ	M_MPIDR,	m_mpidr - m_banner
	.equ	M_DTB,		m_dtb - m_banner
	.equ	M_BASE,		m_banner - a5_probe_start

	.balign	4
a5_probe_main:
	cpsid	if
	ldr	sp, =PROBE_STACK_TOP
	adr	r11, m_banner
	sub	sp, sp, #64

	@ Entry registers, before anything clobbers them.
	stmia	sp, {r0-r3}

	mrs	r0, cpsr
	str	r0, [sp, #16]
	mrc	p15, 0, r0, c1, c0, 0		@ SCTLR
	str	r0, [sp, #20]
	mrc	p15, 0, r0, c2, c0, 0		@ TTBR0
	str	r0, [sp, #24]
	mrc	p15, 0, r0, c2, c0, 2		@ TTBCR
	str	r0, [sp, #28]
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	str	r0, [sp, #32]
	mrc	p15, 0, r0, c0, c0, 5		@ MPIDR
	str	r0, [sp, #36]

	@ r2 may be a DTB pointer (bundle loader) or leftover (iBEC).  Read it
	@ only when it is aligned and inside DRAM, so a garbage value cannot fault.
	mov	r0, #0
	str	r0, [sp, #40]
	ldr	r1, [sp, #8]
	ldr	r2, =0x80000000
	cmp	r1, r2
	blo	1f
	ldr	r2, =0xa0000000
	cmp	r1, r2
	bhs	1f
	tst	r1, #3
	bne	1f
	ldr	r0, [r1]
	str	r0, [sp, #40]
1:

#if PROBE_LOG_BASE
	@ RAM log pointer, for the emulator check.
	sub	r0, r11, #-M_LOGPTR
	ldr	r1, =PROBE_LOG_BASE + 8
	str	r1, [r0]
#endif

	mov	r0, r11
	call	puts
	sub	r0, r11, #M_BASE
	call	hex
	call	nl

	add	r0, r11, #M_R0
	call	puts
	ldr	r0, [sp, #0]
	call	hex
	add	r0, r11, #M_R1
	call	puts
	ldr	r0, [sp, #4]
	call	hex
	call	nl

	add	r0, r11, #M_R2
	call	puts
	ldr	r0, [sp, #8]
	call	hex
	add	r0, r11, #M_R3
	call	puts
	ldr	r0, [sp, #12]
	call	hex
	call	nl

	add	r0, r11, #M_CPSR
	call	puts
	ldr	r0, [sp, #16]
	call	hex
	add	r0, r11, #M_SCTLR
	call	puts
	ldr	r0, [sp, #20]
	call	hex
	call	nl

	add	r0, r11, #M_TTBR0
	call	puts
	ldr	r0, [sp, #24]
	call	hex
	add	r0, r11, #M_TTBCR
	call	puts
	ldr	r0, [sp, #28]
	call	hex
	call	nl

	add	r0, r11, #M_MIDR
	call	puts
	ldr	r0, [sp, #32]
	call	hex
	add	r0, r11, #M_MPIDR
	call	puts
	ldr	r0, [sp, #36]
	call	hex
	call	nl

	add	r0, r11, #M_DTB
	call	puts
	ldr	r0, [sp, #40]
	call	hex
	call	nl

#if PROBE_LOG_BASE
	@ Publish the length and a completion magic for the host reader.
	sub	r0, r11, #-M_LOGPTR
	ldr	r1, [r0]
	ldr	r2, =PROBE_LOG_BASE
	sub	r1, r1, r2
	sub	r1, r1, #8			@ the count excludes the 8-byte header
	str	r1, [r2]
	ldr	r1, =PROBE_MAGIC
	str	r1, [r2, #4]
#endif

#if PROBE_WDT_SECONDS > 0
	@ Same watchdog sequence as Cascadia's bundle loader: disable, reload,
	@ then enable with a 1:1 divider.  Returns to iOS after the timeout.
	ldr	r0, =0x3f103020
	mov	r1, #0
	str	r1, [r0, #0x0c]
	dsb
	str	r1, [r0, #0x00]
	ldr	r1, =(PROBE_WDT_SECONDS * 24000000)
	str	r1, [r0, #0x04]
	mov	r1, #0
	str	r1, [r0, #0x08]
	mov	r1, #4
	str	r1, [r0, #0x0c]
	dsb
#endif
2:	wfi
	b	2b

@ r0 = NUL-terminated string
puts:
	push	{r4, lr}
	mov	r4, r0
3:	ldrb	r0, [r4], #1
	cmp	r0, #0
	beq	4f
	call	putc
	b	3b
4:	pop	{r4, pc}

@ r0 = character
putc:
	push	{r4, r5, lr}
	mov	r4, r0
#if PROBE_LOG_BASE
	sub	r5, r11, #-M_LOGPTR
	ldr	r5, [r5]
	strb	r4, [r5], #1
	sub	r0, r11, #-M_LOGPTR
	str	r5, [r0]
#endif
	ldr	r5, =UART_BASE
5:	ldr	r0, [r5, #0x18]		@ UFSTAT
	tst	r0, #0x200			@ TX FIFO full
	bne	5b
	str	r4, [r5, #0x20]		@ UTXH
	pop	{r4, r5, pc}

@ r0 = value, printed as eight lowercase hex digits
hex:
	push	{r4, r5, lr}
	mov	r4, r0
	mov	r5, #8
6:	mov	r0, r4, lsr #28
	and	r0, r0, #0xf
	cmp	r0, #10
	addlo	r0, r0, #0x30			@ '0'
	addhs	r0, r0, #0x57			@ 'a' - 10
	call	putc
	lsl	r4, r4, #4
	subs	r5, r5, #1
	bne	6b
	pop	{r4, r5, pc}

nl:
	push	{lr}
	mov	r0, #13
	call	putc
	mov	r0, #10
	call	putc
	pop	{pc}

	.ltorg
