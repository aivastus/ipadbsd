/*
 * a5-fbshot -- dump the NetBSD wsdisplay/genfb framebuffer to stdout.
 *
 * Output format:
 *   16-byte little-endian header: magic "FBSH", width, height, stride
 *   followed by (height * stride) raw framebuffer bytes (x8r8g8b8 on A5).
 *
 * Usage:
 *   fbshot [/dev/ttyE0] > fb.raw
 *   ssh root@netbsd.local 'fbshot | gzip -1' | gunzip > fb.raw
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <dev/wscons/wsconsio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			err(1, "write");
		}
		p += (size_t)n;
		len -= (size_t)n;
	}
}

int
main(int argc, char **argv)
{
	const char *dev = (argc > 1) ? argv[1] : "/dev/ttyE0";
	struct wsdisplayio_fbinfo fbi;
	int fd, orig_mode = -1, mode;
	bool changed_mode = false;
	size_t bytes, map_len;
	void *map;
	uint32_t hdr[4];

	fd = open(dev, O_RDWR);
	if (fd < 0)
		fd = open(dev, O_RDONLY);
	if (fd < 0)
		err(1, "open %s", dev);

	if (ioctl(fd, WSDISPLAYIO_GET_FBINFO, &fbi) < 0)
		err(1, "WSDISPLAYIO_GET_FBINFO");

	if (fbi.fbi_width == 0 || fbi.fbi_height == 0 ||
	    fbi.fbi_stride < fbi.fbi_width * 4U ||
	    fbi.fbi_bitsperpixel != 32)
		errx(1, "unsupported fb %ux%u stride %u bpp %u",
		    fbi.fbi_width, fbi.fbi_height,
		    fbi.fbi_stride, fbi.fbi_bitsperpixel);

	bytes = (size_t)fbi.fbi_height * (size_t)fbi.fbi_stride;
	map_len = (size_t)fbi.fbi_fboffset + bytes;
	if (fbi.fbi_fbsize > map_len)
		map_len = (size_t)fbi.fbi_fbsize;

	map = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		if (ioctl(fd, WSDISPLAYIO_GMODE, &orig_mode) == 0 &&
		    orig_mode != WSDISPLAYIO_MODE_DUMBFB) {
			mode = WSDISPLAYIO_MODE_DUMBFB;
			if (ioctl(fd, WSDISPLAYIO_SMODE, &mode) == 0)
				changed_mode = true;
		}
		map = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, 0);
	}
	if (map == MAP_FAILED) {
		int saved = errno;
		if (changed_mode)
			(void)ioctl(fd, WSDISPLAYIO_SMODE, &orig_mode);
		errno = saved;
		err(1, "mmap %s (%zu bytes)", dev, map_len);
	}

	/* Snapshot into heap so we can restore console mode immediately. */
	uint8_t *copy = malloc(bytes);
	if (copy == NULL)
		err(1, "malloc %zu", bytes);
	memcpy(copy, (const uint8_t *)map + fbi.fbi_fboffset, bytes);

	munmap(map, map_len);
	if (changed_mode)
		(void)ioctl(fd, WSDISPLAYIO_SMODE, &orig_mode);
	close(fd);

	hdr[0] = 0x48534246U;	/* "FBSH" */
	hdr[1] = fbi.fbi_width;
	hdr[2] = fbi.fbi_height;
	hdr[3] = fbi.fbi_stride;
	write_all(STDOUT_FILENO, hdr, sizeof(hdr));
	write_all(STDOUT_FILENO, copy, bytes);
	free(copy);
	return 0;
}
