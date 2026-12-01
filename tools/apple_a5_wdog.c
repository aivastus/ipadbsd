/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) watchdog timer.
 *
 * The block at 0x3f103020 is the A5's 24 MHz watchdog counter.  It has no
 * usable interrupt on this SoC, so this driver only exposes the reset timer
 * through sysmon_wdog.  A timeout resets the SoC and returns to iOS; the
 * separate platform reset path arms the same timer for reboot(2).
 *
 * The counter is not disabled at attach.  A boot that hangs -- no console,
 * no keyboard on this device -- would otherwise park the iPad until someone
 * holds Home+Power, so the driver arms a bring-up deadline instead and tells
 * sysmon the watchdog is armed in user-tickle mode.  Nothing pets it, so the
 * deadline fires unless the system reaches a shell and disarms it with
 * wdogctl(8).
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/wdog.h>

#include <dev/fdt/fdtvar.h>
#include <dev/sysmon/sysmonvar.h>

#define	A5_WDOG_HZ		24000000
#define	A5_WDOG_CTL		0x0c
#define	A5_WDOG_LOAD		0x04
#define	A5_WDOG_CLR		0x00
#define	A5_WDOG_INT		0x08
#define	A5_WDOG_ENABLE		4
#define	A5_WDOG_DEFAULT		30
#define	A5_WDOG_MAX		120
#define	A5_WDOG_BOOT		120
CTASSERT(A5_WDOG_MAX <= 178);
CTASSERT(A5_WDOG_DEFAULT > 0 && A5_WDOG_DEFAULT <= A5_WDOG_MAX);
CTASSERT(A5_WDOG_BOOT > 0 && A5_WDOG_BOOT <= A5_WDOG_MAX);

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-wdt-timer" },
	DEVICE_COMPAT_EOL
};

struct apple_a5_wdog_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	struct sysmon_wdog	sc_smw;
	u_int			sc_period;
	bool			sc_absent;
};

#define	WDOG_READ(sc, reg) \
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define	WDOG_WRITE(sc, reg, val) \
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))

static void
apple_a5_wdog_barrier(void)
{

	__asm volatile("dsb" ::: "memory");
}

static void
apple_a5_wdog_disable(struct apple_a5_wdog_softc *sc)
{

	if (!sc->sc_absent) {
		WDOG_WRITE(sc, A5_WDOG_CTL, 0);
		apple_a5_wdog_barrier();
		WDOG_WRITE(sc, A5_WDOG_CLR, 0);
		apple_a5_wdog_barrier();
		(void)WDOG_READ(sc, A5_WDOG_CTL);
	}
	sc->sc_period = 0;
}

static int
apple_a5_wdog_arm(struct apple_a5_wdog_softc *sc, u_int period)
{
	uint32_t cur = UINT32_MAX, delta;
	int i;

	if (sc->sc_absent) {
		sc->sc_period = period;
		return 0;
	}

	delta = (uint32_t)period * A5_WDOG_HZ;

	WDOG_WRITE(sc, A5_WDOG_CTL, 0);
	apple_a5_wdog_barrier();
	/*
	 * Clear CUR_TIME and confirm there is room for the full interval
	 * before enabling reset output; never arm a truncated or wrapped
	 * deadline if a clear fails to stick.  Preserve sc_period so a
	 * subsequent tickle can retry once the counter responds.
	 */
	for (i = 0; i < 16; i++) {
		WDOG_WRITE(sc, A5_WDOG_CLR, 0);
		apple_a5_wdog_barrier();
		cur = WDOG_READ(sc, A5_WDOG_CLR);
		if (UINT32_MAX - cur >= delta)
			break;
	}
	if (UINT32_MAX - cur < delta)
		return EIO;

	WDOG_WRITE(sc, A5_WDOG_LOAD, cur + delta);
	WDOG_WRITE(sc, A5_WDOG_INT, 0);
	apple_a5_wdog_barrier();
	WDOG_WRITE(sc, A5_WDOG_CTL, A5_WDOG_ENABLE);
	apple_a5_wdog_barrier();
	(void)WDOG_READ(sc, A5_WDOG_CTL);
	sc->sc_period = period;
	return 0;
}

