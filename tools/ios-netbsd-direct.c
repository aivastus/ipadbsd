/*
 * Direct iOS -> NetBSD launcher (no iBEC.upgrade, no IMG3, no 45s HFS+ sync,
 * and no external kloader): this binary is the whole iOS-side boot chain.
 *
 * It stages the ~4.9 MiB xz-compressed NetBSD bundle into mlock'd 4 KB pages
 * tagged with {SG_MAGIC0, SG_MAGIC1, page_idx, session_id}, patches the 10 KB
 * a5-xz-stub.bin header at +0x20, writes the stub to physical 0x9f000000
 * (the unused 2 MiB iBootIm carveout), hooks the kernel's S2R resume
 * trampoline so the next wake jumps there instead of returning to iOS, arms
 * an RTC wake, and puts the device to sleep.
 *
 * The handoff is the kloader mechanism reimplemented in-process:
 *
 *   1. task_for_pid(mach_task_self(), 0)      (needs task_for_pid-allow)
 *   2. find the kernel Mach-O header at the 1 GB physmap region
 *   3. copy the first 13 MiB of kernel text into a static buffer
 *   4. scan that buffer for larm_init_tramp:
 *        LDR LR, [PC, LR]; B .; CPSID IF
 *        LDR LR, [PC, #imm]; B .; CPSID IF
 *   5. patch it with { LDR PC, [PC, #-4]; .word 0x9f000000 }
 *   6. sleep with a WakeRelativeToSleep event armed
 *
 * The stub is written and the trampoline patched *before* sleeping (kloader
 * could only do this after the sleep notification fired, which is why the
 * payload had to be tiny). Both writes are read back and verified, and the
 * original trampoline bytes are restored if anything fails, so a failed run
 * leaves iOS able to sleep normally.
 *
 * Only S5L8940X (iPad 2, K93AP/K94AP) is supported: the stub is linked at
 * 0x9f000000 and assumes A5 DRAM at 0x80000000.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <notify.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

extern mach_port_t IOPMFindPowerManagement(mach_port_t);
extern kern_return_t IOPMSleepSystem(mach_port_t);
extern kern_return_t IOPMSchedulePowerEvent(CFDateRef time_to_wake,
    CFStringRef my_id, CFStringRef type);

#define	IOPM_POWER_NOTIFY	"com.apple.powermanagement.systempowerstate"
#define	IOPM_WAKE_RELATIVE	"WakeRelativeToSleep"
#define	IOPM_WAKE_ON_SLEEP_SEC	6.0	/* re-armed as iOS enters S2R */
#define	IOPM_WAKE_PRESLEEP_SEC	8.0	/* armed before we sleep */

#define	SG_MAGIC0	0x4e425344U	/* "NBSD" */
#define	SG_MAGIC1	0x585a5047U	/* "XZPG" */
#define	SG_CHUNK_BYTES	4080U
#define	SG_MAX_PAGES	2048U
#define	PAGE_BYTES	4096U
#define	HDR_OFF		0x20U

#define	DEFAULT_STUB	"/usr/local/netbsd/a5-xz-stub.bin"
#define	DEFAULT_XZ	"/usr/local/netbsd/netbsd-a5-bundle.bin.xz"

/* Apple A5 / S5L8940X (iPad 2,2 K94AP) handoff constants, from kloader. */
#define	A5_SOC_STRING		"S5L8940X"
#define	A5_PHYS_BASE		0x80000000UL	/* kernel physmap base */
#define	A5_LOAD_PHYS		0x9f000000UL	/* stub physical load address */
#define	A5_CARVEOUT_LIMIT	0x9f6fc000UL	/* framebuffer carveout start */
#define	A5_DEST_ADDR		0x80000000UL	/* stub decompression target */
#define	A5_IMAGE_OFFSET		0x1000UL	/* Mach-O header in kernel */
#define	A5_KERNEL_SEARCH	0x81200000UL
#define	A5_KERNEL_DUMP		0xd00000UL	/* 13 MiB of kernel text */
#define	A5_CHUNK		2048U

