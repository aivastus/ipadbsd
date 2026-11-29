/* Minimal /sbin/init for the A5 ramdisk: open the console, say so, idle. */
	.syntax unified
	.arm
	.text
	.global _start
	.type _start, %function
_start:
	adr	r0, console_path
	mov	r1, #2			@ O_RDWR
	mov	r2, #0
	mov	r7, #5			@ SYS_open
	svc	#0
	cmp	r0, #0
	movlt	r0, #1
	adr	r1, banner
	mov	r2, #(banner_end - banner)
	mov	r7, #4			@ SYS_write
	svc	#0
1:
	mov	r7, #20			@ SYS_getpid; a scheduling point
	svc	#0
	b	1b
	.size _start, .-_start
console_path:
	.asciz "/dev/console"
banner:
	.ascii "\nramdisk: root mounted, init running\n"
banner_end:

/* NetBSD-branded ELF note, required by exec_elf()'s isnetbsd check. */
	.section .note.netbsd.ident,"a",%note
	.align 2
	.long 7			@ n_namesz ("NetBSD\0")
	.long 4			@ n_descsz
	.long 1			@ n_type (NT_NETBSD_IDENT)
	.ascii "NetBSD\0\0"
	.long 1000000000	@ __NetBSD_Version__ (10.0)
	.align 2
