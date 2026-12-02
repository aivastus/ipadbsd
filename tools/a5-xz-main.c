/*
 * Apple A5 direct kloader self-extracting XZ loader (0x9f000000 -> 0x80000000).
 *
 * All stub runtime state lives in the unused 2 MiB iBootIm carveout
 * (0x9f000000..0x9f1fffff), never touching XNU's allocatable DRAM before
 * the read-only pass-1 scan completes:
 *   0x9f000000..0x9f00ffff : stub code + vectors + header
 *   0x9f010000..0x9f01ffff : stack (64 KB)
 *   0x9f020000..0x9f023fff : 16 KB identity L1 TTBR0 table
 *   0x9f024000..0x9f02ffff : .bss (page_pa[4096] + seen bitmap)
 *   0x9f030000..0x9f07ffff : xz_dec bump heap (320 KB)
 *   0x9f080000..0x9f1fffff : 1.5 MiB (384 pages) collision-evacuation scratch
 */

#include <stddef.h>
#include <stdint.h>
#include "xz-embedded/xz_config.h"

struct a5_xz_header {
	uint32_t compressed_size;
	uint32_t uncompressed_size;
	uint32_t dest_addr;
	uint32_t total_image_size;
	uint32_t sg_page_count;
	uint32_t sg_session_id;
};

extern struct a5_xz_header a5_xz_hdr;
extern const uint8_t _payload_start[];

extern void a5_mmu_enable(uint32_t ttbr0);
extern void a5_mmu_disable_and_jump(uint32_t entry_addr) __attribute__((noreturn));

#define	L1_TTBR_ADDR	0x9f020000U	/* 16 KB aligned */
#define	HEAP_BASE	0x9f030000U
#define	HEAP_LIMIT	0x9f080000U
#define	EVAC_BASE	0x9f080000U	/* 1.5 MiB = 384 pages */
#define	EVAC_MAX_PAGES	384U

#define	SG_MAGIC0	0x4e425344U	/* "NBSD" */
#define	SG_MAGIC1	0x585a5047U	/* "XZPG" */
#define	SG_CHUNK_BYTES	4080U
#define	SG_MAX_PAGES	2048U		/* up to 8 MiB compressed stream */

#define	DRAM_START	0x80000000U
#define	DRAM_SCAN_END	0x9f000000U	/* stop below 0x9f000000 carveout */
#define	GATHER_MIN_PA	0x84000000U	/* above 0x80000000..0x82001000 dest */
#define	GATHER_SLOT_SZ	0x00800000U	/* 8 MiB gather slot */

#define	A5_WDT_BASE	0x3f103020U
#define	A5_WDT_CLR	(*(volatile uint32_t *)(A5_WDT_BASE + 0x00))
#define	A5_WDT_LOAD	(*(volatile uint32_t *)(A5_WDT_BASE + 0x04))
#define	A5_WDT_INT	(*(volatile uint32_t *)(A5_WDT_BASE + 0x08))
#define	A5_WDT_CTL	(*(volatile uint32_t *)(A5_WDT_BASE + 0x0c))
#define	A5_WDT_HZ	24000000U
#define	A5_WDT_SECS	120U

static uintptr_t heap_cur = HEAP_BASE;
static uint32_t page_pa[SG_MAX_PAGES];
static uint8_t page_seen[SG_MAX_PAGES / 8U];

void *
a5_xz_alloc(size_t size)
{
	uintptr_t p = (heap_cur + 15U) & ~(uintptr_t)15U;
	if (size == 0 || p > HEAP_LIMIT || size > (size_t)(HEAP_LIMIT - p))
		return NULL;
	heap_cur = p + size;
	return (void *)p;
}

void *
memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	if ((((uintptr_t)d | (uintptr_t)s) & 3U) == 0) {
		uint32_t *dw = (uint32_t *)d;
		const uint32_t *sw = (const uint32_t *)s;
		while (n >= 4U) {
			*dw++ = *sw++;
			n -= 4U;
		}
		d = (uint8_t *)dw;
		s = (const uint8_t *)sw;
	}
	while (n--)
		*d++ = *s++;
	return dst;
}

void *
memmove(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	if (d < s) {
		while (n--)
			*d++ = *s++;
	} else if (d > s) {
		d += n;
		s += n;
		while (n--)
			*--d = *--s;
	}
	return dst;
}

