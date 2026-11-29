/*
 * Type a line into the ramdisk console with TIOCSTI.
 *
 * QEMU's virt machine has no A5 UART model and the console tty is fed by the
 * UART's interrupt handler, so a test harness cannot send keystrokes to the
 * guest.  This helper queues the characters in the tty's input path instead,
 * which is what the shell would have read from the UART, and lets the gate
 * exercise a command through the console without a terminal.
 *
 * Usage: a5-console-type 'command and arguments'
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/ttycom.h>

#include <err.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

static void
put(int fd, int c)
{
	const char ch = (char)c;

	if (ioctl(fd, TIOCSTI, &ch) != 0)
		err(1, "TIOCSTI");
}

int
main(int argc, char **argv)
{
	int fd, i;

	if (argc != 2)
		errx(1, "usage: %s 'command'", getprogname());

	fd = open("/dev/console", O_RDWR);
	if (fd < 0)
		err(1, "/dev/console");

	for (i = 0; argv[1][i] != '\0'; i++)
		put(fd, argv[1][i]);
	put(fd, '\n');

	(void)close(fd);
	return 0;
}
