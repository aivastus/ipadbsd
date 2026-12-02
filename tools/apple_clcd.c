/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) CLCD / MIPI-DSIM / Pinot display and D1946 WLED driver.
 *
 * Register windows (under soc@30000000):
 *   reg 0: 0x3a104000  ADBE/CLCD layer 0 control (+0x40) and base (+0x44)
 *   reg 1: 0x39200000  DPL timing & scanline position counter (+0x54, >> 9)
 *
 * When booted via iBoot/iBEC, DISP0 is already scanning out the boot
 * framebuffer at 0x9f6fc000; we preserve it and report the live scan line.
 * When booted directly from iOS (e.g. kloader S2R wake without iBEC), DISP0
 * is power-gated (reads 0xf0); we bring up the panel GPIOs, PMGR VCLK0 and
 * DISP0 gates, DPHY + MIPI-DSIM (with FORCE_STOP_STATE and ULPS entry/exit),
 * Pinot DCS SLPOUT -> HS clock -> DISPON, ADBE/CLCD/DPL/LVDS, and D1946 WLED.
 * If CLCD reads 0 or all ones (e.g. QEMU), do not touch it.
 *
 * Exposes Dialog D1946 WLED backlight control via machdep.backlight.level
 * (11-bit current DAC, 0..2047; 0 disables all 6 WLED strings).
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include <dev/fdt/fdtvar.h>
#include <dev/ofw/openfirm.h>

#include <arm/fdt/arm_simplefb.h>
#include <arm/apple/apple_a5_pmu.h>

/* CLCD layer 0 (0x3a104000) and DPL0 (0x39200000) registers. */
#define	CLCD_L0_CTRL		0x0040U
#define	CLCD_L0_BASE		0x0044U
#define	CLCD_L0_STRIDE		0x0048U
#define	CLCD_L0_SIZE		0x0050U
#define	CLCD_L0_DISP_SIZE	0x0058U
#define	CLCD_L0_FMT		0x005cU
#define	CLCD_L0_WIN_SIZE	0x0070U
#define	CLCD_L0_SCALE_X		0x0088U
#define	CLCD_L0_SCALE_Y		0x008cU
#define	CLCD_MIN_SIZE		0x0090U

#define	CLCD_L0_CTRL_EN		0x00000001U
#define	CLCD_L0_WIDTH_K93	1024U
#define	CLCD_L0_HEIGHT_K93	768U
#define	CLCD_L0_STRIDE_1024	0x00001000U
#define	CLCD_L0_FB_BYTES_K93	(CLCD_L0_STRIDE_1024 * CLCD_L0_HEIGHT_K93)
#define	CLCD_L0_SIZE_1024X768	0x04000300U
#define	CLCD_L0_SCALE_UNITY	0x00100000U
#define	CLCD_POWER_GATED	0x000000f0U

#define	DPL_GAMMA_EN		0x002cU
#define	DPL_GAMMA_CTRL		0x0034U
#define	DPL_GAMMA_DATA		0x0038U
#define	DPL_ENABLE		0x0050U
#define	DPL_SCAN_POS		0x0054U
#define	DPL_MIN_SIZE		0x0094U

#define	DPL_GAMMA_CTRL_LOAD	0x00010000U
#define	DPL_GAMMA_CH_SHIFT	12
#define	DPL_GAMMA_CH_RED	4U
#define	DPL_GAMMA_CH_GREEN	5U
#define	DPL_GAMMA_CH_BLUE	6U
#define	DPL_GAMMA_ENTRIES	256U
#define	DPL_GAMMA_MAX_10BIT	1023U
#define	DPL_GAMMA_DATA_STROBE	0x80000000U

/* Aux display MMIO windows (Apple A5 / S5L8940X arm-io map). */
#define	A5_PMGR_BASE		0x3f100000U
#define	A5_PMGR_SIZE		0x00002000U
#define	A5_PMGR_VCLK0		0x0060U
#define	A5_PMGR_VCLK0_1024X768	0xa000000fU

#define	A5_PMGR_PS_HPERF_RT	0x1044U
#define	A5_PMGR_PS_DISP0	0x1054U
#define	A5_PMGR_PS_DISP0_SUB0	0x105cU
#define	A5_PMGR_PS_DISP0_SUB1	0x1060U
#define	A5_PMGR_PS_DISP0_SUB2	0x1064U