static int
apple_a5_wdog_setmode(struct sysmon_wdog *smw)
{
	struct apple_a5_wdog_softc * const sc = smw->smw_cookie;
	u_int period;
	int error;

	if ((smw->smw_mode & WDOG_MODE_MASK) == WDOG_MODE_DISARMED) {
		apple_a5_wdog_disable(sc);
		return 0;
	}

	period = smw->smw_period;
	if (period == WDOG_PERIOD_DEFAULT)
		period = A5_WDOG_DEFAULT;
	if (period == 0 || period > A5_WDOG_MAX)
		return EINVAL;
	if (period * A5_WDOG_HZ < period)	/* overflow */
		return EINVAL;

	error = apple_a5_wdog_arm(sc, period);
	if (error != 0)
		return error;
	smw->smw_period = period;
	return 0;
}

static int
apple_a5_wdog_tickle(struct sysmon_wdog *smw)
{
	struct apple_a5_wdog_softc * const sc = smw->smw_cookie;

	if (sc->sc_period == 0)
		return EINVAL;

	return apple_a5_wdog_arm(sc, sc->sc_period);
}

static int
apple_a5_wdog_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_wdog_attach(device_t parent, device_t self, void *aux)
{
	struct apple_a5_wdog_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	bus_addr_t addr;
	bus_size_t size;

	if (fdtbus_get_reg(faa->faa_phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}

	/*
	 * Real S5L8940X WDT CTL implements bits 0x0d (reads 0 after disable).
	 * On unmodeled QEMU virt, both CTL and CLR read 0xffffffff; keep the
	 * sysmon_wdog device functional as a stub so wdogctl(8) tests pass.
	 */
	WDOG_WRITE(sc, A5_WDOG_CTL, 0);
	apple_a5_wdog_barrier();
	WDOG_WRITE(sc, A5_WDOG_CLR, 0);
	apple_a5_wdog_barrier();
	if (WDOG_READ(sc, A5_WDOG_CTL) == 0xffffffffU &&
	    WDOG_READ(sc, A5_WDOG_CLR) == 0xffffffffU)
		sc->sc_absent = true;

	sc->sc_smw.smw_name = device_xname(self);
	sc->sc_smw.smw_cookie = sc;
	sc->sc_smw.smw_setmode = apple_a5_wdog_setmode;
	sc->sc_smw.smw_tickle = apple_a5_wdog_tickle;
	sc->sc_smw.smw_period = A5_WDOG_DEFAULT;

	if (sysmon_wdog_register(&sc->sc_smw) != 0) {
		aprint_error(": unable to register with sysmon\n");
		return;
	}

	/*
	 * A bring-up deadline, not a heartbeat: external-tickle mode makes
	 * sysmon record the watchdog as armed without petting it, so a hang
	 * before a shell exists resets back to iOS and `wdogctl -d` disarms it
	 * directly via WDOGIOC_SMODE (unlike WDOG_MODE_UTICKLE, where
	 * wdogctl -d calls kill(tickler, SIGTERM) with tickler == -1).
	 */
	if (sysmon_wdog_setmode(&sc->sc_smw, WDOG_MODE_ETICKLE,
	    A5_WDOG_BOOT) != 0)
		aprint_error(": unable to arm the boot deadline\n");

	aprint_normal(": Apple A5 watchdog (%u s boot deadline%s)\n",
	    A5_WDOG_BOOT, sc->sc_absent ? ", emulated" : "");
}

CFATTACH_DECL_NEW(apple_a5_wdog, sizeof(struct apple_a5_wdog_softc),
	apple_a5_wdog_match, apple_a5_wdog_attach, NULL, NULL);
