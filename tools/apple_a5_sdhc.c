/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) SDIO host controller attachment.
 *
 * The block at 0x30000000 is an SDHCI controller that reports version 3.00
 * but is driven by iOS (and its IOP firmware) as a 2.00 host:
 *   - Writing Host Control 2 (0x3e) stops the card clock dead, so sdhc(4)
 *     is forced to the 2.00 register interpretation (SDHC_FLAG_FORCE_V2).
 *   - Clock control writes must be read-modify-write preserving bit 1
 *     (SDHC_INTCLK_STABLE) and using power-of-two v2 divisors (field = div/2).
 *   - DMA (SDMA/ADMA) is not used by iOS; PIO through the buffer data port
 *     is used instead (SDHC_FLAG_USE_DMA left clear).
 *   - The host has a two-bank data buffer that no reset clears.  After a
 *     DAT-line error reset, two 4-byte CMD53 reads on function 0 check the
 *     bank phase against known CCCR/CIS words (read via CMD52); if one word
 *     late, one unread CMD53 across a CMD+DAT reset swaps the banks back.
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
#define	A5_SDIO_CMD52		52
#define	A5_SDIO_CMD53		53
#define	A5_SDIO_PROBE_MS	200
#define	A5_SDIO_CCCR_CAPS	0x08
#define	A5_SDIO_R5_ERR_MASK	0xcb00U
#define	A5_SDIO_CIS_MIN		0x1000U
#define	A5_SDIO_CIS_MAX		0x1fff0U

struct apple_a5_sdhc_softc {
	struct sdhc_softc	sc_base;
	struct sdhc_host	*sc_host[1];
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_size_t		sc_bsz;
	int			sc_phandle;
	void			*sc_ih;
	bool			sc_ready;
	uint32_t		sc_cis_addr;
	uint32_t		sc_known_cis;
	uint32_t		sc_known_cccr;
	u_int			sc_realigned;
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

	for (i = 0; i < 500; i++) {
		if ((bus_space_read_4(sc->sc_bst, sc->sc_bsh,
		    SDHC_PRESENT_STATE) & mask) == 0)
			return 0;
		sdmmc_delay(10);
	}

	return ETIMEDOUT;
}

static int
apple_a5_sdhc_soft_reset(struct apple_a5_sdhc_softc *sc, uint8_t mask)
{
	int i;

	bus_space_write_1(sc->sc_bst, sc->sc_bsh, SDHC_SOFTWARE_RESET, mask);
	for (i = 0; i < 500; i++) {
		if ((bus_space_read_1(sc->sc_bst, sc->sc_bsh,
		    SDHC_SOFTWARE_RESET) & mask) == 0)
			return 0;
		sdmmc_delay(10);
	}
	return ETIMEDOUT;
}

/*
 * Raw polled CMD52 single-byte read on function 0 (bypasses the two-bank
 * data buffer).  Caller holds the sdhc host interrupt lock with signals masked.
 */
static int
apple_a5_sdhc_cmd52_read(struct apple_a5_sdhc_softc *sc, uint32_t addr,
    uint8_t *val)
{
	uint16_t nintr = 0, eintr = 0;
	uint32_t resp;
	int i;

	if (apple_a5_sdhc_wait_state(sc, SDHC_CMD_INHIBIT_CMD) != 0)
		return EBUSY;

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
	    SDHC_COMMAND_COMPLETE | SDHC_ERROR_INTERRUPT);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, 0xffff);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, SDHC_ARGUMENT,
	    (addr & 0x1ffffU) << 9);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_COMMAND,
	    (A5_SDIO_CMD52 << SDHC_COMMAND_INDEX_SHIFT) |
	    SDHC_CRC_CHECK_ENABLE | SDHC_INDEX_CHECK_ENABLE |
	    SDHC_RESP_LEN_48);

	for (i = 0; i < 500; i++) {
		nintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		eintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_EINTR_STATUS);
		if ((nintr & SDHC_COMMAND_COMPLETE) != 0 || eintr != 0)
			break;
		sdmmc_delay(10);
	}
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
	    nintr & (SDHC_COMMAND_COMPLETE | SDHC_ERROR_INTERRUPT));
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, eintr);
	if ((nintr & SDHC_COMMAND_COMPLETE) == 0 || eintr != 0)
		return EIO;

	resp = bus_space_read_4(sc->sc_bst, sc->sc_bsh, SDHC_RESPONSE);
	if ((resp & A5_SDIO_R5_ERR_MASK) != 0)
		return EIO;

	*val = (uint8_t)(resp & 0xffU);
	return 0;
}