#define	A5_PMGR_GATE_TARGET	0x0000000fU
#define	A5_PMGR_GATE_ACTUAL	0x000000f0U
#define	A5_PMGR_GATE_AUTO	0x00000100U
#define	A5_PMGR_GATE_ON		0x0000000fU
#define	A5_PMGR_GATE_POLLS	1000

#define	A5_ADBE_BASE		0x3a100000U
#define	A5_ADBE_SIZE		0x00007000U
#define	A5_LVDS_BASE		0x39300000U
#define	A5_LVDS_SIZE		0x00001000U
#define	A5_LVDS_CTRL		0x0000U
#define	A5_LVDS_CFG		0x0004U
#define	A5_LVDS_CTRL_EN		0x00000001U
#define	A5_LVDS_CFG_K93		0x00000042U

#define	A5_DPHY_BASE		0x3f110000U
#define	A5_DPHY_SIZE		0x00001000U
#define	A5_DPHY_CTRL		0x0000U
#define	A5_DPHY_CTRL_K93	0x88000202U

/* Samsung MIPI-DSIM (0x39500000) registers for K93/K94 1024x768 4-lane video. */
#define	A5_MIPI_BASE		0x39500000U
#define	A5_MIPI_SIZE		0x00001000U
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
#define	DSIM_POLL_LIMIT		5000

/* K93/K94 panel GPIOs: 0x1107 (pin 143, reset) and 0x1201 (pin 145, LDO). */
#define	A5_GPIO_BASE		0x3fa00000U
#define	A5_GPIO_SIZE		0x00001000U
#define	A5_GPIO_LCD_RST		(143U * 4U)
#define	A5_GPIO_LCD_LDO		(145U * 4U)
#define	A5_GPIO_OUT_LOW		0x00000602U
#define	A5_GPIO_OUT_HIGH	0x00000603U

/* Dialog D1946 PMU WLED backlight registers (11-bit DAC: d0[10:3], d1[2:0]). */
#define	D1946_WLED_BRIGHT_HI	0xd0U
#define	D1946_WLED_BRIGHT_LO	0xd1U
#define	D1946_WLED_EN		0xd2U
#define	D1946_WLED_CTRL		0xd3U
#define	D1946_WLED_ALL_STRINGS	0x3fU
#define	D1946_WLED_CTRL_ON	0x14U
#define	D1946_WLED_DEFAULT_LEVEL	1536	/* 0x600 (75% DAC) */
#define	D1946_WLED_MAX_LEVEL	2047

struct apple_reg_val {
	bus_size_t	off;
	uint32_t	val;
};

static const bus_size_t a5_disp_gates[] = {
	A5_PMGR_PS_HPERF_RT,
	A5_PMGR_PS_DISP0,
	A5_PMGR_PS_DISP0_SUB0,
	A5_PMGR_PS_DISP0_SUB1,
	A5_PMGR_PS_DISP0_SUB2,
};

/* Golden K93/K94 ADBE (0x3a100000) mixer/FIFO registers from iBEC boot. */
static const struct apple_reg_val a5_adbe_regs[] = {
	{ 0x101c, 0x00715112 }, { 0x102c, 0x00000081 },
	{ 0x1030, 0x04000300 }, { 0x1034, 0x00000177 },
	{ 0x1038, 0x00000100 }, { 0x1040, 0x00000400 },
	{ 0x104c, 0x04000110 }, { 0x1058, 0x0000001f },
	{ 0x2040, 0xffff0202 }, { 0x2044, 0xffff0000 },
	{ 0x2048, 0xffff0000 }, { 0x2058, 0x00000400 },
	{ 0x205c, 0x018001f0 }, { 0x2060, 0x00000100 },
	{ 0x2064, 0xbff00000 }, { 0x2068, 0x00001000 },
	{ 0x2078, 0x00001000 }, { 0x2088, 0x00001000 },
	{ 0x3020, 0x000007c0 }, { 0x3024, 0x00000600 },
	{ 0x3028, 0x00000600 }, { 0x30a4, 0xffffffff },
	{ 0x505c, 0x00000100 },
	{ 0x1018, 0x00000301 }, { 0x105c, 0x00400001 },
};

