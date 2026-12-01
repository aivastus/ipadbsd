/* $NetBSD$ */

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * Apple A5 (S5L8940X) PL310 1 MB L2 cache + Apple CIF bring-up glue.
 *
 * Configures the K93/K94 PL310 latencies, shared-override, prefetch (offset 5,
 * no double linefill per PL310 r3p0 erratum 752271), dynamic clock gating,
 * and Apple's mandatory CIF coherency registers (+0x1020 = 1, +0x1120 =
 * 0x80000100) before delegating enable/maintenance to NetBSD's arml2cc(4).
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/cpu.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <arm/cpufunc.h>
#include <arm/cortex/mpcore_var.h>
#include <arm/cortex/pl310_reg.h>
#include <arm/cortex/pl310_var.h>

#include <dev/fdt/fdtvar.h>

#define	APPLE_A5_PL310_REGSIZE	0x1000
#define	APPLE_A5_PL310_LATENCY	0x00000110U	/* <2 2 1> setup/read/write */
#define	APPLE_A5_PREF_OFFSET	5U
#define	APPLE_A5_CIF_REG0	0x1020
#define	APPLE_A5_CIF_REG1	0x1120
#define	APPLE_A5_CIF_VAL0	0x00000001U
#define	APPLE_A5_CIF_VAL1	0x80000100U

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-pl310" },
	DEVICE_COMPAT_EOL
};

static int
apple_a5_l2cc_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_l2cc_attach(device_t parent, device_t self, void *aux)
{
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_space_tag_t bst = faa->faa_bst;
	bus_space_handle_t l2_bsh, cif_bsh;
	bus_addr_t l2_addr, cif_addr;
	bus_size_t l2_size, cif_size;
	uint32_t id, ctl, auxctl, pref, pwr;
	uint32_t cif0_pre, cif1_pre, cif0_post, cif1_post;

	if (fdtbus_get_reg(phandle, 0, &l2_addr, &l2_size) != 0 ||
	    l2_size < APPLE_A5_PL310_REGSIZE) {
		aprint_error(": missing or short PL310 reg\n");
		return;
	}
	if (fdtbus_get_reg(phandle, 1, &cif_addr, &cif_size) != 0 ||
	    cif_size < APPLE_A5_CIF_REG1 + 4) {
		aprint_error(": missing Apple CIF reg\n");
		return;
	}
	if (bus_space_map(bst, l2_addr, l2_size, 0, &l2_bsh) != 0) {
		aprint_error(": cannot map PL310\n");
		return;
	}

	/* QEMU virt has no PL310 at 0x3e000000; probe safely before touching. */
	id = bus_space_read_4(bst, l2_bsh, L2C_CACHE_ID);
	if (id == 0 || id == 0xffffffffU ||
	    __SHIFTOUT(id, CACHE_ID_IMPL) != 0x41 ||
	    __SHIFTOUT(id, CACHE_ID_PART) != CACHE_ID_PART_PL310) {
		aprint_naive("\n");
		aprint_normal(": PL310 absent (id %#x); not attaching\n", id);
		bus_space_unmap(bst, l2_bsh, l2_size);
		return;
	}

	if (bus_space_map(bst, cif_addr, cif_size, 0, &cif_bsh) != 0) {
		aprint_error(": cannot map Apple CIF\n");
		bus_space_unmap(bst, l2_bsh, l2_size);
		return;
	}

	ctl = bus_space_read_4(bst, l2_bsh, L2C_CTL);
	cif0_pre = bus_space_read_4(bst, cif_bsh, APPLE_A5_CIF_REG0);
	cif1_pre = bus_space_read_4(bst, cif_bsh, APPLE_A5_CIF_REG1);
	if ((ctl & 1) == 0) {
		/* Program K93/K94 RAM latencies, aux, prefetch, and power. */
		bus_space_write_4(bst, l2_bsh, L2C_TAGRAM_CTL,
		    APPLE_A5_PL310_LATENCY);
		bus_space_write_4(bst, l2_bsh, L2C_DATARAM_CTL,
		    APPLE_A5_PL310_LATENCY);

		auxctl = bus_space_read_4(bst, l2_bsh, L2C_AUXCTL);
		auxctl |= AUXCTL_SHARED_ATT_OVR | AUXCTL_D_PREFETCH |
		    AUXCTL_I_PREFETCH;
		auxctl &= ~AUXCTL_FULL_LINE_WR0;
		bus_space_write_4(bst, l2_bsh, L2C_AUXCTL, auxctl);

		pref = bus_space_read_4(bst, l2_bsh, L2C_PREFETCH_CTL);
		pref &= ~(PREFETCHCTL_DBLLINEF_EN | 0x1fU);
		pref |= PREFETCHCTL_DATAPREF_EN | PREFETCHCTL_INSTRPREF_EN |
		    APPLE_A5_PREF_OFFSET;
		bus_space_write_4(bst, l2_bsh, L2C_PREFETCH_CTL, pref);

		pwr = bus_space_read_4(bst, l2_bsh, L2C_POWER_CTL);
		pwr |= POWERCTL_DYNCLKGATE;
		pwr &= ~POWERCTL_STANDBY;
		bus_space_write_4(bst, l2_bsh, L2C_POWER_CTL, pwr);

		/*
		 * Apple's CIF coherency block must be enabled while PL310 is
		 * disabled (before turning on L2), otherwise dual-core SMP
		 * under load freezes silently.
		 */
		bus_space_write_4(bst, cif_bsh, APPLE_A5_CIF_REG0,
		    APPLE_A5_CIF_VAL0);
		bus_space_write_4(bst, cif_bsh, APPLE_A5_CIF_REG1,
		    APPLE_A5_CIF_VAL1);
		dsb(sy);
		cif0_post = bus_space_read_4(bst, cif_bsh, APPLE_A5_CIF_REG0);
		cif1_post = bus_space_read_4(bst, cif_bsh, APPLE_A5_CIF_REG1);
	} else {
		/*
		 * Firmware left PL310 enabled: do not mutate live coherency
		 * registers while cache traffic may be in flight.
		 */
		cif0_post = cif0_pre;
		cif1_post = cif1_pre;
	}
	bus_space_unmap(bst, cif_bsh, cif_size);

	arml2cc_init(bst, l2_bsh, 0);

	aprint_naive("\n");
	aprint_normal(": Apple A5 PL310 (%u KB, %u-way, CIF %#x->%#x %#x->%#x)\n",
	    arm_scache.dcache_size / 1024, arm_scache.dcache_ways,
	    cif0_pre, cif0_post, cif1_pre, cif1_post);
	if ((ctl & 1) != 0 &&
	    (cif0_post != APPLE_A5_CIF_VAL0 || cif1_post != APPLE_A5_CIF_VAL1)) {
		aprint_error_dev(self,
		    "warning: PL310 already enabled with unexpected CIF "
		    "(%#x, %#x)\n", cif0_post, cif1_post);
	}

	struct mpcore_attach_args mpcaa = {
		.mpcaa_name = "arml2cc",
		.mpcaa_memt = bst,
		.mpcaa_memh = l2_bsh,
		.mpcaa_off1 = 0,
		.mpcaa_off2 = 0,
	};
	config_found(self, &mpcaa, NULL, CFARGS_NONE);
}

CFATTACH_DECL_NEW(apple_a5_l2cc, 0,
    apple_a5_l2cc_match, apple_a5_l2cc_attach, NULL, NULL);
