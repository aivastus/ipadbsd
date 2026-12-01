/* First-stage /sbin/init for the A5 ramdisk.
 *
 * The kernel starts PID 1 with an empty descriptor table.  A static libc
 * process cannot be the first exec target here (it stalls before main), so
 * this small assembly wrapper opens the console, announces the ramdisk and
 * execs the real init as a normal user exec.  The C init then forks a child,
 * starts a session, takes the console as its controlling tty and runs the
 * interactive shell.
 */
	.syntax unified
	.arm
	.text
	.global _start
	.type _start, %function
_start:
	adr	r0, console_path
	mov	r1, #2			@ O_RDWR | O_NOCTTY (0x8002)
	orr	r1, r1, #0x8000
	mov	r2, #0
	svc	#0xa00005		@ SYS_open -> fd 0
	adr	r0, console_path
	mov	r1, #2
	orr	r1, r1, #0x8000
	mov	r2, #0
	svc	#0xa00005		@ SYS_open -> fd 1
	adr	r0, console_path
	mov	r1, #2
	orr	r1, r1, #0x8000
	mov	r2, #0
	svc	#0xa00005		@ SYS_open -> fd 2

	mov	r0, #1
	adr	r1, banner
	mov	r2, #(banner_end - banner)
	svc	#0xa00004		@ SYS_write

	adr	r0, init_path
	adr	r1, argv
	adr	r2, envp
	svc	#0xa0003b		@ SYS_execve
	mov	r0, #1
	svc	#0xa00001		@ SYS_exit, only if execve failed
	.size _start, .-_start

console_path:
	.asciz "/dev/console"
init_path:
	.asciz "/sbin/init.real"
banner:
	.ascii "\nramdisk: root mounted, init running\n"
banner_end:
	.align 2
argv:
	.word init_arg, 0
init_arg:
	.asciz "init"
envp:
	.word env_path, 0
env_path:
	.asciz "PATH=/bin:/sbin"

/* NetBSD-branded ELF note, required by exec_elf()'s isnetbsd check. */
	.section .note.netbsd.ident,"a",%note
	.align 2
	.long 7			@ n_namesz ("NetBSD\0")
	.long 4			@ n_descsz
	.long 1			@ n_type (NT_NETBSD_IDENT)
	.ascii "NetBSD\0\0"
	.long 1000000000	@ __NetBSD_Version__ (10.0)
	.align 2