/* Golden K93/K94 DPL0 (0x39200000) timing registers; gamma LUT loaded below. */
static const struct apple_reg_val a5_dpl0_regs[] = {
	{ 0x0000, 0x00000004 }, { 0x0004, 0x00000003 },
	{ 0x0010, 0x00030010 }, { 0x0014, 0x80000001 },
	{ 0x0018, 0x00020408 }, { 0x0030, 0x00000001 },
	{ 0x0058, 0x0090240b }, { 0x005c, 0x00848486 },
	{ 0x0060, 0x03ff02ff }, { 0x0068, 0x00000000 },
	{ 0x0070, 0x000a0889 }, { 0x0074, 0x0000008d },
	{ 0x0078, 0x0000000a }, { 0x007c, 0x00008000 },
	{ 0x008c, 0x0fff0fff }, { 0x0090, 0x0fff0000 },
	{ DPL_ENABLE, 0x00000001 },
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-clcd" },
	DEVICE_COMPAT_EOL
};

static const struct device_compatible_entry k93_k94_board_compat[] = {
	{ .compat = "apple,k93ap" },
	{ .compat = "apple,k94ap" },
	DEVICE_COMPAT_EOL
};

static const struct device_compatible_entry simplefb_compat[] = {
	{ .compat = "simple-framebuffer" },
	DEVICE_COMPAT_EOL
};

struct apple_clcd_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_size_t		sc_size;
	bus_space_handle_t	sc_pos_bsh;
	bus_size_t		sc_pos_size;
	bool			sc_have_pos;
};

static int
apple_clcd_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static int
apple_clcd_backlight_read(int *levelp)
{
	uint8_t regs[3];
	int err;

	err = apple_a5_pmu_read_reg(D1946_WLED_BRIGHT_HI, regs, sizeof(regs));
	if (err != 0)
		return err;

	if ((regs[2] & D1946_WLED_ALL_STRINGS) == 0) {
		*levelp = 0;
		return 0;
	}

	*levelp = ((int)regs[0] << 3) | (regs[1] & 0x07);
	return 0;
}

static int
apple_clcd_backlight_write(int level)
{
	int err;

	if (level < 0 || level > D1946_WLED_MAX_LEVEL)
		return EINVAL;

	if (level == 0)
		return apple_a5_pmu_write_reg(D1946_WLED_EN, 0);

	err = apple_a5_pmu_write_reg(D1946_WLED_BRIGHT_HI,
	    (uint8_t)((level >> 3) & 0xff));
	if (err != 0)
		return err;
	err = apple_a5_pmu_write_reg(D1946_WLED_BRIGHT_LO,
	    (uint8_t)(level & 0x07));
	if (err != 0)
		return err;
	err = apple_a5_pmu_write_reg(D1946_WLED_CTRL, D1946_WLED_CTRL_ON);
	if (err != 0)
		return err;
	return apple_a5_pmu_write_reg(D1946_WLED_EN, D1946_WLED_ALL_STRINGS);
}

static int
apple_clcd_backlight_sysctl(SYSCTLFN_ARGS)
{
	struct sysctlnode node = *rnode;
	int val = 0;
	int err;

	err = apple_clcd_backlight_read(&val);
	if (err != 0)
		return err;

	node.sysctl_data = &val;
	err = sysctl_lookup(SYSCTLFN_CALL(&node));
	if (err != 0 || newp == NULL)
		return err;

	return apple_clcd_backlight_write(val);
}

static int
apple_clcd_ungate(bus_space_tag_t bst, bus_space_handle_t pmgr_bsh,
    bus_size_t off)
{
	const uint32_t on_actual = A5_PMGR_GATE_ON << 4;
	const uint32_t on_mask = A5_PMGR_GATE_ACTUAL | A5_PMGR_GATE_TARGET;
	const uint32_t on_want = on_actual | A5_PMGR_GATE_ON;
	uint32_t val;
	int i;

	val = bus_space_read_4(bst, pmgr_bsh, off);
	if (val == 0xffffffffU)
		return ENXIO;
	if ((val & (on_mask | A5_PMGR_GATE_AUTO)) == on_want)
		return 0;

	bus_space_write_4(bst, pmgr_bsh, off,
	    (val & ~(A5_PMGR_GATE_TARGET | A5_PMGR_GATE_AUTO)) |
	    A5_PMGR_GATE_ON);
	__asm volatile ("dsb" ::: "memory");

	for (i = 0; i < A5_PMGR_GATE_POLLS; i++) {
		val = bus_space_read_4(bst, pmgr_bsh, off);
		if (val == 0xffffffffU)
			return ENXIO;
		if ((val & on_mask) == on_want)
			return 0;
		delay(10);
	}
	return ETIMEDOUT;
}

