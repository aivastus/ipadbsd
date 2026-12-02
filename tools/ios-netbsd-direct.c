/*
 * Direct iOS -> NetBSD launcher (no iBEC.upgrade, no IMG3, no 45s HFS+ sync).
 *
 * Stages the ~4.87 MiB xz-compressed NetBSD bundle into mlock'd 4 KB pages
 * tagged with {SG_MAGIC0, SG_MAGIC1, page_idx, session_id}, patches the 10 KB
 * a5-xz-stub.bin header at +0x20, writes /tmp/a5-xz-stage.bin, and spawns
 * /usr/local/cascadia/kloader /tmp/a5-xz-stage.bin via posix_spawn while
 * keeping the wired pool resident in RAM until kloader sleeps & wakes.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t IOPMSchedulePowerEvent(CFDateRef time_to_wake,
    CFStringRef my_id, CFStringRef type);

#define	IOPM_POWER_NOTIFY	"com.apple.powermanagement.systempowerstate"
#define	IOPM_WAKE_FALLBACK_SEC	12.0
#define	IOPM_WAKE_ON_SLEEP_SEC	6.0
#define	IOPM_WAKE_RELATIVE	"WakeRelativeToSleep"

extern char **environ;

#define	SG_MAGIC0	0x4e425344U	/* "NBSD" */
#define	SG_MAGIC1	0x585a5047U	/* "XZPG" */
#define	SG_CHUNK_BYTES	4080U
#define	SG_MAX_PAGES	2048U
#define	PAGE_BYTES	4096U
#define	HDR_OFF		0x20U

#define	DEFAULT_STUB	"/usr/local/netbsd/a5-xz-stub.bin"
#define	DEFAULT_XZ	"/usr/local/netbsd/netbsd-a5-bundle.bin.xz"
#define	DEFAULT_KLOADER	"/usr/local/cascadia/kloader"
#define	STAGE_PATH	"/tmp/a5-xz-stage.bin"

static uint8_t *
read_all(const char *path, size_t max_len, size_t *out_len)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size <= 0 ||
	    (uint64_t)st.st_size > (uint64_t)max_len) {
		fprintf(stderr, "invalid size for %s\n", path);
		close(fd);
		return NULL;
	}
	size_t len = (size_t)st.st_size;
	uint8_t *buf = malloc(len);
	if (!buf) {
		close(fd);
		return NULL;
	}
	size_t got = 0;
	while (got < len) {
		ssize_t n = read(fd, buf + got, len - got);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (n == 0) {
			free(buf);
			close(fd);
			return NULL;
		}
		got += (size_t)n;
	}
	close(fd);
	*out_len = len;
	return buf;
}