/*
 * Raw polled 4-byte CMD53 read on function 0 (incrementing address, byte mode).
 * If val == NULL, leaves the word unread in the buffer to swap the two banks
 * across a subsequent CMD+DAT reset.
 */
static int
apple_a5_sdhc_read4(struct apple_a5_sdhc_softc *sc, uint32_t addr,
    uint32_t *val)
{
	const uint16_t nmask = SDHC_COMMAND_COMPLETE | SDHC_TRANSFER_COMPLETE |
	    SDHC_BUFFER_READ_READY | SDHC_ERROR_INTERRUPT;
	uint16_t nintr = 0, eintr = 0;
	uint32_t resp;
	int i;

	if (apple_a5_sdhc_wait_state(sc,
	    SDHC_CMD_INHIBIT_CMD | SDHC_CMD_INHIBIT_DAT) != 0)
		return EBUSY;

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS, nmask);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_BLOCK_SIZE, 4);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_BLOCK_COUNT, 1);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_TRANSFER_MODE,
	    SDHC_READ_MODE | SDHC_BLOCK_COUNT_ENABLE);
	/* R/W=0 (read), Func=0, BlockMode=0, OP=1 (incr), addr, count=4. */
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, SDHC_ARGUMENT,
	    (1U << 26) | ((addr & 0x1ffffU) << 9) | 4U);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_COMMAND,
	    (A5_SDIO_CMD53 << SDHC_COMMAND_INDEX_SHIFT) |
	    SDHC_DATA_PRESENT_SELECT | SDHC_CRC_CHECK_ENABLE |
	    SDHC_INDEX_CHECK_ENABLE | SDHC_RESP_LEN_48);

	for (i = 0; i < 500; i++) {
		nintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		eintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_EINTR_STATUS);
		if ((nintr & SDHC_COMMAND_COMPLETE) != 0 || eintr != 0)
			break;
		sdmmc_delay(10);
	}
	if ((nintr & SDHC_COMMAND_COMPLETE) == 0 || eintr != 0) {
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
		    nintr & nmask);
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS,
		    eintr);
		return EIO;
	}
	resp = bus_space_read_4(sc->sc_bst, sc->sc_bsh, SDHC_RESPONSE);
	if ((resp & A5_SDIO_R5_ERR_MASK) != 0) {
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
		    nintr & nmask);
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS,
		    eintr);
		return EIO;
	}

	for (i = 0; i < 500; i++) {
		if ((bus_space_read_4(sc->sc_bst, sc->sc_bsh,
		    SDHC_PRESENT_STATE) & SDHC_BUFFER_READ_ENABLE) != 0)
			break;
		eintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_EINTR_STATUS);
		if (eintr != 0) {
			bus_space_write_2(sc->sc_bst, sc->sc_bsh,
			    SDHC_EINTR_STATUS, eintr);
			return EIO;
		}
		sdmmc_delay(10);
	}
	if ((bus_space_read_4(sc->sc_bst, sc->sc_bsh,
	    SDHC_PRESENT_STATE) & SDHC_BUFFER_READ_ENABLE) == 0)
		return ETIMEDOUT;

	if (val == NULL)
		return 0;

	*val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, SDHC_DATA);

	for (i = 0; i < 500; i++) {
		nintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_NINTR_STATUS);
		eintr = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
		    SDHC_EINTR_STATUS);
		if ((nintr & SDHC_TRANSFER_COMPLETE) != 0 || eintr != 0)
			break;
		sdmmc_delay(10);
	}
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
	    nintr & nmask);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, eintr);

	return ((nintr & SDHC_TRANSFER_COMPLETE) != 0 && eintr == 0) ? 0 : EIO;
}