static void
apple_clcd_write_table(bus_space_tag_t bst, bus_space_handle_t bsh,
    const struct apple_reg_val *tbl, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		bus_space_write_4(bst, bsh, tbl[i].off, tbl[i].val);
	__asm volatile ("dsb" ::: "memory");
}

static int
apple_dsim_poll(bus_space_tag_t bst, bus_space_handle_t bsh,
    bus_size_t off, uint32_t mask, uint32_t want)
{
	uint32_t val;
	int i;

	for (i = 0; i < DSIM_POLL_LIMIT; i++) {
		val = bus_space_read_4(bst, bsh, off);
		if (val == 0xffffffffU)
			return ENXIO;
		if ((val & mask) == want)
			return 0;
		delay(10);
	}
	return ETIMEDOUT;
}

static int
apple_dsim_dcs_write(bus_space_tag_t bst, bus_space_handle_t bsh, uint8_t cmd)
{
	bus_space_write_4(bst, bsh, DSIM_PKTHDR,
	    DSIM_DCS_SHORT_WRITE | ((uint32_t)cmd << 8));
	__asm volatile ("dsb" ::: "memory");
	delay(20);
	return apple_dsim_poll(bst, bsh, DSIM_FIFOCTRL,
	    DSIM_FIFO_SFR_EMPTY, DSIM_FIFO_SFR_EMPTY);
}

static void
apple_dpl_load_linear_gamma(bus_space_tag_t bst, bus_space_handle_t dpl_bsh)
{
	uint32_t ch, i, cur, nxt;

	for (ch = DPL_GAMMA_CH_RED; ch <= DPL_GAMMA_CH_BLUE; ch++) {
		bus_space_write_4(bst, dpl_bsh, DPL_GAMMA_CTRL,
		    DPL_GAMMA_CTRL_LOAD | (ch << DPL_GAMMA_CH_SHIFT));
		for (i = 0; i < DPL_GAMMA_ENTRIES; i++) {
			cur = (i * DPL_GAMMA_MAX_10BIT) /
			    (DPL_GAMMA_ENTRIES - 1U);
			nxt = ((i + 1U < DPL_GAMMA_ENTRIES ? i + 1U :
			    DPL_GAMMA_ENTRIES - 1U) * DPL_GAMMA_MAX_10BIT) /
			    (DPL_GAMMA_ENTRIES - 1U);
			bus_space_write_4(bst, dpl_bsh, DPL_GAMMA_DATA,
			    DPL_GAMMA_DATA_STROBE | (cur << 10) | nxt);
		}
		bus_space_write_4(bst, dpl_bsh, DPL_GAMMA_CTRL, 0);
	}
	bus_space_write_4(bst, dpl_bsh, DPL_GAMMA_EN, 1);
	__asm volatile ("dsb" ::: "memory");
}

static bool
apple_clcd_validate_k93_fb(uint64_t fb)
{
	const char *fmt;
	bus_addr_t addr;
	bus_size_t size;
	uint32_t width, height, stride;
	int chosen, child;

	chosen = OF_finddevice("/chosen");
	if (chosen == -1)
		return false;

	for (child = OF_child(chosen); child != 0; child = OF_peer(child)) {
		if (!of_compatible_match(child, simplefb_compat))
			continue;
		if (fdtbus_get_reg(child, 0, &addr, &size) != 0)
			continue;
		if ((uint64_t)addr != fb)
			continue;
		if (size < CLCD_L0_FB_BYTES_K93)
			return false;
		if (of_getprop_uint32(child, "width", &width) != 0 ||
		    of_getprop_uint32(child, "height", &height) != 0 ||
		    of_getprop_uint32(child, "stride", &stride) != 0)
			return false;
		if (width != CLCD_L0_WIDTH_K93 ||
		    height != CLCD_L0_HEIGHT_K93 ||
		    stride != CLCD_L0_STRIDE_1024)
			return false;
		fmt = fdtbus_get_string(child, "format");
		if (fmt == NULL ||
		    (strcmp(fmt, "x8r8g8b8") != 0 &&
		    strcmp(fmt, "a8r8g8b8") != 0))
			return false;
		return true;
	}
	return false;
}

