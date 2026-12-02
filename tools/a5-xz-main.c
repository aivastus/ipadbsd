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

#define LOGO_DEFS
#include "a5-boot-logo.inc"
#undef LOGO_DEFS

extern const uint32_t logo_palette[16];
extern const uint8_t logo_rle[];
extern const uint8_t logo_rle_end[];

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

/* Early cold DISP0/MIPI/Pinot + D1946 WLED bring-up constants (K93/K94). */
#define	A5_FB_PA		0x9f6fc000U
#define	A5_FB_BYTES		(1024U * 768U * 4U)

#define	A5_GPIO_BASE		0x3fa00000U
#define	A5_GPIO_LCD_RST		(143U * 4U)
#define	A5_GPIO_LCD_LDO		(145U * 4U)
#define	A5_GPIO_OUT_LOW		0x00000602U
#define	A5_GPIO_OUT_HIGH	0x00000603U

#define	A5_PMGR_BASE		0x3f100000U
#define	A5_PMGR_VCLK0		0x0060U
#define	A5_PMGR_VCLK0_1024X768	0xa000000fU
#define	A5_PMGR_GATE_TARGET	0x0000000fU
#define	A5_PMGR_GATE_ACTUAL	0x000000f0U
#define	A5_PMGR_GATE_AUTO	0x00000100U
#define	A5_PMGR_GATE_ON		0x0000000fU

#define	A5_DPHY_BASE		0x3f110000U
#define	A5_DPHY_CTRL_K93	0x88000202U

#define	A5_MIPI_BASE		0x39500000U
#define	DSIM_STATUS		0x0000U
#define	DSIM_SWRST		0x0004U
#define	DSIM_CLKCTRL		0x0008U
#define	DSIM_TIMEOUT		0x000cU
#define	DSIM_CONFIG		0x0010U
#define	DSIM_ESCMODE		0x0014U
#define	DSIM_MDRESOL		0x0018U
#define	DSIM_MVPORCH		0x001cU
#define	DSIM_MHPORCH		0x0020U
#define	DSIM_MSYNC		0x0024U
#define	DSIM_SDRESOL		0x0028U
#define	DSIM_INTMSK		0x0030U
#define	DSIM_PKTHDR		0x0034U
#define	DSIM_FIFOTHLD		0x0040U
#define	DSIM_FIFOCTRL		0x0044U
#define	DSIM_MEMACCHR		0x0048U
#define	DSIM_PLLCTRL		0x004cU
#define	DSIM_PLLTMR		0x0050U
#define	DSIM_MISC		0x007cU

#define	DSIM_STATUS_STOP_ALL	0x0000010fU
#define	DSIM_STATUS_ULPS_ALL	0x000002f0U
#define	DSIM_STATUS_HS_CLK_RDY	0x00000400U
#define	DSIM_STATUS_PLL_STABLE	0x00100000U
#define	DSIM_FIFO_SFR_EMPTY	0x00500000U
#define	DSIM_FIFO_INIT_ALL	0x0000001fU
#define	DSIM_CLKCTRL_HS_REQ	0x80000000U
#define	DSIM_MDRESOL_STANDBY	0x80000000U
#define	DSIM_ESC_CMD_LPDT	0x00000080U
#define	DSIM_ESC_ULPS_ENTER	0x0000000aU
#define	DSIM_ESC_ULPS_EXIT	0x00000005U
#define	DSIM_ESC_FORCE_STOP	0x00100000U
#define	DSIM_DCS_SHORT_WRITE	0x05U
#define	DSIM_DCS_SLPOUT		0x11U
#define	DSIM_DCS_DISPON		0x29U

#define	A5_ADBE_BASE		0x3a100000U
#define	A5_CLCD_BASE		0x3a104000U
#define	CLCD_L0_CTRL		0x0040U
#define	CLCD_L0_BASE		0x0044U
#define	CLCD_L0_STRIDE		0x0048U
#define	CLCD_L0_SIZE		0x0050U
#define	CLCD_L0_DISP_SIZE	0x0058U
#define	CLCD_L0_FMT		0x005cU
#define	CLCD_L0_WIN_SIZE	0x0070U
#define	CLCD_L0_SCALE_X		0x0088U
#define	CLCD_L0_SCALE_Y		0x008cU
#define	CLCD_POWER_GATED	0x000000f0U

#define	A5_DPL0_BASE		0x39200000U
#define	DPL_GAMMA_EN		0x002cU
#define	DPL_GAMMA_CTRL		0x0034U
#define	DPL_GAMMA_DATA		0x0038U
#define	DPL_ENABLE		0x0050U

