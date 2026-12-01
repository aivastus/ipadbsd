/* $NetBSD$ */

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * Apple A5 (S5L8940X) PMGR CPU frequency measurement driver.
 *
 * Measures live Cortex-A9 CPU frequency via PMCCNTR against the 24 MHz
 * free-running watchdog counter (PMGR + 0x3020), reads the active PLL0
 * configuration (PMGR + 0x0000), and exposes read-only NetBSD
 * machdep.cpu.frequency.{current,available} sysctls.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/cpu.h>
#include <sys/device.h>
#include <sys/mutex.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include <dev/fdt/fdtvar.h>

#define	PMGR_PLL0		0x0000
#define	PMGR_WDT_CUR		0x3020	/* 24 MHz free-running reference */
#define	PMGR_MIN_REGSIZE	0x3030
#define	PMGR_REF_HZ		24000000ULL

#define	ARM_PMCR_E		__BIT(0)	/* PMU counters enable */
#define	ARM_PMCR_D		__BIT(3)	/* PMCCNTR divide-by-64 */
#define	ARM_PMCNTENSET_C	__BIT(31)	/* PMCCNTR enable */

struct apple_a5_cpufreq_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	kmutex_t		sc_lock;
	struct sysctllog	*sc_slog;
	u_int			sc_cur_mhz;
	char			sc_avail[32];
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-cpufreq" },
	DEVICE_COMPAT_EOL
};

static inline uint32_t
pmgr_read(struct apple_a5_cpufreq_softc *sc, bus_size_t off)
{
	return bus_space_read_4(sc->sc_bst, sc->sc_bsh, off);
}

static inline uint32_t
read_pmcr(void)
{
	uint32_t v;
	__asm volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(v));
	return v;
}

static inline uint32_t
read_pmccntr(void)
{
	uint32_t v;
	__asm volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v));
	return v;
}

static uint32_t
ensure_pmccntr_running(void)
{
	uint32_t pmcr;

	pmcr = read_pmcr();
	if ((pmcr & ARM_PMCR_E) == 0) {
		pmcr |= ARM_PMCR_E;
		__asm volatile("mcr p15, 0, %0, c9, c12, 0" :: "r"(pmcr));
	}
	__asm volatile("mcr p15, 0, %0, c9, c12, 1" :: "r"(ARM_PMCNTENSET_C));
	__asm volatile("isb" ::: "memory");
	return pmcr;
}

/*
 * Measure live CPU frequency in MHz by comparing PMCCNTR against the 24 MHz
 * PMGR watchdog counter over a 2 ms window (48,000 reference ticks) on a
 * single CPU with interrupts enabled.  Returns 0 if the 24 MHz reference is
 * not ticking or stalls.
 */
static u_int
apple_a5_measure_mhz(struct apple_a5_cpufreq_softc *sc)
{
	const uint32_t target_ticks = 48000;	/* 2 ms at 24 MHz */
	uint32_t pmcr, w0, w1, c0, c1, dw, dc;
	uint64_t cycles, cpu_hz;
	int iter;

	kpreempt_disable();
	pmcr = ensure_pmccntr_running();

	w0 = pmgr_read(sc, PMGR_WDT_CUR);
	__asm volatile("isb" ::: "memory");
	c0 = read_pmccntr();

	dw = 0;
	for (iter = 0; iter < 100; iter++) {	/* 10 ms max wall deadline */
		delay(100);
		w1 = pmgr_read(sc, PMGR_WDT_CUR);
		__asm volatile("isb" ::: "memory");
		c1 = read_pmccntr();
		dw = w1 - w0;
		if (dw >= target_ticks)
			break;
	}
	kpreempt_enable();

	if (dw < target_ticks)
		return 0;

	dc = c1 - c0;
	if (dc == 0)
		return 0;

	cycles = (pmcr & ARM_PMCR_D) ? ((uint64_t)dc << 6) : (uint64_t)dc;
	cpu_hz = (cycles * PMGR_REF_HZ) / (uint64_t)dw;
	return (u_int)((cpu_hz + 500000ULL) / 1000000ULL);
}