static int
apple_clcd_bringup(struct apple_clcd_softc *sc, uint64_t fb)
{
	bus_space_handle_t gpio_bsh, pmgr_bsh, dphy_bsh, dsim_bsh;
	bus_space_handle_t adbe_bsh, lvds_bsh;
	bool have_gpio = false, have_pmgr = false, have_dphy = false;
	bool have_dsim = false, have_adbe = false, have_lvds = false;
	bool ldo_enabled = false, dsim_started = false, scanout_enabled = false;
	uint32_t cur, ctrl;
	size_t i;
	int err;

	if (fb > UINT32_MAX || !apple_clcd_validate_k93_fb(fb)) {
		aprint_error_dev(sc->sc_dev,
		    "simple-framebuffer incompatible with K93/K94 1024x768\n");
		return EINVAL;
	}
	if (sc->sc_size < CLCD_MIN_SIZE ||
	    !sc->sc_have_pos || sc->sc_pos_size < DPL_MIN_SIZE) {
		aprint_error_dev(sc->sc_dev,
		    "register windows too small for cold bring-up\n");
		return EINVAL;
	}

	/* Acquire all required MMIO windows before touching hardware. */
	if (bus_space_map(sc->sc_bst, A5_GPIO_BASE, A5_GPIO_SIZE, 0,
	    &gpio_bsh) != 0) {
		err = ENOMEM;
		goto fail;
	}
	have_gpio = true;
	if (bus_space_map(sc->sc_bst, A5_PMGR_BASE, A5_PMGR_SIZE, 0,
	    &pmgr_bsh) != 0) {
		err = ENOMEM;
		goto fail;
	}
	have_pmgr = true;
	if (bus_space_map(sc->sc_bst, A5_DPHY_BASE, A5_DPHY_SIZE, 0,
	    &dphy_bsh) != 0) {
		err = ENOMEM;
		goto fail;
	}
	have_dphy = true;
	if (bus_space_map(sc->sc_bst, A5_MIPI_BASE, A5_MIPI_SIZE, 0,
	    &dsim_bsh) != 0) {
		err = ENOMEM;
		goto fail;
	}
	have_dsim = true;
	if (bus_space_map(sc->sc_bst, A5_ADBE_BASE, A5_ADBE_SIZE, 0,
	    &adbe_bsh) != 0) {
		err = ENOMEM;
		goto fail;
	}
	have_adbe = true;
	if (bus_space_map(sc->sc_bst, A5_LVDS_BASE, A5_LVDS_SIZE, 0,
	    &lvds_bsh) != 0) {
		err = ENOMEM;
		goto fail;
	}
	have_lvds = true;

	/* 1. Power LCD LDO high while holding LCD_RST low. */
	bus_space_write_4(sc->sc_bst, gpio_bsh, A5_GPIO_LCD_RST,
	    A5_GPIO_OUT_LOW);
	bus_space_write_4(sc->sc_bst, gpio_bsh, A5_GPIO_LCD_LDO,
	    A5_GPIO_OUT_HIGH);
	__asm volatile ("dsb" ::: "memory");
	ldo_enabled = true;
	delay(15000);

	/* 2. Configure VCLK0 divider and ungate HPERF-RT + DISP0 domains. */
	bus_space_write_4(sc->sc_bst, pmgr_bsh, A5_PMGR_VCLK0,
	    A5_PMGR_VCLK0_1024X768);
	__asm volatile ("dsb" ::: "memory");
	for (i = 0; i < __arraycount(a5_disp_gates); i++) {
		err = apple_clcd_ungate(sc->sc_bst, pmgr_bsh, a5_disp_gates[i]);
		if (err != 0) {
			aprint_error_dev(sc->sc_dev,
			    "PMGR gate %#lx enable failed (%d)\n",
			    (unsigned long)a5_disp_gates[i], err);
			goto fail;
		}
	}
	delay(1000);

	/* 3. Power up MIPI D-PHY (0x3f110000). */
	bus_space_write_4(sc->sc_bst, dphy_bsh, A5_DPHY_CTRL, A5_DPHY_CTRL_K93);
	__asm volatile ("dsb" ::: "memory");
	delay(2000);

	/* 4. Initialize Samsung MIPI-DSIM + D-PHY ULPS calibration sequence. */
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_CLKCTRL, 0x1bf80004U);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_PLLCTRL, 0x06000000U);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_PLLTMR, 0xffffffffU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MEMACCHR, 0x00004040U);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MISC, 0x00010017U);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_SWRST, 1);
	__asm volatile ("dsb" ::: "memory");
	delay(1000);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_SWRST, 0);
	dsim_started = true;
	__asm volatile ("dsb" ::: "memory");
	err = apple_dsim_poll(sc->sc_bst, dsim_bsh, DSIM_STATUS,
	    DSIM_STATUS_PLL_STABLE, DSIM_STATUS_PLL_STABLE);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "DSIM PLL lock failed (%d)\n", err);
		goto fail;
	}

	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MDRESOL, 0x03000400U);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MVPORCH, 0xd00a000aU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MHPORCH, 0x000f000eU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MSYNC, 0x03000001U);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_SDRESOL, 0x0000000aU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_TIMEOUT, 0x00ffffffU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_INTMSK, 0xb337ffffU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_CONFIG, 0x0780507fU);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_FIFOCTRL,
	    DSIM_FIFO_INIT_ALL);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_FIFOTHLD, 0x000001ffU);
	__asm volatile ("dsb" ::: "memory");

	/* Force stop state, then ULPS entry/exit to calibrate D-PHY lanes. */
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_ESCMODE,
	    DSIM_ESC_FORCE_STOP | DSIM_ESC_CMD_LPDT);
	__asm volatile ("dsb" ::: "memory");
	delay(1000);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT);
	__asm volatile ("dsb" ::: "memory");
	err = apple_dsim_poll(sc->sc_bst, dsim_bsh, DSIM_STATUS,
	    DSIM_STATUS_STOP_ALL, DSIM_STATUS_STOP_ALL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "DSIM stop state failed (%d)\n",
		    err);
		goto fail;
	}

	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT | DSIM_ESC_ULPS_ENTER);
	__asm volatile ("dsb" ::: "memory");
	err = apple_dsim_poll(sc->sc_bst, dsim_bsh, DSIM_STATUS,
	    DSIM_STATUS_ULPS_ALL, DSIM_STATUS_ULPS_ALL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "DSIM ULPS entry failed (%d)\n",
		    err);
		goto fail;
	}

	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT | DSIM_ESC_ULPS_ENTER | DSIM_ESC_ULPS_EXIT);
	__asm volatile ("dsb" ::: "memory");
	err = apple_dsim_poll(sc->sc_bst, dsim_bsh, DSIM_STATUS,
	    DSIM_STATUS_ULPS_ALL, 0);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "DSIM ULPS exit failed (%d)\n",
		    err);
		goto fail;
	}

	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT | DSIM_ESC_ULPS_ENTER);
	__asm volatile ("dsb" ::: "memory");
	delay(1000);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_ESCMODE,
	    DSIM_ESC_CMD_LPDT);
	__asm volatile ("dsb" ::: "memory");
	err = apple_dsim_poll(sc->sc_bst, dsim_bsh, DSIM_STATUS,
	    DSIM_STATUS_STOP_ALL, DSIM_STATUS_STOP_ALL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev,
		    "DSIM post-ULPS stop failed (%d)\n", err);
		goto fail;
	}

	/* 5. Release LCD_RST high and wait 7 ms for Pinot TCON startup. */
	bus_space_write_4(sc->sc_bst, gpio_bsh, A5_GPIO_LCD_RST,
	    A5_GPIO_OUT_HIGH);
	__asm volatile ("dsb" ::: "memory");
	delay(7000);

	/* 6. Pinot SLPOUT -> enable MIPI HS clock -> wait 120 ms. */
	err = apple_dsim_dcs_write(sc->sc_bst, dsim_bsh, DSIM_DCS_SLPOUT);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "Pinot SLPOUT failed (%d)\n", err);
		goto fail;
	}
	delay(12);
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_CLKCTRL,
	    0x1bf80004U | DSIM_CLKCTRL_HS_REQ);
	__asm volatile ("dsb" ::: "memory");
	err = apple_dsim_poll(sc->sc_bst, dsim_bsh, DSIM_STATUS,
	    DSIM_STATUS_HS_CLK_RDY, DSIM_STATUS_HS_CLK_RDY);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "DSIM HS clock failed (%d)\n",
		    err);
		goto fail;
	}
	delay(120000);

	/* 7. Program ADBE, CLCD layer 0, DPL0 (+ linear RGB gamma), and LVDS. */
	apple_clcd_write_table(sc->sc_bst, adbe_bsh, a5_adbe_regs,
	    __arraycount(a5_adbe_regs));
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE, (uint32_t)fb);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_STRIDE,
	    CLCD_L0_STRIDE_1024);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_SIZE,
	    CLCD_L0_SIZE_1024X768);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_DISP_SIZE,
	    CLCD_L0_SIZE_1024X768);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_FMT, 1);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_WIN_SIZE,
	    CLCD_L0_SIZE_1024X768);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_SCALE_X,
	    CLCD_L0_SCALE_UNITY);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_SCALE_Y,
	    CLCD_L0_SCALE_UNITY);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_CTRL,
	    CLCD_L0_CTRL_EN);
	bus_space_write_4(sc->sc_bst, adbe_bsh, 0x1018, 0x00000301);
	bus_space_write_4(sc->sc_bst, adbe_bsh, 0x105c, 0x00400001);
	__asm volatile ("dsb" ::: "memory");
	scanout_enabled = true;

	cur = bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE);
	ctrl = bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_CTRL);
	if (cur != (uint32_t)fb || (ctrl & CLCD_L0_CTRL_EN) == 0) {
		aprint_error_dev(sc->sc_dev,
		    "CLCD layer 0 readback %#x (ctrl %#x)\n", cur, ctrl);
		err = EIO;
		goto fail;
	}

	apple_clcd_write_table(sc->sc_bst, sc->sc_pos_bsh,
	    a5_dpl0_regs, __arraycount(a5_dpl0_regs));
	apple_dpl_load_linear_gamma(sc->sc_bst, sc->sc_pos_bsh);

	bus_space_write_4(sc->sc_bst, lvds_bsh, A5_LVDS_CFG, A5_LVDS_CFG_K93);
	bus_space_write_4(sc->sc_bst, lvds_bsh, A5_LVDS_CTRL, A5_LVDS_CTRL_EN);
	__asm volatile ("dsb" ::: "memory");

	/* 8. Pinot DISPON -> enable MIPI-DSIM video standby. */
	err = apple_dsim_dcs_write(sc->sc_bst, dsim_bsh, DSIM_DCS_DISPON);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev, "Pinot DISPON failed (%d)\n", err);
		goto fail;
	}
	bus_space_write_4(sc->sc_bst, dsim_bsh, DSIM_MDRESOL,
	    0x03000400U | DSIM_MDRESOL_STANDBY);
	__asm volatile ("dsb" ::: "memory");
	delay(20000);

	err = 0;

