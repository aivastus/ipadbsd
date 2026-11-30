/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) CLCD: keep the panel scanning the boot framebuffer.
 *
 * iBoot leaves the display controller programmed, with layer 0 pointing at
 * the framebuffer the boot loader paints.  NetBSD's simple-framebuffer driver
 * only writes memory, so if the layer is ever left on another buffer the
 * console is written where nothing scans.  This driver points layer 0 back at
 * the simple-framebuffer address; the panel timing iBoot set is left alone.
 *
 * Register window: the A5 device tree's arm-io/clcd.  Layer 0's base is at
 * +0x44 and the line being scanned at +0x54 (Cascadia moved the base by hand
 * and the picture followed).  The block has no PMGR clock gate.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/fdt/fdtvar.h>

#include <arm/fdt/arm_simplefb.h>

#define	CLCD_L0_BASE	0x44
#define	CLCD_L0_POS	0x54

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-clcd" },
	DEVICE_COMPAT_EOL
};

struct apple_clcd_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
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
	bus_addr_t addr;
	bus_size_t size;
	uint64_t fb;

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
		return;
	}

	aprint_normal(": layer 0 base -> %#lx\n", (unsigned long)fb);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE, (uint32_t)fb);
	bus_space_barrier(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE, 4,
	    BUS_SPACE_BARRIER_WRITE);

	aprint_normal("%s: base %#x, scanning line %u\n", device_xname(self),
	    bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_BASE),
	    bus_space_read_4(sc->sc_bst, sc->sc_bsh, CLCD_L0_POS) >> 9);
}

CFATTACH_DECL_NEW(apple_clcd, sizeof(struct apple_clcd_softc),
    apple_clcd_match, apple_clcd_attach, NULL, NULL);
