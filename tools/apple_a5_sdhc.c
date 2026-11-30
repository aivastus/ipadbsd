/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) SDIO host controller attachment.
 *
 * The block at 0x30000000 is an SDHCI controller that reports version
 * 3.00 but is driven by iOS as a 2.00 host.  Writing Host Control 2
 * stops the card clock, so the generic sdhc(4) core is told to force
 * the 2.00 register interpretation.  The host also has a two-bank data
 * buffer that is not reset by a DAT-line reset; after each such reset
 * two stable 4-byte CMD53 reads are issued to put the banks back in
 * phase.  These are the two quirks that matter before the BCM4329 can
 * even be enumerated; the CIS quirks are handled by the SDIO layer and
 * the firmware is the remaining userspace/firmware problem.
 *
 * The bus is only handed to sdhc(4) after a bounded probe of the block
 * and of the card.  There is no card-detect pin, and sdmmc(4) keeps
 * config_pending raised until its probe of the card completes, so
 * mountroot waits for it; a block that is unclocked, or a chip that
 * never answers, would otherwise hold up boot for one command timeout
 * after another with nothing on the console to explain it.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/malloc.h>

#include <dev/clk/clk.h>
#include <dev/fdt/fdtvar.h>
#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>
#include <dev/sdmmc/sdmmcvar.h>

#include <arm/apple/apple_a5_pmu.h>

#define	A5_SDIO_CLKBASE_KHZ	48000
#define	A5_SDIO_INIT_CLK_KHZ	400
#define	A5_SDIO_CMD5		5
#define	A5_SDIO_CMD53		53
#define	A5_SDIO_PROBE_MS	200
#define	A5_SDIO_CCCR_REV	0x08

struct apple_a5_sdhc_softc {
	struct sdhc_softc	sc_base;
	struct sdhc_host	*sc_host[1];
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_size_t		sc_bsz;
	int			sc_phandle;
	void			*sc_ih;
	bool			sc_ready;
	u_int			sc_realign_errors;
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-sdio" },
	DEVICE_COMPAT_EOL
};

static int
apple_a5_sdhc_wait_state(struct apple_a5_sdhc_softc *sc, uint32_t mask)
{
	int i;

	/* sdmmc_delay() takes microseconds; 1000 of them is one second. */
	for (i = 0; i < 1000; i++) {
		if ((bus_space_read_4(sc->sc_bst, sc->sc_bsh,
		    SDHC_PRESENT_STATE) & mask) == 0)
			return 0;
		sdmmc_delay(1000);
	}

	return ETIMEDOUT;
}

/*
 * Read one stable 4-byte CCCR word with CMD53.  This runs after the
 * generic core has reset DAT, with the SD clock still running.  The
 * host's data buffer can be one word out of phase at this point; two
 * reads of a word that never changes are enough to resynchronise the
 * banks.  No locks are taken here because sdhc_soft_reset() calls the
 * hook with the host interrupt lock held.
 */
static int
apple_a5_sdhc_read4(struct apple_a5_sdhc_softc *sc, uint32_t addr,
    uint32_t *val)
{
	uint16_t status;
	int i;

	if (apple_a5_sdhc_wait_state(sc,
	    SDHC_CMD_INHIBIT_CMD | SDHC_CMD_INHIBIT_DAT) != 0)
		return ETIMEDOUT;

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
	    0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS,
	    0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_BLOCK_SIZE, 4);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_BLOCK_COUNT, 1);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_TRANSFER_MODE,
	    SDHC_READ_MODE | SDHC_BLOCK_COUNT_ENABLE);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, SDHC_ARGUMENT,
	    0x80000000U | (1U << 28) | (addr << 9) | 4);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_COMMAND,
	    (A5_SDIO_CMD53 << SDHC_COMMAND_INDEX_SHIFT) |
	    SDHC_DATA_PRESENT_SELECT | SDHC_CRC_CHECK_ENABLE |
	    SDHC_INDEX_CHECK_ENABLE | SDHC_RESP_LEN_48);

	for (i = 0; i < 1000; i++) {
		status = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		if ((status & SDHC_COMMAND_COMPLETE) != 0)
			break;
		sdmmc_delay(100);
	}
	if (i == 1000)
		return ETIMEDOUT;

	for (i = 0; i < 1000; i++) {
		status = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		if ((status & SDHC_BUFFER_READ_READY) != 0)
			break;
		sdmmc_delay(100);
	}
	if (i == 1000)
		return ETIMEDOUT;

	*val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, SDHC_DATA);

	for (i = 0; i < 1000; i++) {
		status = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		if ((status & SDHC_TRANSFER_COMPLETE) != 0)
			break;
		sdmmc_delay(100);
	}
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, 0xffff);

	return i == 1000 ? ETIMEDOUT : 0;
}

