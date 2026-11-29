/* Minimal /sbin/init for the A5 ramdisk: open the console, say so, run a shell.
 *
 * NetBSD/arm encodes the syscall number in the SWI immediate (the
 * 0xa00000 | SYS_* form; see <arm/swi.h>), not in r7.  "svc #0" is
 * the indirect SYS_syscall, which uses r0 (here the path pointer) as
 * the number and lands in an unimplemented slot.
 *
 * The console is opened three times so stdin, stdout and stderr are all
 * the console without needing dup2; the first process has an empty fd
 * table, so these become fds 0, 1 and 2.
 */
	.syntax unified
	.arm
	.text
	.global _start
	.type _start, %function
_start:
	adr	r0, console_path
	mov	r1, #2			@ O_RDWR
	mov	r2, #0
	svc	#0xa00005		@ SYS_open -> fd 0
	adr	r0, console_path
	mov	r1, #2
	mov	r2, #0
	svc	#0xa00005		@ SYS_open -> fd 1
	adr	r0, console_path
	mov	r1, #2
	mov	r2, #0
	svc	#0xa00005		@ SYS_open -> fd 2
	mov	r0, #1
	adr	r1, banner
	mov	r2, #(banner_end - banner)
	svc	#0xa00004		@ SYS_write
	adr	r0, sh_path
	adr	r1, argv
	adr	r2, envp
	svc	#0xa0003b		@ SYS_execve
	mov	r0, #1
	svc	#0xa00001		@ SYS_exit, only if execve failed
	.size _start, .-_start

console_path:
	.asciz "/dev/console"
sh_path:
	.asciz "/bin/sh"
banner:
	.ascii "\nramdisk: root mounted, init running\n"
banner_end:
	.align 2
argv:
	.word sh_arg, sh_dash_i, 0
sh_arg:
	.asciz "sh"
sh_dash_i:
	.asciz "-i"
envp:
	.word env_path, env_term, 0
env_path:
	.asciz "PATH=/bin:/sbin"
env_term:
	.asciz "TERM=dumb"

/* NetBSD-branded ELF note, required by exec_elf()'s isnetbsd check. */
	.section .note.netbsd.ident,"a",%note
	.align 2
	.long 7			@ n_namesz ("NetBSD\0")
	.long 4			@ n_descsz
	.long 1			@ n_type (NT_NETBSD_IDENT)
	.ascii "NetBSD\0\0"
	.long 1000000000	@ __NetBSD_Version__ (10.0)
	.align 2