#define	A5_LVDS_BASE		0x39300000U
#define	A5_LVDS_CTRL		0x0000U
#define	A5_LVDS_CFG		0x0004U

#define	A5_I2C0_BASE		0x33200000U
#define	A5_I2C_MTXFIFO		0x00U
#define	A5_I2C_RESET		0x10U
#define	A5_I2C_SMSTA		0x14U
#define	A5_I2C_IRQMASK		0x18U
#define	A5_I2C_CTL		0x1cU
#define	A5_I2C_FILTER		0x38U
#define	A5_PMU_ADDR		0x3cU
#define	D1946_WLED_BRIGHT_HI	0xd0U
#define	D1946_WLED_BRIGHT_LO	0xd1U
#define	D1946_WLED_EN		0xd2U
#define	D1946_WLED_CTRL		0xd3U
#define	D1946_WLED_DEFAULT	1536U	/* 0x600 (75% DAC) */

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

static inline uint32_t
mmio_r(uint32_t base, uint32_t off)
{
	return *(volatile uint32_t *)(uintptr_t)(base + off);
}

static inline void
mmio_w(uint32_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(uintptr_t)(base + off) = val;
}

static void
delay_us(uint32_t us)
{
	uint32_t start = A5_WDT_CLR;
	uint32_t ticks = us * (A5_WDT_HZ / 1000000U);
	uint32_t limit = (us < (UINT32_MAX / 500U)) ? (us * 500U) : UINT32_MAX;

	while ((uint32_t)(A5_WDT_CLR - start) < ticks && limit-- != 0)
		__asm volatile("nop");
}

static int
pmgr_ungate(uint32_t off)
{
	const uint32_t on_mask = A5_PMGR_GATE_ACTUAL | A5_PMGR_GATE_TARGET;
	const uint32_t on_want = (A5_PMGR_GATE_ON << 4) | A5_PMGR_GATE_ON;
	uint32_t val = mmio_r(A5_PMGR_BASE, off);

	if (val == 0xffffffffU)
		return -1;
	if ((val & (on_mask | A5_PMGR_GATE_AUTO)) == on_want)
		return 0;

	mmio_w(A5_PMGR_BASE, off,
	    (val & ~(A5_PMGR_GATE_TARGET | A5_PMGR_GATE_AUTO)) |
	    A5_PMGR_GATE_ON);
	__asm volatile("dsb sy" ::: "memory");

	for (int i = 0; i < 1000; i++) {
		val = mmio_r(A5_PMGR_BASE, off);
		if (val == 0xffffffffU)
			return -1;
		if ((val & on_mask) == on_want)
			return 0;
		delay_us(10);
	}
	return -1;
}

static int
dsim_poll(uint32_t off, uint32_t mask, uint32_t want)
{
	for (int i = 0; i < 5000; i++) {
		uint32_t val = mmio_r(A5_MIPI_BASE, off);
		if (val == 0xffffffffU)
			return -1;
		if ((val & mask) == want)
			return 0;
		delay_us(10);
	}
	return -1;
}

static int
dsim_dcs_write(uint8_t cmd)
{
	mmio_w(A5_MIPI_BASE, DSIM_PKTHDR,
	    DSIM_DCS_SHORT_WRITE | ((uint32_t)cmd << 8));
	__asm volatile("dsb sy" ::: "memory");
	delay_us(20);
	return dsim_poll(DSIM_FIFOCTRL,
	    DSIM_FIFO_SFR_EMPTY, DSIM_FIFO_SFR_EMPTY);
}

static int
pmu_write_reg(uint8_t reg, uint8_t value)
{
	uint32_t v;

	mmio_w(A5_I2C0_BASE, A5_I2C_CTL, 0x0000070fU);
	mmio_w(A5_I2C0_BASE, A5_I2C_SMSTA, 0x08a00040U);
	mmio_w(A5_I2C0_BASE, A5_I2C_IRQMASK, 0);
	mmio_w(A5_I2C0_BASE, A5_I2C_RESET, 0x80000000U);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(10);
	v = mmio_r(A5_I2C0_BASE, A5_I2C_FILTER);
	mmio_w(A5_I2C0_BASE, A5_I2C_FILTER, v | 0x00000200U);

	mmio_w(A5_I2C0_BASE, A5_I2C_MTXFIFO, 0x00000100U | (A5_PMU_ADDR << 1));
	mmio_w(A5_I2C0_BASE, A5_I2C_MTXFIFO, reg);
	mmio_w(A5_I2C0_BASE, A5_I2C_MTXFIFO, 0x00000200U | value);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(2000);
	return (mmio_r(A5_I2C0_BASE, A5_I2C_SMSTA) & 0x00800040U) ? -1 : 0;
}