static void
apple_a5_sdhc_data_reset(struct sdhc_softc *base)
{
	struct apple_a5_sdhc_softc * const sc =
	    (struct apple_a5_sdhc_softc *)base;
	uint32_t v;
	int error;

	/*
	 * During attach the card is not powered yet.  A DAT reset before
	 * the bus is up is harmless and must not issue CMD53.
	 */
	if (!sc->sc_ready ||
	    (bus_space_read_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL) &
	     SDHC_BUS_POWER) == 0 ||
	    (bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL) &
	     SDHC_SDCLK_ENABLE) == 0)
		return;

	error = apple_a5_sdhc_read4(sc, A5_SDIO_CCCR_REV, &v);
	if (error == 0)
		error = apple_a5_sdhc_read4(sc, A5_SDIO_CCCR_REV, &v);
	(void)v;
	if (error != 0 && sc->sc_realign_errors++ == 0)
		aprint_error_dev(sc->sc_base.sc_dev,
		    "data-buffer realign failed (%d)\n", error);
}

/*
 * Bounded card-presence probe: power the bus, clock it at the
 * identification frequency and ask CMD5.  Returns true only when the
 * card answered inside A5_SDIO_PROBE_MS.
 */
static bool
apple_a5_sdhc_card_probe(struct apple_a5_sdhc_softc *sc)
{
	uint16_t clk, status, eintr;
	uint32_t resp;
	u_int div, i;
	bool present;

	/* 3.3 V onto the bus.  sdhc(4) resets this host again anyway. */
	bus_space_write_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL,
	    SDHC_BUS_POWER | (SDHC_VOLTAGE_3_3V << SDHC_VOLTAGE_SHIFT));
	sdmmc_delay(1000);
	if (!(bus_space_read_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL) &
	    SDHC_BUS_POWER))
		return false;

	/*
	 * Release the BCM4329 from reset.  iBEC leaves its REG_ON (PMU GPIO 3)
	 * deasserted, and a chip held in reset never answers CMD5; Linux does
	 * this with an mmc-pwrseq, so the tree's reset sequencing is power,
	 * REG_ON, 100 ms for the boot ROM, then the identification clock.
	 * The helper reports the register before and after under boot -v.
	 */
	(void)apple_a5_pmu_wifi_power();
	sdmmc_delay(100000);

	/*
	 * Identification clock: base / (2 * divisor).  SDCLK stays off
	 * until the internal clock reports stable.
	 */
	div = (A5_SDIO_CLKBASE_KHZ * 1000) / (2 * A5_SDIO_INIT_CLK_KHZ);
	if (div == 0 || div > SDHC_SDCLK_DIV_MASK)
		div = SDHC_SDCLK_DIV_MASK;
	clk = (uint16_t)((div << SDHC_SDCLK_DIV_SHIFT) |
	    SDHC_INTCLK_ENABLE);

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL, clk);
	for (i = 0; i < 100; i++) {
		if (bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_CLOCK_CTL) & SDHC_INTCLK_STABLE)
			break;
		sdmmc_delay(1000);
	}
	if (i == 100) {
		present = false;
		goto out;
	}

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL,
	    clk | SDHC_SDCLK_ENABLE);
	sdmmc_delay(2000);

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, 0xffff);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, SDHC_ARGUMENT, 0);
	/* R4 carries no CRC, so only the response length is selected. */
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_COMMAND,
	    (A5_SDIO_CMD5 << SDHC_COMMAND_INDEX_SHIFT) | SDHC_RESP_LEN_48);

	present = false;
	for (i = 0; i < A5_SDIO_PROBE_MS * 10; i++) {
		status = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		if (status & SDHC_COMMAND_COMPLETE) {
			present = true;
			break;
		}
		eintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_EINTR_STATUS);
		if (eintr & SDHC_CMD_TIMEOUT_ERROR)
			break;
		sdmmc_delay(100);
	}

	if (present) {
		resp = bus_space_read_4(sc->sc_bst, sc->sc_bsh,
		    SDHC_RESPONSE);
		aprint_verbose_dev(sc->sc_base.sc_dev,
		    "CMD5 answered, OCR %#x\n", resp);
	}