/*
 * Check and realign the A5 SDHC's two-bank data buffer after a DAT-line
 * error reset.  Runs from sdhc_soft_reset() with the host interrupt lock held.
 * Returns 0 once banks are confirmed in phase, or EIO if realignment failed.
 */
static int
apple_a5_sdhc_data_reset(struct sdhc_softc *base)
{
	struct apple_a5_sdhc_softc * const sc =
	    (struct apple_a5_sdhc_softc *)base;
	uint16_t nsig, esig;
	uint32_t a, b, cis;
	uint8_t byte;
	bool swapped = false;
	int i, tries, error = EIO;

	if (!sc->sc_ready ||
	    (bus_space_read_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL) &
	     SDHC_BUS_POWER) == 0 ||
	    (bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL) &
	     SDHC_SDCLK_ENABLE) == 0)
		return 0;

	nsig = bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_SIGNAL_EN);
	esig = bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_SIGNAL_EN);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_SIGNAL_EN, 0);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_SIGNAL_EN, 0);

	if (sc->sc_known_cccr == 0) {
		a = b = 0;
		for (i = 0; i < 4; i++) {
			if (apple_a5_sdhc_cmd52_read(sc,
			    A5_SDIO_CCCR_CAPS + i, &byte) != 0)
				goto out;
			b |= (uint32_t)byte << (8 * i);
		}
		cis = b >> 8;		/* CCCR 0x09..0x0b */
		if (cis < A5_SDIO_CIS_MIN || cis > A5_SDIO_CIS_MAX)
			goto out;
		for (i = 0; i < 4; i++) {
			if (apple_a5_sdhc_cmd52_read(sc,
			    cis + i, &byte) != 0)
				goto out;
			a |= (uint32_t)byte << (8 * i);
		}
		if (a == b)
			goto out;
		sc->sc_cis_addr = cis;
		sc->sc_known_cis = a;
		sc->sc_known_cccr = b;
	}

	for (tries = 0; tries < 4; tries++) {
		if (apple_a5_sdhc_read4(sc, sc->sc_cis_addr, &a) != 0 ||
		    apple_a5_sdhc_read4(sc, A5_SDIO_CCCR_CAPS, &b) != 0) {
			if (apple_a5_sdhc_soft_reset(sc,
			    SDHC_RESET_CMD | SDHC_RESET_DAT) != 0)
				goto out;
			continue;
		}
		if (b == sc->sc_known_cccr) {
			if (swapped) {
				sc->sc_realigned++;
				if (sc->sc_realigned <= 4)
					aprint_normal_dev(sc->sc_base.sc_dev,
					    "data buffer realigned (%u)\n",
					    sc->sc_realigned);
			}
			error = 0;
			goto out;
		}
		if (b != sc->sc_known_cis) {
			if (sc->sc_realign_errors++ == 0)
				aprint_error_dev(sc->sc_base.sc_dev,
				    "data-buffer check %#08x %#08x != %#08x %#08x\n",
				    a, b, sc->sc_known_cis, sc->sc_known_cccr);
			goto out;
		}
		/* One word late: leave one CMD53 unread across CMD+DAT reset. */
		if (apple_a5_sdhc_read4(sc, A5_SDIO_CCCR_CAPS, NULL) != 0 ||
		    apple_a5_sdhc_soft_reset(sc,
		    SDHC_RESET_CMD | SDHC_RESET_DAT) != 0)
			goto out;
		swapped = true;
	}
	if (sc->sc_realign_errors++ == 0)
		aprint_error_dev(sc->sc_base.sc_dev,
		    "data-buffer realign failed\n");

