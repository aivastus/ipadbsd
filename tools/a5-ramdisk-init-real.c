/*
 * Second-stage /sbin/init.real for the A5 ramdisk.
 *
 * PID 1 is a process-group leader, so its own setsid() cannot make a new
 * session.  Run /etc/rc once (if present) to configure networking, then fork
 * interactive shells on /dev/console and (when the USB CDC-ACM gadget is
 * attached) /dev/ttyU0.  Each child starts a session, acquires its tty via
 * TIOCSCTTY, reopens the terminal after TIOCSCTTY so the vnode layer binds
 * /dev/tty to the controlling vnode, and execs /bin/sh -i.  PID 1 reaps
 * children and respawns either shell with a bounded retry backoff.
 */

#include <sys/types.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/ttycom.h>
#include <fs/ptyfs/ptyfs.h>
#include <ufs/ufs/ufsmount.h>

#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void
remount_root_rw(void)
{
	struct ufs_args args;
	struct ptyfs_args pargs;

	memset(&args, 0, sizeof(args));
	(void)mount(MOUNT_FFS, "/", MNT_UPDATE, &args, sizeof(args));

	memset(&pargs, 0, sizeof(pargs));
	pargs.version = PTYFS_ARGSVERSION;
	pargs.gid = 4;		/* tty */
	pargs.mode = 0620;
	(void)mount(MOUNT_PTYFS, "/dev/pts", 0, &pargs, sizeof(pargs));
}

static void
run_rc_once(void)
{
	pid_t pid;

	if (access("/etc/rc", X_OK) != 0)
		return;

	pid = fork();
	if (pid == 0) {
		int fd;

		(void)setsid();
		fd = open("/dev/null", O_RDONLY);
		if (fd >= 0) {
			(void)dup2(fd, 0);
			if (fd > 2)
				(void)close(fd);
		}
		fd = open("/var/log/rc.log", O_WRONLY | O_CREAT | O_APPEND,
		    0644);
		if (fd >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
			if (fd > 2)
				(void)close(fd);
		}
		(void)execl("/bin/sh", "sh", "/etc/rc", NULL);
		_exit(1);
	}
	if (pid > 0)
		(void)waitpid(pid, NULL, 0);
}

static bool
tty_available(const char *path)
{
	int fd;

	fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0)
		return false;
	(void)close(fd);
	return true;
}

static pid_t
spawn_shell(const char *tty_path, bool run_wdogtest)
{
	pid_t pid;

	pid = fork();
	if (pid != 0)
		return pid;

	if (setsid() < 0)
		_exit(1);
	{
		int fd1, fd2;

		fd1 = open(tty_path, O_RDWR);
		if (fd1 < 0)
			_exit(1);
		(void)ioctl(fd1, TIOCSCTTY, 0);
		/*
		 * Reopen after TIOCSCTTY so the vnode layer records the
		 * controlling vnode for /dev/tty.
		 */
		fd2 = open(tty_path, O_RDWR);
		if (fd2 >= 0) {
			(void)close(fd1);
			fd1 = fd2;
		}
		(void)dup2(fd1, 0);
		(void)dup2(fd1, 1);
		(void)dup2(fd1, 2);
		if (fd1 > 2)
			(void)close(fd1);
	}

	/*
	 * Test images carry a script that types a command into the console
	 * (TIOCSTI) before the shell starts, so the gate can exercise a
	 * console command without a UART model.  Absent from normal images.
	 */
	if (run_wdogtest && access("/etc/wdogtest", X_OK) == 0) {
		const pid_t tp = fork();

		if (tp == 0) {
			(void)execl("/bin/sh", "sh", "/etc/wdogtest", NULL);
			_exit(1);
		}
		if (tp > 0)
			(void)waitpid(tp, NULL, 0);
	}

	(void)execl("/bin/sh", "sh", "-i", NULL);
	_exit(1);
}

int
main(void)
{
	pid_t con_pid = -1;
	pid_t acm_pid = -1;
	time_t con_next = 0;
	time_t acm_next = 0;
	bool has_acm;
	bool first_console = true;

	(void)setenv("PATH", "/sbin:/bin:/usr/sbin:/usr/bin", 1);
	(void)setenv("TERM", "vt100", 1);

	remount_root_rw();
	run_rc_once();
	has_acm = tty_available("/dev/ttyU0");

	for (;;) {
		time_t now = time(NULL);
		bool pending_retry = false;
		pid_t done;

		if (con_pid < 0) {
			if (now >= con_next) {
				con_pid = spawn_shell("/dev/console",
				    first_console);
				first_console = false;
				if (con_pid < 0) {
					con_next = now + 1;
					pending_retry = true;
				}
			} else {
				pending_retry = true;
			}
		}

		if (has_acm && acm_pid < 0) {
			if (now >= acm_next) {
				acm_pid = spawn_shell("/dev/ttyU0", false);
				if (acm_pid < 0) {
					acm_next = now + 1;
					pending_retry = true;
				}
			} else {
				pending_retry = true;
			}
		}

		if (con_pid < 0 && acm_pid < 0) {
			(void)sleep(1);
			continue;
		}

		done = waitpid(-1, NULL, pending_retry ? WNOHANG : 0);
		if (done <= 0) {
			(void)sleep(1);
			continue;
		}
		now = time(NULL);
		if (done == con_pid) {
			con_pid = -1;
			con_next = now + 1;
		} else if (done == acm_pid) {
			acm_pid = -1;
			acm_next = now + 1;
		}
	}
}
