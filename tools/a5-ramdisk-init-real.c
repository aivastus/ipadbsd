/*
 * Second-stage /sbin/init.real for the A5 ramdisk.
 *
 * PID 1 is a process-group leader, so its own setsid() cannot make a new
 * session.  Fork a child instead: the child is not a group leader, starts a
 * session, makes the console its controlling tty (TIOCSCTTY), reopens the
 * console so the vnode layer records the controlling vnode for /dev/tty, and
 * execs an interactive shell with job control.  The parent waits and starts
 * another shell if it exits.
 *
 * The console is already open on fds 0-2 from the assembly wrapper.
 */

#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/ttycom.h>

#include <fcntl.h>
#include <unistd.h>

int
main(void)
{
	pid_t pid;

	for (;;) {
		pid = fork();
		if (pid == 0) {
			int fd;

			setsid();
			(void)ioctl(0, TIOCSCTTY, 0);
			fd = open("/dev/console", O_RDWR);
			if (fd >= 0) {
				(void)dup2(fd, 0);
				(void)dup2(fd, 1);
				(void)dup2(fd, 2);
				if (fd > 2)
					(void)close(fd);
			}

			/*
			 * Test images carry a script that types a command into the
			 * console (TIOCSTI) before the shell starts, so the gate can
			 * exercise a console command without a UART model.  It is
			 * absent from the normal ramdisk.
			 */
			if (access("/etc/wdogtest", X_OK) == 0) {
				const pid_t tp = fork();

				if (tp == 0) {
					(void)execl("/bin/sh", "sh",
					    "/etc/wdogtest", NULL);
					_exit(1);
				}
				if (tp > 0)
					(void)waitpid(tp, NULL, 0);
			}
			(void)execl("/bin/sh", "sh", "-i", NULL);
			_exit(1);
		}
		if (pid < 0) {
			(void)sleep(1);
			continue;
		}
		(void)waitpid(pid, NULL, 0);
	}
}
