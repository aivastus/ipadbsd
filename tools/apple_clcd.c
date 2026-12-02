/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) CLCD and Dialog D1946 WLED backlight driver.
 *
 * Register windows (under soc@30000000):
 *   reg 0: 0x3a104000  ADBE/CLCD layer 0 control (+0x40) and base (+0x44)
 *   reg 1: 0x39200000  DPL scanline position counter (+0x54, >> 9 = line)
 *
 * iBoot/iBEC leaves the CLCD scanning out the boot framebuffer at 0x9f6fc000.
 * If the hardware responds and layer 0 is already pointing at simplefb's
 * framebuffer, leave it untouched and report the live scan line; if it points
 * elsewhere (and is not power-gated at 0xf0), point it back.  If the block
 * reads 0 or all ones (e.g. unmodeled in QEMU), do not touch it.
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

#include <arm/fdt/arm_simplefb.h>
#include <arm/apple/apple_a5_pmu.h>

#define	CLCD_L0_CTRL		0x0040U
#define	CLCD_L0_BASE		0x0044U
#define	CLCD_POWER_GATED	0x000000f0U
#define	DPL_SCAN_POS		0x0054U

/* Dialog D1946 PMU WLED backlight registers (11-bit DAC: d0[10:3], d1[2:0]). */
#define	D1946_WLED_BRIGHT_HI	0xd0U
#define	D1946_WLED_BRIGHT_LO	0xd1U
#define	D1946_WLED_EN		0xd2U
#define	D1946_WLED_ALL_STRINGS		0x3fU
#define	D1946_WLED_DEFAULT_LEVEL	1536	/* 0x600 (75% DAC) */
#define	D1946_WLED_MAX_LEVEL		2047

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-clcd" },
	DEVICE_COMPAT_EOL
};

struct apple_clcd_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_space_handle_t	sc_pos_bsh;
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
	int bl_level;

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;

	if (fdtbus_get_reg(faa->faa_phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}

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
	    bus_space_map(sc->sc_bst, pos_addr, pos_size, 0,
	    &sc->sc_pos_bsh) == 0)
		sc->sc_have_pos = true;

	if (cur == CLCD_POWER_GATED && ctrl == CLCD_POWER_GATED) {
		aprint_normal(": DISP0 power-gated (headless direct boot)\n");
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

	if (sc->sc_have_pos && cur != CLCD_POWER_GATED) {
		line = bus_space_read_4(sc->sc_bst, sc->sc_pos_bsh,
		    DPL_SCAN_POS) >> 9;
		aprint_normal_dev(self, "scanning line %u\n", line);
	}

	if (apple_clcd_backlight_read(&bl_level) == 0) {
		if (cur != CLCD_POWER_GATED &&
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