fail:
	if (err != 0) {
		if (scanout_enabled) {
			bus_space_write_4(sc->sc_bst, lvds_bsh,
			    A5_LVDS_CTRL, 0);
			bus_space_write_4(sc->sc_bst, sc->sc_pos_bsh,
			    DPL_ENABLE, 0);
			bus_space_write_4(sc->sc_bst, sc->sc_bsh,
			    CLCD_L0_CTRL, 0);
			__asm volatile ("dsb" ::: "memory");
		}
		if (dsim_started) {
			bus_space_write_4(sc->sc_bst, dsim_bsh,
			    DSIM_MDRESOL, 0x03000400U);
			bus_space_write_4(sc->sc_bst, dsim_bsh,
			    DSIM_CLKCTRL, 0x1bf80004U);
			bus_space_write_4(sc->sc_bst, dsim_bsh,
			    DSIM_SWRST, 1);
			__asm volatile ("dsb" ::: "memory");
		}
		if (ldo_enabled && have_gpio) {
			bus_space_write_4(sc->sc_bst, gpio_bsh,
			    A5_GPIO_LCD_RST, A5_GPIO_OUT_LOW);
			bus_space_write_4(sc->sc_bst, gpio_bsh,
			    A5_GPIO_LCD_LDO, A5_GPIO_OUT_LOW);
			__asm volatile ("dsb" ::: "memory");
		}
	}
	if (have_lvds)
		bus_space_unmap(sc->sc_bst, lvds_bsh, A5_LVDS_SIZE);
	if (have_adbe)
		bus_space_unmap(sc->sc_bst, adbe_bsh, A5_ADBE_SIZE);
	if (have_dsim)
		bus_space_unmap(sc->sc_bst, dsim_bsh, A5_MIPI_SIZE);
	if (have_dphy)
		bus_space_unmap(sc->sc_bst, dphy_bsh, A5_DPHY_SIZE);
	if (have_pmgr)
		bus_space_unmap(sc->sc_bst, pmgr_bsh, A5_PMGR_SIZE);
	if (have_gpio)
		bus_space_unmap(sc->sc_bst, gpio_bsh, A5_GPIO_SIZE);
	return err;
}