static void
fail(const char *what)
{
	fprintf(stderr, "%s\n", what);
	exit(1);
}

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
read_soc_is_a5(void)
{
	size_t len = 0;
	if (sysctlbyname("kern.version", NULL, &len, NULL, 0) != 0 || len == 0)
		return -1;
	char *buf = malloc(len);
	if (!buf)
		return -1;
	if (sysctlbyname("kern.version", buf, &len, NULL, 0) != 0) {
		free(buf);
		return -1;
	}
	int ok = strcasestr(buf, A5_SOC_STRING) != NULL;
	if (!ok)
		fprintf(stderr, "kern.version: %s\n", buf);
	free(buf);
	return ok;
}

static task_t
kernel_task_open(void)
{
	task_t task = MACH_PORT_NULL;
	kern_return_t kr = task_for_pid(mach_task_self(), 0, &task);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "task_for_pid(0) failed: %#x "
		    "(needs task_for_pid-allow)\n", kr);
		return MACH_PORT_NULL;
	}
	return task;
}

static vm_address_t
kernel_base_find(task_t task)
{
	vm_region_submap_info_data_64_t info;
	mach_msg_type_number_t info_count = VM_REGION_SUBMAP_INFO_COUNT_64;
	unsigned int depth = 0;
	vm_size_t size = 0;
	vm_address_t addr = A5_KERNEL_SEARCH;

	for (;;) {
		if (vm_region_recurse_64(task, &addr, &size, &depth,
		    (vm_region_info_t)&info, &info_count) != KERN_SUCCESS)
			break;
		if (size > 1024UL * 1024UL * 1024UL) {
			/*
			 * Sometimes on iOS 7 the kernel starts +0x200000 into
			 * the 1 GB physmap region (iphone-dataprotection).
			 */
			pointer_t buf = 0;
			mach_msg_type_number_t sz = 0;

			for (int tweak = 1; tweak >= 0; tweak--) {
				vm_address_t probe = addr + tweak * 0x200000;
				if (vm_read(task, probe + A5_IMAGE_OFFSET,
				    512, &buf, &sz) != KERN_SUCCESS || sz == 0)
					continue;
				uint32_t magic = *(uint32_t *)buf;
				vm_deallocate(mach_task_self(), buf, sz);
				if (magic == MH_MAGIC)
					return probe;
			}
			break;
		}
		addr += size;
	}

	return 0;
}

static void
kernel_dump_read(task_t task, vm_address_t base, uint8_t *dump)
{
	size_t failed = 0;

	for (uint64_t off = 0; off < A5_KERNEL_DUMP; off += A5_CHUNK) {
		pointer_t buf = 0;
		mach_msg_type_number_t sz = 0;

		if (vm_read(task, base + A5_IMAGE_OFFSET + off, A5_CHUNK,
		    &buf, &sz) != KERN_SUCCESS || sz == 0) {
			failed++;
			continue;
		}
		size_t n = sz < A5_CHUNK ? sz : A5_CHUNK;
		memcpy(dump + off, (const void *)buf, n);
		vm_deallocate(mach_task_self(), buf, sz);
	}

	if (failed != 0)
		printf("kernel dump: %zu/%llu chunks unreadable\n", failed,
		    (unsigned long long)(A5_KERNEL_DUMP / A5_CHUNK));
}

static const uint8_t *
find_bytes(const uint8_t *hay, size_t hay_len, const uint8_t *needle,
    size_t needle_len)
{
	if (needle_len == 0 || hay_len < needle_len)
		return NULL;
	for (size_t i = 0; i + needle_len <= hay_len; i++) {
		if (hay[i] == needle[0] &&
		    memcmp(hay + i, needle, needle_len) == 0)
			return hay + i;
	}
	return NULL;
}