static int
apple_a5_sysctl_current(SYSCTLFN_ARGS)
{
	struct sysctlnode node = *rnode;
	struct apple_a5_cpufreq_softc * const sc = node.sysctl_data;
	int val;

	mutex_enter(&sc->sc_lock);
	u_int mhz = apple_a5_measure_mhz(sc);
	if (mhz > 0)
		sc->sc_cur_mhz = mhz;
	val = (int)sc->sc_cur_mhz;
	mutex_exit(&sc->sc_lock);

	node.sysctl_data = &val;
	return sysctl_lookup(SYSCTLFN_CALL(&node));
}

static void
apple_a5_cpufreq_sysctl_init(struct apple_a5_cpufreq_softc *sc)
{
	const struct sysctlnode *mnode, *cnode, *fnode;
	int err;

	err = sysctl_createv(&sc->sc_slog, 0, NULL, &mnode,
	    CTLFLAG_PERMANENT, CTLTYPE_NODE, "machdep", NULL,
	    NULL, 0, NULL, 0, CTL_MACHDEP, CTL_EOL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev,
		    "failed to create machdep sysctl node: %d\n", err);
		return;
	}
	err = sysctl_createv(&sc->sc_slog, 0, &mnode, &cnode,
	    0, CTLTYPE_NODE, "cpu", NULL,
	    NULL, 0, NULL, 0, CTL_CREATE, CTL_EOL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev,
		    "failed to create machdep.cpu sysctl node: %d\n", err);
		return;
	}
	err = sysctl_createv(&sc->sc_slog, 0, &cnode, &fnode,
	    0, CTLTYPE_NODE, "frequency", NULL,
	    NULL, 0, NULL, 0, CTL_CREATE, CTL_EOL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev,
		    "failed to create machdep.cpu.frequency node: %d\n", err);
		return;
	}

	err = sysctl_createv(&sc->sc_slog, 0, &fnode, NULL,
	    CTLFLAG_READONLY, CTLTYPE_INT, "current",
	    SYSCTL_DESCR("Current measured CPU frequency (MHz)"),
	    apple_a5_sysctl_current, 0, (void *)sc, 0, CTL_CREATE, CTL_EOL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev,
		    "failed to create frequency.current sysctl: %d\n", err);
	}

	err = sysctl_createv(&sc->sc_slog, 0, &fnode, NULL,
	    CTLFLAG_READONLY, CTLTYPE_STRING, "available",
	    SYSCTL_DESCR("Available CPU frequencies (MHz)"),
	    NULL, 0, sc->sc_avail, sizeof(sc->sc_avail), CTL_CREATE, CTL_EOL);
	if (err != 0) {
		aprint_error_dev(sc->sc_dev,
		    "failed to create frequency.available sysctl: %d\n", err);
	}
}

static int
apple_a5_cpufreq_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_cpufreq_attach(device_t parent, device_t self, void *aux)
{
	struct apple_a5_cpufreq_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;
	uint32_t pll0;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0 ||
	    size < PMGR_MIN_REGSIZE) {
		aprint_error(": invalid PMGR reg\n");
		return;
	}

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": cannot map PMGR\n");
		return;
	}

	pll0 = pmgr_read(sc, PMGR_PLL0);
	if (pll0 == 0 || pll0 == 0xffffffffU) {
		aprint_naive("\n");
		aprint_normal(": PMGR absent (PLL0 %#x); not attaching\n", pll0);
		bus_space_unmap(sc->sc_bst, sc->sc_bsh, size);
		return;
	}

	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_NONE);

	sc->sc_cur_mhz = apple_a5_measure_mhz(sc);
	if (sc->sc_cur_mhz > 0)
		snprintf(sc->sc_avail, sizeof(sc->sc_avail), "%u",
		    sc->sc_cur_mhz);
	else
		sc->sc_avail[0] = '\0';

	aprint_naive("\n");
	aprint_normal(": Apple A5 PMGR cpufreq (%u MHz, PLL0 %#010x)\n",
	    sc->sc_cur_mhz, pll0);

	apple_a5_cpufreq_sysctl_init(sc);
}

CFATTACH_DECL_NEW(apple_a5_cpufreq, sizeof(struct apple_a5_cpufreq_softc),
    apple_a5_cpufreq_match, apple_a5_cpufreq_attach, NULL, NULL);