out:
	if (error != 0) {
		if (sc->sc_realign_errors++ < 4)
			aprint_error_dev(sc->sc_base.sc_dev,
			    "data-buffer resync error %d (cccr=%#x cis=%#x)\n",
			    error, sc->sc_known_cccr, sc->sc_known_cis);
		(void)apple_a5_sdhc_soft_reset(sc,
		    SDHC_RESET_CMD | SDHC_RESET_DAT);
	}
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
	    SDHC_COMMAND_COMPLETE | SDHC_TRANSFER_COMPLETE |
	    SDHC_BUFFER_READ_READY | SDHC_ERROR_INTERRUPT);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_SIGNAL_EN, nsig);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_SIGNAL_EN, esig);
	return error;
}

/*
 * Bounded card-presence probe using the IOP's RMW v2 clock sequence:
 * reset host, enable status bits, power 3.3 V, power-cycle REG_ON, set a
 * power-of-two identification clock preserving SDHC_INTCLK_STABLE, and send
 * CMD5.  Returns true only when the BCM4329 answers.
 */
static bool
apple_a5_sdhc_card_probe(struct apple_a5_sdhc_softc *sc, u_int base_khz)
{
	uint16_t clk, status = 0, eintr = 0;
	uint32_t resp;
	u_int div, i, attempt;
	bool present = false;

	if (apple_a5_sdhc_soft_reset(sc, SDHC_RESET_ALL) != 0) {
		aprint_normal_dev(sc->sc_base.sc_dev,
		    "SDHC soft reset timed out\n");
		return false;
	}

	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_SIGNAL_EN, 0);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_SIGNAL_EN, 0);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS_EN, 0xffff);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS_EN, 0xffff);
	bus_space_write_1(sc->sc_bst, sc->sc_bsh, SDHC_TIMEOUT_CTL,
	    SDHC_TIMEOUT_MAX);

	/* 3.3 V onto the bus. */
	bus_space_write_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL,
	    SDHC_BUS_POWER | (SDHC_VOLTAGE_3_3V << SDHC_VOLTAGE_SHIFT));
	sdmmc_delay(10000);
	if (!(bus_space_read_1(sc->sc_bst, sc->sc_bsh, SDHC_POWER_CTL) &
	    SDHC_BUS_POWER)) {
		aprint_normal_dev(sc->sc_base.sc_dev,
		    "SDHC bus power bit did not stick\n");
		return false;
	}

	/* Power-cycle BCM4329 REG_ON (PMU GPIO 3) and wait for its boot ROM. */
	if (apple_a5_pmu_wifi_power() != 0) {
		aprint_normal_dev(sc->sc_base.sc_dev,
		    "PMU Wi-Fi power sequence failed; skipping CMD5\n");
		goto out;
	}
	sdmmc_delay(150000);

	/*
	 * IOP RMW clock setup with SDHCI v2 power-of-two divisor:
	 * field = div/2 (div = 1, 2, 4, ..., 256).  Every write preserves
	 * bit 1 (SDHC_INTCLK_STABLE) as read back; clearing it kills the
	 * clock on Apple's S5L8940X SDHC.
	 */
	div = 1;
	while (div < 256 && (base_khz / div) > A5_SDIO_INIT_CLK_KHZ)
		div <<= 1;

	clk = bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL);
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL,
	    clk & ~SDHC_SDCLK_ENABLE);

	clk = (bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL) &
	    0x00ffU & ~SDHC_SDCLK_ENABLE) |
	    (uint16_t)((div >> 1) << SDHC_SDCLK_DIV_SHIFT) |
	    SDHC_INTCLK_ENABLE;
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL, clk);

	for (i = 0; i < 150; i++) {
		clk = bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL);
		if (clk & SDHC_INTCLK_STABLE)
			break;
		sdmmc_delay(100);
	}
	if (!(clk & SDHC_INTCLK_STABLE)) {
		aprint_normal_dev(sc->sc_base.sc_dev,
		    "internal clock never stable (clkctl=%#x)\n", clk);
		goto out;
	}

	/* Preserve clk as read back (with SDHC_INTCLK_STABLE set) + SDCLK. */
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL,
	    clk | SDHC_SDCLK_ENABLE);
	sdmmc_delay(5000);

	for (attempt = 0; attempt < 3 && !present; attempt++) {
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_NINTR_STATUS,
		    0xffff);
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_EINTR_STATUS,
		    0xffff);
		bus_space_write_4(sc->sc_bst, sc->sc_bsh, SDHC_ARGUMENT, 0);
		/* R4 carries no CRC, so only the response length is selected. */
		bus_space_write_2(sc->sc_bst, sc->sc_bsh, SDHC_COMMAND,
		    (A5_SDIO_CMD5 << SDHC_COMMAND_INDEX_SHIFT) |
		    SDHC_RESP_LEN_48);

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
		if (!present) {
			(void)apple_a5_sdhc_soft_reset(sc, SDHC_RESET_CMD);
			sdmmc_delay(20000);
		}
	}

	if (present) {
		resp = bus_space_read_4(sc->sc_bst, sc->sc_bsh,
		    SDHC_RESPONSE);
		aprint_normal_dev(sc->sc_base.sc_dev,
		    "CMD5 answered (OCR %#x, clkctl %#x)\n", resp,
		    bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL));
	} else {
		aprint_normal_dev(sc->sc_base.sc_dev,
		    "CMD5 failed (clkctl=%#x present=%#x nintr=%#x eintr=%#x)\n",
		    bus_space_read_2(sc->sc_bst, sc->sc_bsh, SDHC_CLOCK_CTL),
		    bus_space_read_4(sc->sc_bst, sc->sc_bsh, SDHC_PRESENT_STATE),
		    status, eintr);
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
	uint32_t raw_caps;
	uint16_t raw_ver;
	u_int base_khz;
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

	aprint_naive("\n");
	aprint_normal(": Apple A5 SDHCI (SDIO)\n");

	raw_ver = bus_space_read_2(sc->sc_bst, sc->sc_bsh,
	    SDHC_HOST_CTL_VERSION);
	if (raw_ver == 0xffff) {
		aprint_error_dev(self, "no controller at %#lx; not attaching\n",
		    (unsigned long)addr);
		return;
	}
	raw_caps = bus_space_read_4(sc->sc_bst, sc->sc_bsh, SDHC_CAPABILITIES);
	base_khz = SDHC_BASE_FREQ_KHZ(raw_caps);
	if (base_khz == 0)
		base_khz = A5_SDIO_CLKBASE_KHZ;
	aprint_normal_dev(self, "hw ver %#06x, caps %#010x, base %u kHz\n",
	    raw_ver, raw_caps, base_khz);

	/*
	 * Force SDHCI 2.00 register model, PIO only (SDHC_FLAG_USE_DMA left
	 * clear), 3.3 V only, and Default Speed (<= 24 MHz, matching Cascadia's
	 * K93 max-frequency = 25 MHz) by clearing SDHC_HIGH_SPEED_SUPP.
	 */
	sc->sc_base.sc_flags =
	    SDHC_FLAG_FORCE_V2 |
	    SDHC_FLAG_NO_1_8_V |
	    SDHC_FLAG_NO_HS_BIT |
	    SDHC_FLAG_SINGLE_POWER_WRITE |
	    SDHC_FLAG_HOSTCAPS |
	    SDHC_FLAG_NO_CLKBASE;
	sc->sc_base.sc_caps = raw_caps & ~SDHC_HIGH_SPEED_SUPP;
	sc->sc_base.sc_caps2 = 0;
	sc->sc_base.sc_clkbase = base_khz;
	sc->sc_base.sc_vendor_card_detect = apple_a5_sdhc_card_detect;
	sc->sc_base.sc_vendor_data_reset = apple_a5_sdhc_data_reset;

	/* Never attach a bus whose card cannot answer; see above. */
	if (!apple_a5_sdhc_card_probe(sc, base_khz)) {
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