/*
 * Returns the offset of larm_init_tramp within the kernel dump, or -1.
 * The hook point is the branch *before* the CPSID, so an indirect LDR
 * signature is backed up by the two bytes of its immediate.
 */
static long
larm_init_tramp_offset(const uint8_t *dump)
{
	static const uint8_t sig_direct[] = {
		0x0e, 0xe0, 0x9f, 0xe7,	/* LDR LR, [PC, LR] */
		0xff, 0xff, 0xff, 0xea,	/* B . */
		0xc0, 0x00, 0x0c, 0xf1,	/* CPSID IF */
	};
	static const uint8_t sig_imm[] = {
		0x9f, 0xe5,		/* LDR LR, [PC, #imm] (low half) */
		0xff, 0xff, 0xff, 0xea,	/* B . */
		0xc0, 0x00, 0x0c, 0xf1,	/* CPSID IF */
	};
	const uint8_t *p;

	p = find_bytes(dump, A5_KERNEL_DUMP, sig_direct, sizeof(sig_direct));
	if (p != NULL)
		return (long)(p - dump);

	p = find_bytes(dump, A5_KERNEL_DUMP, sig_imm, sizeof(sig_imm));
	if (p != NULL)
		return (long)(p - dump) - 2;

	return -1;
}

static int
phys_write(task_t task, vm_address_t kernel_base, uintptr_t phys,
    const void *src, size_t len)
{
	vm_address_t va = kernel_base - A5_PHYS_BASE + phys;

	for (size_t off = 0; off < len; off += A5_CHUNK) {
		size_t n = len - off;
		if (n > A5_CHUNK)
			n = A5_CHUNK;
		if (vm_write(task, va + off,
		    (vm_offset_t)((uintptr_t)src + off), n) != KERN_SUCCESS)
			return -1;
	}
	return 0;
}

static int
phys_verify(task_t task, vm_address_t kernel_base, uintptr_t phys,
    const void *expect, size_t len)
{
	vm_address_t va = kernel_base - A5_PHYS_BASE + phys;
	pointer_t buf = 0;
	mach_msg_type_number_t sz = 0;
	int rc = -1;

	if (vm_read(task, va, (mach_msg_type_number_t)len, &buf, &sz) !=
	    KERN_SUCCESS)
		return -1;
	if (sz == len && memcmp((const void *)buf, expect, len) == 0)
		rc = 0;
	vm_deallocate(mach_task_self(), buf, sz);
	return rc;
}

struct a5_handoff {
	task_t		task;
	vm_address_t	kernel_base;
	vm_address_t	trampoline;
	uint8_t		saved[8];
	bool		hooked;
};

static int
hook_resume_trampoline(struct a5_handoff *h)
{
	const uint32_t shellcode[2] = { 0xe51ff004U, (uint32_t)A5_LOAD_PHYS };
	pointer_t buf = 0;
	mach_msg_type_number_t sz = 0;

	if (vm_read(h->task, h->trampoline, sizeof(h->saved), &buf, &sz) !=
	    KERN_SUCCESS || sz != sizeof(h->saved)) {
		fprintf(stderr, "cannot read larm_init_tramp at %#lx\n",
		    (unsigned long)h->trampoline);
		return -1;
	}
	memcpy(h->saved, (const void *)buf, sizeof(h->saved));
	vm_deallocate(mach_task_self(), buf, sz);

	if (vm_write(h->task, h->trampoline, (vm_offset_t)shellcode,
	    sizeof(shellcode)) != KERN_SUCCESS) {
		fprintf(stderr, "cannot patch larm_init_tramp\n");
		return -1;
	}

	if (vm_read(h->task, h->trampoline, sizeof(shellcode), &buf, &sz) !=
	    KERN_SUCCESS || sz != sizeof(shellcode) ||
	    memcmp((const void *)buf, shellcode, sizeof(shellcode)) != 0) {
		fprintf(stderr, "larm_init_tramp readback mismatch\n");
		(void)vm_write(h->task, h->trampoline,
		    (vm_offset_t)h->saved, sizeof(h->saved));
		return -1;
	}
	vm_deallocate(mach_task_self(), buf, sz);

	h->hooked = true;
	return 0;
}