static void
apple_clcd_attach(device_t parent, device_t self, void *aux)
{
	struct apple_clcd_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const struct sysctlnode *node;
	bus_addr_t addr, pos_addr;
	bus_size_t size, pos_size;
	uint64_t fb;
	uint32_t cur, ctrl, line;
	bool display_active = true;
	int bl_level, err, root;

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;

	if (fdtbus_get_reg(faa->faa_phandle, 0, &addr, &size) != 0 ||
	    size < CLCD_L0_BASE + sizeof(uint32_t)) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_size = size;

	fb = arm_simplefb_physaddr();
	if (fb == 0) {
		aprint_error(": no simple-framebuffer\n");
		bus_space_unmap(sc->sc_bst, sc->sc_bsh, size);
		return;
	}

	cur = bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE);
	ctrl = bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_CTRL);
	if (cur == 0xffffffffU || (cur == 0 && ctrl == 0)) {
		aprint_normal(": no CLCD at %#lx (%#x, ctrl %#x)\n",
		    (unsigned long)addr, cur, ctrl);
		bus_space_unmap(sc->sc_bst, sc->sc_bsh, size);
		return;
	}

	if (fdtbus_get_reg(faa->faa_phandle, 1, &pos_addr, &pos_size) == 0 &&
	    pos_size >= DPL_SCAN_POS + sizeof(uint32_t) &&
	    bus_space_map(sc->sc_bst, pos_addr, pos_size, 0,
	    &sc->sc_pos_bsh) == 0) {
		sc->sc_pos_size = pos_size;
		sc->sc_have_pos = true;
	}

	if (cur == CLCD_POWER_GATED && ctrl == CLCD_POWER_GATED) {
		root = OF_finddevice("/");
		if (root == -1 ||
		    !of_compatible_match(root, k93_k94_board_compat)) {
			aprint_normal(": power-gated (unsupported board)\n");
			display_active = false;
		} else {
			aprint_normal(
			    ": power-gated; bringing up DISP0/MIPI/Pinot\n");
			err = apple_clcd_bringup(sc, fb);
			if (err != 0) {
				aprint_error_dev(self,
				    "cold bring-up failed (%d); staying headless\n",
				    err);
				display_active = false;
			} else {
				cur = bus_space_read_4(sc->sc_bst, sc->sc_bsh,
				    CLCD_L0_BASE);
				ctrl = bus_space_read_4(sc->sc_bst, sc->sc_bsh,
				    CLCD_L0_CTRL);
				aprint_normal_dev(self,
				    "layer 0 base %#x (ctrl %#x)\n",
				    cur, ctrl);
			}
		}
	} else if (cur != (uint32_t)fb) {
		aprint_normal(": layer 0 base %#x -> %#lx (ctrl %#x)\n",
		    cur, (unsigned long)fb, ctrl);
		bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE,
		    (uint32_t)fb);
		bus_space_barrier(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE, 4,
		    BUS_SPACE_BARRIER_WRITE);
		cur = bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE);
		if (cur != (uint32_t)fb)
			aprint_error_dev(self,
			    "layer 0 base readback %#x (expected %#x)\n",
			    cur, (uint32_t)fb);
	} else {
		aprint_normal(": layer 0 base %#x (ctrl %#x)\n", cur, ctrl);
	}

	if (display_active && sc->sc_have_pos) {
		line = bus_space_read_4(sc->sc_bst, sc->sc_pos_bsh,
		    DPL_SCAN_POS) >> 9;
		aprint_normal_dev(self, "scanning line %u\n", line);
	}

	if (apple_clcd_backlight_read(&bl_level) == 0) {
		if (display_active &&
		    apple_clcd_backlight_write(D1946_WLED_DEFAULT_LEVEL) == 0)
			bl_level = D1946_WLED_DEFAULT_LEVEL;
		aprint_normal_dev(self, "D1946 WLED backlight level %d/%d\n",
		    bl_level, D1946_WLED_MAX_LEVEL);
		if (sysctl_createv(NULL, 0, NULL, &node, CTLFLAG_PERMANENT,
		    CTLTYPE_NODE, "backlight", NULL, NULL, 0, NULL, 0,
		    CTL_MACHDEP, CTL_CREATE, CTL_EOL) == 0) {
			sysctl_createv(NULL, 0, &node, NULL,
			    CTLFLAG_PERMANENT | CTLFLAG_READWRITE,
			    CTLTYPE_INT, "level",
			    SYSCTL_DESCR("D1946 WLED brightness (0..2047)"),
			    apple_clcd_backlight_sysctl, 0, NULL, 0,
			    CTL_CREATE, CTL_EOL);
		}
	}
}

CFATTACH_DECL_NEW(apple_clcd, sizeof(struct apple_clcd_softc),
    apple_clcd_match, apple_clcd_attach, NULL, NULL);