static void
draw_boot_logo(void)
{
	const uint8_t *p = logo_rle;
	uint32_t rx = 0, ry = 0;

	while (p < logo_rle_end && ry < LOGO_RAW_H) {
		uint8_t b = *p++;
		uint32_t color = logo_palette[b & 0xfU];
		uint32_t run;

		if (b < 0x80U) {
			run = ((b >> 4) & 7U) + 1U;
		} else {
			if (p >= logo_rle_end)
				break;
			run = *p++;
		}
		while (run-- > 0 && ry < LOGO_RAW_H) {
			volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)
			    (A5_FB_PA + ((LOGO_RAW_Y0 + ry) * 1024U +
			    (LOGO_RAW_X0 + rx)) * 4U);
			*fb = color;
			if (++rx == LOGO_RAW_W) {
				rx = 0;
				ry++;
			}
		}
	}
}

/*
 * Bring up DISP0/MIPI-DSIM/Pinot + D1946 WLED early (before XZ decompression
 * and a5-boot-loader.S) so the NetBSD flag and every dmesg line from line 1
 * are visible on screen with zero stale pixels.  Falls back silently to
 * NetBSD's apple_clcd.c if any step times out.
 */
static void
bringup_display(void)
{
	static const uint32_t disp_gates[] = {
		0x1044U, 0x1054U, 0x105cU, 0x1060U, 0x1064U,
	};
	static const struct { uint32_t off, val; } adbe_regs[] = {
		{ 0x101cU, 0x00715112U }, { 0x102cU, 0x00000081U },
		{ 0x1030U, 0x04000300U }, { 0x1034U, 0x00000177U },
		{ 0x1038U, 0x00000100U }, { 0x1040U, 0x00000400U },
		{ 0x104cU, 0x04000110U }, { 0x1058U, 0x0000001fU },
		{ 0x2040U, 0xffff0202U }, { 0x2044U, 0xffff0000U },
		{ 0x2048U, 0xffff0000U }, { 0x2058U, 0x00000400U },
		{ 0x205cU, 0x018001f0U }, { 0x2060U, 0x00000100U },
		{ 0x2064U, 0xbff00000U }, { 0x2068U, 0x00001000U },
		{ 0x2078U, 0x00001000U }, { 0x2088U, 0x00001000U },
		{ 0x3020U, 0x000007c0U }, { 0x3024U, 0x00000600U },
		{ 0x3028U, 0x00000600U }, { 0x30a4U, 0xffffffffU },
		{ 0x505cU, 0x00000100U },
		{ 0x1018U, 0x00000301U }, { 0x105cU, 0x00400001U },
	};
	static const struct { uint32_t off, val; } dpl0_regs[] = {
		{ 0x0000U, 0x00000004U }, { 0x0004U, 0x00000003U },
		{ 0x0010U, 0x00030010U }, { 0x0014U, 0x80000001U },
		{ 0x0018U, 0x00020408U }, { 0x0030U, 0x00000001U },
		{ 0x0058U, 0x0090240bU }, { 0x005cU, 0x00848486U },
		{ 0x0060U, 0x03ff02ffU }, { 0x0068U, 0x00000000U },
		{ 0x0070U, 0x000a0889U }, { 0x0074U, 0x0000008dU },
		{ 0x0078U, 0x0000000aU }, { 0x007cU, 0x00008000U },
		{ 0x008cU, 0x0fff0fffU }, { 0x0090U, 0x0fff0000U },
		{ DPL_ENABLE, 0x00000001U },
	};
	uint32_t midr;

	__asm volatile("mrc p15, 0, %0, c0, c0, 0" : "=r"(midr));
	if (((midr >> 4) & 0xfffU) != 0xc09U)
		return;
	if ((mmio_r(A5_PMGR_BASE, 0x1054U) & A5_PMGR_GATE_ACTUAL) ==
	    (A5_PMGR_GATE_ON << 4))
		return;

	/* Fill framebuffer with LOGO_BG_COLOR and draw NetBSD flag before lighting panel. */
	{
		volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)A5_FB_PA;
		for (uint32_t i = 0; i < A5_FB_BYTES / 4U; i++)
			fb[i] = LOGO_BG_COLOR;
	}
	draw_boot_logo();
	__asm volatile("dsb sy" ::: "memory");

	/* 1. Power LCD LDO high while holding LCD_RST low. */
	mmio_w(A5_GPIO_BASE, A5_GPIO_LCD_RST, A5_GPIO_OUT_LOW);
	mmio_w(A5_GPIO_BASE, A5_GPIO_LCD_LDO, A5_GPIO_OUT_HIGH);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(15000);

	/* 2. Configure VCLK0 and ungate HPERF-RT + DISP0 domains. */
	mmio_w(A5_PMGR_BASE, A5_PMGR_VCLK0, A5_PMGR_VCLK0_1024X768);
	__asm volatile("dsb sy" ::: "memory");
	for (uint32_t i = 0; i < sizeof(disp_gates) / sizeof(disp_gates[0]); i++) {
		if (pmgr_ungate(disp_gates[i]) != 0)
			return;
	}
	delay_us(1000);

	/* 3. Power up MIPI D-PHY. */
	mmio_w(A5_DPHY_BASE, 0, A5_DPHY_CTRL_K93);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(2000);

	/* 4. Initialize Samsung MIPI-DSIM + D-PHY ULPS lane calibration. */
	mmio_w(A5_MIPI_BASE, DSIM_CLKCTRL, 0x1bf80004U);
	mmio_w(A5_MIPI_BASE, DSIM_PLLCTRL, 0x06000000U);
	mmio_w(A5_MIPI_BASE, DSIM_PLLTMR, 0xffffffffU);
	mmio_w(A5_MIPI_BASE, DSIM_MEMACCHR, 0x00004040U);
	mmio_w(A5_MIPI_BASE, DSIM_MISC, 0x00010017U);
	mmio_w(A5_MIPI_BASE, DSIM_SWRST, 1);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(1000);
	mmio_w(A5_MIPI_BASE, DSIM_SWRST, 0);
	__asm volatile("dsb sy" ::: "memory");
	if (dsim_poll(DSIM_STATUS, DSIM_STATUS_PLL_STABLE,
	    DSIM_STATUS_PLL_STABLE) != 0)
		return;

	mmio_w(A5_MIPI_BASE, DSIM_MDRESOL, 0x03000400U);
	mmio_w(A5_MIPI_BASE, DSIM_MVPORCH, 0xd00a000aU);
	mmio_w(A5_MIPI_BASE, DSIM_MHPORCH, 0x000f000eU);
	mmio_w(A5_MIPI_BASE, DSIM_MSYNC, 0x03000001U);
	mmio_w(A5_MIPI_BASE, DSIM_SDRESOL, 0x0000000aU);
	mmio_w(A5_MIPI_BASE, DSIM_TIMEOUT, 0x00ffffffU);
	mmio_w(A5_MIPI_BASE, DSIM_INTMSK, 0xb337ffffU);
	mmio_w(A5_MIPI_BASE, DSIM_CONFIG, 0x0780507fU);
	mmio_w(A5_MIPI_BASE, DSIM_FIFOCTRL, DSIM_FIFO_INIT_ALL);
	mmio_w(A5_MIPI_BASE, DSIM_FIFOTHLD, 0x000001ffU);
	__asm volatile("dsb sy" ::: "memory");

	mmio_w(A5_MIPI_BASE, DSIM_ESCMODE,
	    DSIM_ESC_FORCE_STOP | DSIM_ESC_CMD_LPDT);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(1000);
	mmio_w(A5_MIPI_BASE, DSIM_ESCMODE, DSIM_ESC_CMD_LPDT);
	__asm volatile("dsb sy" ::: "memory");
	if (dsim_poll(DSIM_STATUS, DSIM_STATUS_STOP_ALL,
	    DSIM_STATUS_STOP_ALL) != 0)
		return;

	mmio_w(A5_MIPI_BASE, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT | DSIM_ESC_ULPS_ENTER);
	__asm volatile("dsb sy" ::: "memory");
	if (dsim_poll(DSIM_STATUS, DSIM_STATUS_ULPS_ALL,
	    DSIM_STATUS_ULPS_ALL) != 0)
		return;

	mmio_w(A5_MIPI_BASE, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT | DSIM_ESC_ULPS_ENTER | DSIM_ESC_ULPS_EXIT);
	__asm volatile("dsb sy" ::: "memory");
	if (dsim_poll(DSIM_STATUS, DSIM_STATUS_ULPS_ALL, 0) != 0)
		return;

	mmio_w(A5_MIPI_BASE, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT | DSIM_ESC_ULPS_ENTER);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(1000);
	mmio_w(A5_MIPI_BASE, DSIM_ESCMODE, DSIM_ESC_CMD_LPDT);
	__asm volatile("dsb sy" ::: "memory");
	if (dsim_poll(DSIM_STATUS, DSIM_STATUS_STOP_ALL,
	    DSIM_STATUS_STOP_ALL) != 0)
		return;

	/* 5. Release LCD_RST high and wait 7 ms for Pinot TCON startup. */
	mmio_w(A5_GPIO_BASE, A5_GPIO_LCD_RST, A5_GPIO_OUT_HIGH);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(7000);

	/* 6. Pinot SLPOUT -> enable MIPI HS clock -> wait 120 ms. */
	if (dsim_dcs_write(DSIM_DCS_SLPOUT) != 0)
		return;
	delay_us(12);
	mmio_w(A5_MIPI_BASE, DSIM_CLKCTRL, 0x1bf80004U | DSIM_CLKCTRL_HS_REQ);
	__asm volatile("dsb sy" ::: "memory");
	if (dsim_poll(DSIM_STATUS, DSIM_STATUS_HS_CLK_RDY,
	    DSIM_STATUS_HS_CLK_RDY) != 0)
		return;
	delay_us(120000);

	/* 7. Program ADBE, CLCD layer 0, DPL0 (+ linear RGB gamma), and LVDS. */
	for (uint32_t i = 0; i < sizeof(adbe_regs) / sizeof(adbe_regs[0]); i++)
		mmio_w(A5_ADBE_BASE, adbe_regs[i].off, adbe_regs[i].val);
	mmio_w(A5_CLCD_BASE, CLCD_L0_BASE, A5_FB_PA);
	mmio_w(A5_CLCD_BASE, CLCD_L0_STRIDE, 0x00001000U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_SIZE, 0x04000300U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_DISP_SIZE, 0x04000300U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_FMT, 1U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_WIN_SIZE, 0x04000300U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_SCALE_X, 0x00100000U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_SCALE_Y, 0x00100000U);
	mmio_w(A5_CLCD_BASE, CLCD_L0_CTRL, 1U);
	mmio_w(A5_ADBE_BASE, 0x1018U, 0x00000301U);
	mmio_w(A5_ADBE_BASE, 0x105cU, 0x00400001U);
	__asm volatile("dsb sy" ::: "memory");

	for (uint32_t i = 0; i < sizeof(dpl0_regs) / sizeof(dpl0_regs[0]); i++)
		mmio_w(A5_DPL0_BASE, dpl0_regs[i].off, dpl0_regs[i].val);
	for (uint32_t ch = 4U; ch <= 6U; ch++) {
		mmio_w(A5_DPL0_BASE, DPL_GAMMA_CTRL, 0x00010000U | (ch << 12));
		for (uint32_t i = 0; i < 256U; i++) {
			uint32_t cur = (i << 2) | (i >> 6);
			uint32_t j = (i < 255U) ? (i + 1U) : 255U;
			uint32_t nxt = (j << 2) | (j >> 6);
			mmio_w(A5_DPL0_BASE, DPL_GAMMA_DATA,
			    0x80000000U | (cur << 10) | nxt);
		}
		mmio_w(A5_DPL0_BASE, DPL_GAMMA_CTRL, 0);
	}
	mmio_w(A5_DPL0_BASE, DPL_GAMMA_EN, 1U);
	__asm volatile("dsb sy" ::: "memory");

	mmio_w(A5_LVDS_BASE, A5_LVDS_CFG, 0x00000042U);
	mmio_w(A5_LVDS_BASE, A5_LVDS_CTRL, 1U);
	__asm volatile("dsb sy" ::: "memory");

	/* 8. Pinot DISPON -> enable MIPI-DSIM video -> D1946 WLED 1536/2047. */
	if (dsim_dcs_write(DSIM_DCS_DISPON) != 0) {
		mmio_w(A5_LVDS_BASE, A5_LVDS_CTRL, 0);
		mmio_w(A5_DPL0_BASE, DPL_ENABLE, 0);
		mmio_w(A5_CLCD_BASE, CLCD_L0_CTRL, 0);
		__asm volatile("dsb sy" ::: "memory");
		return;
	}
	mmio_w(A5_MIPI_BASE, DSIM_MDRESOL, 0x03000400U | DSIM_MDRESOL_STANDBY);
	__asm volatile("dsb sy" ::: "memory");
	delay_us(20000);

	if (pmu_write_reg(D1946_WLED_BRIGHT_HI,
	    (uint8_t)((D1946_WLED_DEFAULT >> 3) & 0xffU)) == 0 &&
	    pmu_write_reg(D1946_WLED_BRIGHT_LO,
	    (uint8_t)(D1946_WLED_DEFAULT & 0x07U)) == 0 &&
	    pmu_write_reg(D1946_WLED_CTRL, 0x14U) == 0)
		(void)pmu_write_reg(D1946_WLED_EN, 0x3fU);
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

	bringup_display();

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