void *
memset(void *dst, int c, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	uint8_t b = (uint8_t)c;
	if ((((uintptr_t)d) & 3U) == 0 && n >= 4U) {
		uint32_t w = (uint32_t)b * 0x01010101U;
		uint32_t *dw = (uint32_t *)d;
		while (n >= 4U) {
			*dw++ = w;
			n -= 4U;
		}
		d = (uint8_t *)dw;
	}
	while (n--)
		*d++ = b;
	return dst;
}

int
memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *pa = (const uint8_t *)a;
	const uint8_t *pb = (const uint8_t *)b;
	while (n--) {
		if (*pa != *pb)
			return (int)*pa - (int)*pb;
		pa++;
		pb++;
	}
	return 0;
}

/*
 * Arm the A5 24 MHz PMGR watchdog with proper asynchronous clock-domain sync
 * and 32-bit wraparound check (matching a5-boot-loader.S).
 */
static void
arm_watchdog(void)
{
	uint32_t midr, cur, delta = A5_WDT_SECS * A5_WDT_HZ;

	__asm volatile("mrc p15, 0, %0, c0, c0, 0" : "=r"(midr));
	if (((midr >> 4) & 0xfffU) != 0xc09U)
		return;

	A5_WDT_CTL = 0;
	__asm volatile("dsb sy" ::: "memory");
	for (int tries = 0; tries < 16; tries++) {
		A5_WDT_CLR = 0;
		__asm volatile("dsb sy" ::: "memory");
		for (volatile int sync = 0; sync < 64; sync++)
			;
		cur = A5_WDT_CLR;
		if (UINT32_MAX - cur >= delta) {
			A5_WDT_LOAD = cur + delta;
			A5_WDT_INT = 0;
			__asm volatile("dsb sy" ::: "memory");
			A5_WDT_CTL = 4;
			__asm volatile("dsb sy" ::: "memory");
			(void)A5_WDT_CTL;
			return;
		}
	}
}

static void
setup_identity_mmu(void)
{
	volatile uint32_t *tt = (volatile uint32_t *)L1_TTBR_ADDR;
	for (uint32_t i = 0; i < 4096; i++) {
		uint32_t pa = i << 20;
		/*
		 * DRAM (0x80000000..0x9f5fffff):
		 *   Normal, Inner WB-WA, Outer Non-Cacheable (bypasses PL310!):
		 *   TEX=0b100 (bit 14), C=0, B=1 -> 0x00004c06 (AP=3, S=0, XN=0)
		 *   Actually ARMv7 TEX[2]=1 encoding: TEX=0b100 (Outer NC),
		 *   C=0, B=1 -> Inner WB-WA!  (0b100<<12 | 0xc00 | 0x06 = 0x4c06)
		 * Non-DRAM / MMIO / framebuffer:
		 *   Device, XN=1: TEX=0, C=0, B=1, AP=3, XN=1 -> 0x00000c16
		 */
		if (pa >= 0x80000000U && pa < 0x9f600000U)
			tt[i] = pa | 0x00004c06U;
		else
			tt[i] = pa | 0x00000c16U;
	}
	__asm volatile("dsb sy" ::: "memory");
	a5_mmu_enable(L1_TTBR_ADDR);
}

/*
 * 2-pass mathematically collision-free scatter-gather:
 *   Pass 1 (read-only): scan ALL of 0x80000000..0x9effffff (zero holes!),
 *     recording page_pa[idx] = pa for every unique tagged page.
 *   Slot selection: pick the 8 MiB slot in 0x84000000..0x9e800000 with the
 *     fewest colliding source pages (by pigeonhole, <= ~20 pages).
 *   Evacuation: copy any colliding pages from that slot into the guaranteed-free
 *     1.5 MiB evacuation area (0x9f080000..0x9f1fffff), updating page_pa[idx].
 *   Gather: copy all npages * 4080 bytes sequentially into the chosen slot.
 */