out:
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL, 0);
	bus_space_write_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL, 0);

	return present;
}

static int
apple_a5_sdhc_card_detect(struct sdhc_softc *base)
{

	/* The BCM4329 is soldered down; there is no card-detect pin. */
	return 1;
}

static int
apple_a5_sdhc_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_sdhc_attach(device_t parent, device_t self, void *aux)
{
	struct apple_a5_sdhc_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	char intrstr[128];
	struct clk *clk;
	bus_addr_t addr;
	bus_size_t size;
	int error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	clk = fdtbus_clock_get(phandle, "gate");
	if (clk != NULL) {
		error = clk_enable(clk);
		if (error == ENXIO) {
			aprint_naive("\n");
			aprint_normal(": SDIO clock gate absent; not attaching\n");
			return;
		}
		if (error != 0) {
			aprint_error(": couldn't enable SDIO clock: %d\n",
			    error);
			return;
		}
	}

	sc->sc_phandle = phandle;
	sc->sc_bst = faa->faa_bst;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_bsz = size;

	sc->sc_base.sc_dev = self;
	sc->sc_base.sc_host = sc->sc_host;
	sc->sc_base.sc_dmat = faa->faa_dmat;
	sc->sc_base.sc_flags =
	    SDHC_FLAG_FORCE_V2 |
	    SDHC_FLAG_NO_1_8_V |
	    SDHC_FLAG_SINGLE_POWER_WRITE;
	sc->sc_base.sc_clkbase = A5_SDIO_CLKBASE_KHZ;
	sc->sc_base.sc_vendor_card_detect = apple_a5_sdhc_card_detect;
	sc->sc_base.sc_vendor_data_reset = apple_a5_sdhc_data_reset;

	aprint_naive("\n");
	aprint_normal(": Apple A5 SDHCI (SDIO)\n");

	/*
	 * An absent or unclocked block reads back all ones; there is no
	 * point in resetting it, and attaching would wedge boot behind a
	 * probe that can only time out.
	 */
	if (bus_space_read_2(sc->sc_bst, sc->sc_bsh,
	    SDHC_HOST_CTL_VERSION) == 0xffff) {
		aprint_error_dev(self, "no controller at %#lx; not attaching\n",
		    (unsigned long)addr);
		return;
	}

	/* Never attach a bus whose card cannot answer; see above. */
	if (!apple_a5_sdhc_card_probe(sc)) {
		aprint_normal_dev(self,
		    "no card answered CMD5; leaving the bus idle\n");
		return;
	}

	if (sdhc_host_found(&sc->sc_base, sc->sc_bst, sc->sc_bsh,
	    sc->sc_bsz) != 0) {
		aprint_error_dev(self, "couldn't initialize host\n");
		return;
	}

	if (!fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr))) {
		aprint_error_dev(self, "couldn't decode interrupt\n");
		return;
	}
	sc->sc_ih = fdtbus_intr_establish_xname(phandle, 0, IPL_SDMMC, 0,
	    sdhc_intr, &sc->sc_base, device_xname(self));
	if (sc->sc_ih == NULL) {
		aprint_error_dev(self, "couldn't establish interrupt on %s\n",
		    intrstr);
		return;
	}
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);

	sc->sc_ready = true;
}

CFATTACH_DECL_NEW(apple_a5_sdhc, sizeof(struct apple_a5_sdhc_softc),
    apple_a5_sdhc_match, apple_a5_sdhc_attach, NULL, NULL);