static void
unhook_resume_trampoline(struct a5_handoff *h)
{
	if (!h->hooked)
		return;
	(void)vm_write(h->task, h->trampoline, (vm_offset_t)h->saved,
	    sizeof(h->saved));
	h->hooked = false;
}

static kern_return_t
arm_wake(CFTimeInterval delay)
{
	CFDateRef when = CFDateCreate(kCFAllocatorDefault,
	    CFAbsoluteTimeGetCurrent() + delay);
	if (when == NULL)
		return KERN_FAILURE;
	kern_return_t kr = IOPMSchedulePowerEvent(when, NULL,
	    CFSTR(IOPM_WAKE_RELATIVE));
	CFRelease(when);
	return kr;
}

/*
 * The stub is written before sleeping, but kloader only ever wrote it from
 * the sleep notification, so it is rewritten once more there: if iOS touches
 * the iBootIm carveout while entering S2R, the copy that matters is the last
 * one.  Errors are ignored; the pre-sleep copy and its readback stand.
 */
static struct {
	task_t		task;
	vm_address_t	kernel_base;
	const uint8_t	*stub;
	size_t		stub_len;
} g_rewrite;

static void
watch_sleep_entry(void)
{
	static bool armed = false;
	int token = 0;

	(void)notify_register_dispatch(IOPM_POWER_NOTIFY, &token,
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0),
	    ^(int t) {
		(void)t;
		if (armed)
			return;
		armed = true;
		if (g_rewrite.stub != NULL)
			(void)phys_write(g_rewrite.task,
			    g_rewrite.kernel_base, A5_LOAD_PHYS,
			    g_rewrite.stub, g_rewrite.stub_len);
		(void)arm_wake(IOPM_WAKE_ON_SLEEP_SEC);
	});
}

static int
request_sleep(void)
{
	mach_port_t pm = IOPMFindPowerManagement(MACH_PORT_NULL);
	if (pm == MACH_PORT_NULL) {
		fprintf(stderr, "IOPMFindPowerManagement failed\n");
		return -1;
	}

	for (int i = 0; i < 10; i++) {
		kern_return_t kr = IOPMSleepSystem(pm);
		if (kr == KERN_SUCCESS)
			return 0;
		fprintf(stderr, "IOPMSleepSystem returned %#x, retrying\n", kr);
		sleep(1);
	}
	return -1;
}