static int
write_all(int fd, const uint8_t *buf, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = write(fd, buf + sent, len - sent);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		sent += (size_t)n;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	const char *stub_path = (argc > 1) ? argv[1] : DEFAULT_STUB;
	const char *xz_path = (argc > 2) ? argv[2] : DEFAULT_XZ;
	const char *kloader_path = (argc > 3) ? argv[3] : DEFAULT_KLOADER;

	setvbuf(stdout, NULL, _IONBF, 0);
	(void)setsid();
	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);

	/* Raise Jetsam limit to 64 MB in case launched under launchd. */
	(void)syscall(440, 6, getpid(), 64, NULL, 0);
	(void)syscall(440, 5, getpid(), -1, NULL, 0);

	/* Raise RLIMIT_MEMLOCK so mlock() succeeds for 5+ MiB. */
	struct rlimit rl = { 16 * 1024 * 1024, 16 * 1024 * 1024 };
	(void)setrlimit(RLIMIT_MEMLOCK, &rl);

	if (sysconf(_SC_PAGESIZE) != PAGE_BYTES) {
		fprintf(stderr, "unexpected VM page size\n");
		return 1;
	}

	size_t stub_len = 0, xz_len = 0;
	uint8_t *stub = read_all(stub_path, 65536, &stub_len);
	if (!stub || stub_len < HDR_OFF + 24) {
		fprintf(stderr, "failed to read stub %s\n", stub_path);
		return 1;
	}
	uint8_t *xz = read_all(xz_path, SG_MAX_PAGES * SG_CHUNK_BYTES, &xz_len);
	if (!xz) {
		fprintf(stderr, "failed to read xz %s\n", xz_path);
		return 1;
	}

	uint32_t npages = (uint32_t)((xz_len + SG_CHUNK_BYTES - 1) / SG_CHUNK_BYTES);
	if (npages == 0 || npages > SG_MAX_PAGES) {
		fprintf(stderr, "invalid page count %u\n", npages);
		return 1;
	}
	size_t pool_len = (size_t)npages * PAGE_BYTES;
	uint8_t *pool = valloc(pool_len);
	if (!pool) {
		fprintf(stderr, "valloc %zu failed\n", pool_len);
		return 1;
	}
	uint32_t sess = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16) ^ 0xa5a55a5aU;

	for (uint32_t i = 0; i < npages; i++) {
		uint8_t *pg = pool + (size_t)i * PAGE_BYTES;
		uint32_t *hdr = (uint32_t *)pg;
		uint32_t off = i * SG_CHUNK_BYTES;
		uint32_t rem = (uint32_t)xz_len - off;
		uint32_t clen = (rem < SG_CHUNK_BYTES) ? rem : SG_CHUNK_BYTES;
		hdr[0] = SG_MAGIC0;
		hdr[1] = SG_MAGIC1;
		hdr[2] = i;
		hdr[3] = sess;
		memcpy(pg + 16, xz + off, clen);
		if (clen < SG_CHUNK_BYTES)
			memset(pg + 16 + clen, 0, SG_CHUNK_BYTES - clen);
	}
	free(xz);

	if (mlock(pool, pool_len) != 0) {
		fprintf(stderr, "mlock(%zu) failed: %s\n",
		    pool_len, strerror(errno));
		return 1;
	}

	/* Patch a5_xz_hdr at +0x20 in stub */
	uint32_t *shdr = (uint32_t *)(stub + HDR_OFF);
	shdr[0] = (uint32_t)xz_len;		/* compressed_size */
	/* shdr[1] = uncompressed_size (from build-a5-direct.py) */
	/* shdr[2] = dest_addr (0x80000000) */
	shdr[3] = (uint32_t)stub_len;		/* total_image_size */
	shdr[4] = npages;			/* sg_page_count */
	shdr[5] = sess;				/* sg_session_id */

	unlink(STAGE_PATH);
	int sfd = open(STAGE_PATH, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (sfd < 0 || write_all(sfd, stub, stub_len) != 0 || close(sfd) != 0) {
		fprintf(stderr, "write %s failed: %s\n", STAGE_PATH, strerror(errno));
		return 1;
	}
	free(stub);

	/*
	 * Schedule a fallback RTC wake (+12 s) before spawning kloader, and
	 * also hook kIOPMSystemPowerStateNotify to schedule a tighter (+6 s)
	 * wake right as iOS enters S2R — reliable even right after an iOS boot.
	 */
	{
		CFDateRef fb = CFDateCreate(kCFAllocatorDefault,
		    CFAbsoluteTimeGetCurrent() + IOPM_WAKE_FALLBACK_SEC);
		if (fb != NULL) {
			kern_return_t wkr = IOPMSchedulePowerEvent(fb, NULL,
			    CFSTR(IOPM_WAKE_RELATIVE));
			CFRelease(fb);
			printf("Scheduled fallback RTC wake (+%.1fs, kr=%#x)\n",
			    IOPM_WAKE_FALLBACK_SEC, wkr);
		}
	}
	int pm_tok = 0;
	__block bool pm_armed = false;
	(void)notify_register_dispatch(IOPM_POWER_NOTIFY, &pm_tok,
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0),
	    ^(int t) {
		(void)t;
		if (pm_armed)
			return;
		pm_armed = true;
		CFDateRef wd = CFDateCreate(kCFAllocatorDefault,
		    CFAbsoluteTimeGetCurrent() + IOPM_WAKE_ON_SLEEP_SEC);
		if (wd != NULL) {
			(void)IOPMSchedulePowerEvent(wd, NULL,
			    CFSTR(IOPM_WAKE_RELATIVE));
			CFRelease(wd);
		}
	});

	printf("Staged %u mlock'd pages (%zu bytes, sess=%#x); spawning %s %s\n",
	    npages, pool_len, sess, kloader_path, STAGE_PATH);

	char *kargv[] = { (char *)kloader_path, (char *)STAGE_PATH, NULL };
	pid_t child = -1;
	int rc = posix_spawn(&child, kloader_path, NULL, NULL, kargv, environ);
	if (rc != 0) {
		fprintf(stderr, "posix_spawn %s failed: %s\n",
		    kloader_path, strerror(rc));
		return 1;
	}

	int status = 0;
	if (waitpid(child, &status, 0) < 0)
		return 1;
	if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
		fprintf(stderr, "kloader exited %d\n", WEXITSTATUS(status));
		return WEXITSTATUS(status);
	}
	if (WIFSIGNALED(status)) {
		fprintf(stderr, "kloader killed by signal %d\n", WTERMSIG(status));
		return 128 + WTERMSIG(status);
	}
	/* Keep wired pool alive until sleep/wake completes. */
	for (;;)
		sleep(60);
}