static const uint8_t *
gather_sg_pages(void)
{
	uint32_t npages = a5_xz_hdr.sg_page_count;
	uint32_t sess = a5_xz_hdr.sg_session_id;
	uint32_t csize = a5_xz_hdr.compressed_size;
	uint32_t found = 0;

	if (npages == 0 || npages > SG_MAX_PAGES || csize == 0 ||
	    csize > GATHER_SLOT_SZ)
		return NULL;
	if (((csize + SG_CHUNK_BYTES - 1U) / SG_CHUNK_BYTES) != npages)
		return NULL;

	memset(page_seen, 0, sizeof(page_seen));

	/* Pass 1: read-only scan of all XNU DRAM */
	for (uint32_t pa = DRAM_START; pa < DRAM_SCAN_END; pa += 4096U) {
		const uint32_t *hdr = (const uint32_t *)(uintptr_t)pa;
		if (hdr[0] != SG_MAGIC0 || hdr[1] != SG_MAGIC1 ||
		    hdr[3] != sess)
			continue;
		uint32_t idx = hdr[2];
		if (idx >= npages || (page_seen[idx >> 3] & (1U << (idx & 7))))
			continue;
		page_seen[idx >> 3] |= (uint8_t)(1U << (idx & 7));
		page_pa[idx] = pa;
		found++;
		if (found == npages)
			break;
	}
	if (found != npages)
		return NULL;

	/* Pick least-populated 8 MiB gather slot in 0x84000000..0x9e800000 */
	uint32_t best_slot = GATHER_MIN_PA;
	uint32_t best_hits = UINT32_MAX;
	for (uint32_t slot = GATHER_MIN_PA;
	     slot + GATHER_SLOT_SZ <= DRAM_SCAN_END;
	     slot += GATHER_SLOT_SZ) {
		uint32_t hits = 0;
		for (uint32_t i = 0; i < npages; i++) {
			if (page_pa[i] >= slot &&
			    page_pa[i] < slot + GATHER_SLOT_SZ)
				hits++;
		}
		if (hits < best_hits) {
			best_hits = hits;
			best_slot = slot;
			if (hits == 0)
				break;
		}
	}
	if (best_hits > EVAC_MAX_PAGES)
		return NULL;

	/* Evacuate any colliding pages into 0x9f080000..0x9f1fffff */
	uint32_t evac_idx = 0;
	for (uint32_t i = 0; i < npages; i++) {
		if (page_pa[i] >= best_slot &&
		    page_pa[i] < best_slot + GATHER_SLOT_SZ) {
			uint32_t ep = EVAC_BASE + evac_idx * 4096U;
			memcpy((void *)(uintptr_t)ep,
			    (const void *)(uintptr_t)page_pa[i], 4096U);
			page_pa[i] = ep;
			evac_idx++;
		}
	}

	/* Gather sequentially into best_slot */
	uint8_t *dst = (uint8_t *)(uintptr_t)best_slot;
	for (uint32_t i = 0; i < npages; i++) {
		uint32_t off = i * SG_CHUNK_BYTES;
		uint32_t rem = csize - off;
		uint32_t len = (rem < SG_CHUNK_BYTES) ? rem : SG_CHUNK_BYTES;
		memcpy(dst + off,
		    (const uint8_t *)(uintptr_t)(page_pa[i] + 16U), len);
	}
	return dst;
}

void
a5_xz_main(void)
{
	struct xz_dec *dec;
	struct xz_buf b;
	const uint8_t *in_buf;
	enum xz_ret ret;

	arm_watchdog();
	setup_identity_mmu();

	if (a5_xz_hdr.sg_page_count > 0) {
		in_buf = gather_sg_pages();
		if (in_buf == NULL)
			for (;;)
				__asm volatile("wfe");
	} else {
		in_buf = _payload_start;
	}

	xz_crc32_init();
	dec = xz_dec_init(XZ_SINGLE, 0);
	if (dec == NULL)
		for (;;)
			__asm volatile("wfe");

	b.in = in_buf;
	b.in_pos = 0;
	b.in_size = a5_xz_hdr.compressed_size;
	b.out = (uint8_t *)(uintptr_t)a5_xz_hdr.dest_addr;
	b.out_pos = 0;
	b.out_size = a5_xz_hdr.uncompressed_size;

	ret = xz_dec_run(dec, &b);
	xz_dec_end(dec);

	if (ret != XZ_STREAM_END ||
	    b.in_pos != a5_xz_hdr.compressed_size ||
	    b.out_pos != a5_xz_hdr.uncompressed_size)
		for (;;)
			__asm volatile("wfe");

	a5_mmu_disable_and_jump(a5_xz_hdr.dest_addr);
}
