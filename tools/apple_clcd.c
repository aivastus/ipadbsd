/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) CLCD: verify/keep the panel scanning the boot framebuffer.
 *
 * Register windows (under soc@30000000):
 *   reg 0: 0x3a104000  layer 0 control (+0x40) and base address (+0x44)
 *   reg 1: 0x39200000  scanline position counter (+0x54, >> 9 = line)
 *
 * iBoot leaves the CLCD scanning out the boot framebuffer at 0x9f6fc000.
 * If the hardware responds and layer 0 is already pointing at simplefb's
 * framebuffer, leave it untouched and only report the live scan line; if it
 * points elsewhere, point it back.  If the block reads 0 or all ones (e.g.
 * unmodeled in QEMU), do not touch it.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/fdt/fdtvar.h>

#include <arm/fdt/arm_simplefb.h>

#define	CLCD_L0_CTRL	0x40
#define	CLCD_L0_BASE	0x44
#define	CLCD_SCAN_POS	0x54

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

static void
apple_clcd_attach(device_t parent, device_t self, void *aux)
{
	struct apple_clcd_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	bus_addr_t addr, pos_addr;
	bus_size_t size, pos_size;
	uint64_t fb;
	uint32_t cur, ctrl, line;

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

	if (cur != (uint32_t)fb) {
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

	if (sc->sc_have_pos) {
		line = bus_space_read_4(sc->sc_bst, sc->sc_pos_bsh,
		    CLCD_SCAN_POS) >> 9;
		aprint_normal_dev(self, "scanning line %u\n", line);
	}
}

CFATTACH_DECL_NEW(apple_clcd, sizeof(struct apple_clcd_softc),
    apple_clcd_match, apple_clcd_attach, NULL, NULL);