int
main(int argc, char **argv)
{
	const char *stub_path = (argc > 1) ? argv[1] : DEFAULT_STUB;
	const char *xz_path = (argc > 2) ? argv[2] : DEFAULT_XZ;

	if (argc > 3) {
		fprintf(stderr, "usage: %s [stub] [bundle.xz]\n", argv[0]);
		return 2;
	}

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

	if (sysconf(_SC_PAGESIZE) != PAGE_BYTES)
		fail("unexpected VM page size");

	size_t stub_len = 0, xz_len = 0;
	uint8_t *stub = read_all(stub_path, 65536, &stub_len);
	if (!stub || stub_len < HDR_OFF + 24) {
		fprintf(stderr, "failed to read stub %s\n", stub_path);
		return 1;
	}
	if (stub_len > A5_CARVEOUT_LIMIT - A5_LOAD_PHYS) {
		fprintf(stderr, "stub is %zu bytes, does not fit below %#lx\n",
		    stub_len, (unsigned long)A5_CARVEOUT_LIMIT);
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
	uint32_t sess = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16) ^
	    0xa5a55a5aU;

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
		fprintf(stderr, "mlock(%zu) failed: %s\n", pool_len,
		    strerror(errno));
		return 1;
	}

	/* Patch a5_xz_hdr at +0x20 in the stub (in memory; no staged file). */
	uint32_t *shdr = (uint32_t *)(stub + HDR_OFF);
	if (shdr[2] != (uint32_t)A5_DEST_ADDR) {
		fprintf(stderr, "stub dest_addr is %#x, expected %#lx\n",
		    shdr[2], (unsigned long)A5_DEST_ADDR);
		return 1;
	}
	shdr[0] = (uint32_t)xz_len;		/* compressed_size */
	/* shdr[1] = uncompressed_size (from build-a5-direct.py) */
	/* shdr[2] = dest_addr (0x80000000) */
	shdr[3] = (uint32_t)stub_len;		/* total_image_size */
	shdr[4] = npages;			/* sg_page_count */
	shdr[5] = sess;				/* sg_session_id */

	int soc = read_soc_is_a5();
	if (soc < 0)
		fail("failed to read kern.version");
	if (soc == 0)
		fail("this is not an S5L8940X; the A5 stub cannot be used");

	/* Flush the HFS+ journal: iOS is not coming back. */
	for (int i = 0; i < 10; i++)
		sync();

	struct a5_handoff h = { .task = MACH_PORT_NULL };
	h.task = kernel_task_open();
	if (h.task == MACH_PORT_NULL)
		return 1;

	h.kernel_base = kernel_base_find(h.task);
	if (h.kernel_base == 0)
		fail("failed to find kernel base");

	static uint8_t kernel_dump[A5_KERNEL_DUMP];
	kernel_dump_read(h.task, h.kernel_base, kernel_dump);

	long tramp_off = larm_init_tramp_offset(kernel_dump);
	if (tramp_off < 0)
		fail("failed to locate larm_init_tramp in the kernel dump");

	h.trampoline = h.kernel_base + A5_IMAGE_OFFSET + (vm_address_t)tramp_off;

	vm_address_t stub_va = h.kernel_base - A5_PHYS_BASE + A5_LOAD_PHYS;
	printf("kernel_base      %#lx\n", (unsigned long)h.kernel_base);
	printf("larm_init_tramp  %#lx\n", (unsigned long)h.trampoline);
	printf("stub             %zu bytes -> phys %#lx (VA %#lx)\n",
	    stub_len, (unsigned long)A5_LOAD_PHYS, (unsigned long)stub_va);
	printf("bundle           %zu bytes in %u tagged pages (%zu mlocked)\n",
	    xz_len, npages, pool_len);

	if (phys_write(h.task, h.kernel_base, A5_LOAD_PHYS, stub, stub_len) != 0)
		fail("vm_write of the stub failed");
	if (phys_verify(h.task, h.kernel_base, A5_LOAD_PHYS, stub, stub_len) != 0)
		fail("stub readback mismatch");

	/* Keep the buffer alive for the sleep-entry rewrite below. */
	g_rewrite.task = h.task;
	g_rewrite.kernel_base = h.kernel_base;
	g_rewrite.stub = stub;
	g_rewrite.stub_len = stub_len;

	if (hook_resume_trampoline(&h) != 0) {
		fprintf(stderr, "resume hook failed; kernel text unchanged\n");
		return 1;
	}

	watch_sleep_entry();
	kern_return_t wkr = arm_wake(IOPM_WAKE_PRESLEEP_SEC);
	if (wkr != KERN_SUCCESS)
		printf("wake arm returned %#x (continuing)\n", wkr);

	printf("Handoff armed: sleeping, device should wake in %.0f s\n",
	    IOPM_WAKE_PRESLEEP_SEC);

	if (request_sleep() != 0) {
		unhook_resume_trampoline(&h);
		fail("IOPMSleepSystem failed; resume path restored");
	}

	/* Unreachable when the wake lands: the stub takes over the CPU. */
	for (;;)
		sleep(60);
}
