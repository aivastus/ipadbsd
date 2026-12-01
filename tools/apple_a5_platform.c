/* $NetBSD$ */

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * Platform glue for Apple A5 (S5L8940X) SoCs: iPad 2 (K93AP/K94AP).
 *
 * Bring-up milestone 1.  Deliberately assumes nothing that the A5 does
 * not have: no PSCI, no ARM generic timer, no AIC driver yet.  The
 * console is the polled s5l UART that iBoot leaves configured, mapped
 * through the standard FDT devmap window, and delay() is a calibrated
 * placeholder until the 24 MHz counter at 0x3f103020 gets a driver.
 */

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/cpu.h>
#include <sys/device.h>
#include <sys/systm.h>
#include <sys/termios.h>
#include <sys/time.h>
#include <sys/timevar.h>

#include <dev/clock_subr.h>
#include <dev/fdt/fdtvar.h>
#include <dev/ofw/openfirm.h>
#include <sys/rndsource.h>
#include <arm/fdt/arm_fdtvar.h>

#include <uvm/uvm_extern.h>

#include <machine/bootconfig.h>
#include <machine/pmap.h>

#include <arm/cpufunc.h>

#include <libfdt.h>

#include <arch/evbarm/fdt/platform.h>

#include <arm/apple/apple_a5_pmu.h>

extern struct arm32_bus_dma_tag arm_generic_dma_tag;
extern struct bus_space arm_generic_bs_tag;

/* A5 UARTs run from the fixed 24 MHz reference. */
#define	APPLE_A5_UART_FREQ	24000000

/*
 * I2C0 and the Dialog D1946 PMU.  iBoot leaves both configured; the PMU's
 * battery-backed seconds counter is at 0x5d..0x60.  The controller is
 * mapped in its own 1 MB devmap slot above the console UART.
 */
#define	APPLE_A5_I2C_PA		0x33200000
#define	APPLE_A5_I2C_VA		(KERNEL_IO_VBASE + L1_S_SIZE)
#define	APPLE_A5_PMU_ADDR	0x3c
#define	APPLE_A5_PMU_RTC_REG	0x5d
#define	APPLE_A5_PMU_CHG_REG	0x3d
#define	APPLE_A5_PMU_CHG_500MA	0x22
#define	APPLE_A5_PMU_WIFI_REG	0x64
#define	APPLE_A5_PMU_WIFI_ON	0x02

/*
 * A5 watchdog.  The 24 MHz counter at 0x3f103020 is the SoC's reset timer;
 * it has no usable interrupt, so it is used for reset and as a sysmon
 * watchdog.  PMGR (0x3f100000) is mapped in a third devmap slot and the
 * watchdog register bank sits at offset +0x3020 inside it.
 */
#define	APPLE_A5_WDT_PA		0x3f100000
#define	APPLE_A5_WDT_VA		(KERNEL_IO_VBASE + 2 * L1_S_SIZE)
#define	APPLE_A5_WDT_OFF	0x3020
#define	APPLE_A5_WDT_HZ		24000000
#define	APPLE_A5_WDT_CTL	(APPLE_A5_WDT_OFF + 0x0c)
#define	APPLE_A5_WDT_LOAD	(APPLE_A5_WDT_OFF + 0x04)
#define	APPLE_A5_WDT_CLR	(APPLE_A5_WDT_OFF + 0x00)
#define	APPLE_A5_WDT_INT	(APPLE_A5_WDT_OFF + 0x08)
#define	APPLE_A5_WDT_ENABLE	4

#define	A5_I2C_MTXFIFO		0x00
#define	A5_I2C_MRXFIFO		0x04
#define	A5_I2C_RESET		0x10
#define	A5_I2C_SMSTA		0x14
#define	A5_I2C_IRQMASK		0x18
#define	A5_I2C_CTL		0x1c
#define	A5_I2C_FILTER		0x38

#define	A5_I2C_MTXFIFO_READ	0x00000400
#define	A5_I2C_MTXFIFO_STOP	0x00000200
#define	A5_I2C_MTXFIFO_START	0x00000100
#define	A5_I2C_MRXFIFO_EMPTY	0x00000100
#define	A5_I2C_SMSTA_XEN	0x08000000
#define	A5_I2C_SMSTA_ERROR	0x00800040
#define	A5_I2C_SMSTA_MTN	0x00200000
#define	A5_I2C_RESET_BIT	0x80000000
#define	A5_I2C_CTL_ENABLE	0x00000100
#define	A5_I2C_CTL_BITS		0x00000600
#define	A5_I2C_FILTER_DFLT	0x00000200

/* 2001-01-01 relative to the Unix epoch, for a counter in Apple time. */
#define	APPLE_EPOCH_OFFSET	978307200LL

static bool apple_a5_i2c_mapped;
static bool apple_a5_wdt_mapped;

/*
 * The A5 has no architectural timer: the A9 MPCore global timer is not
 * wired up by iBoot and the only free-running counter is the 24 MHz one
 * in the watchdog block.  Until that gets a driver, spin on a NOP loop
 * sized for the 1 GHz A9; this is a bring-up shim, not a clock.
 */
static void
apple_a5_platform_delay(u_int us)
{
	volatile u_int n = us * 250;

	while (n-- != 0)
		__asm volatile ("nop");
}

static void
apple_a5_platform_init_attach_args(struct fdt_attach_args *faa)
{
	faa->faa_bst = &arm_generic_bs_tag;
	faa->faa_dmat = &arm_generic_dma_tag;
}

static uint32_t
apple_a5_bswap32(uint32_t v)
{

	return (v >> 24) | ((v >> 8) & 0xff00) |
	    ((v << 8) & 0xff0000) | (v << 24);
}

/*
 * Set the controller up for a polled transaction.  iBoot leaves I2C0
 * configured, but resetting it here keeps a transfer that timed out from
 * leaving a byte behind in a FIFO.
 */
static int
apple_a5_i2c_begin(void)
{
	const bus_space_handle_t bsh = (bus_space_handle_t)APPLE_A5_I2C_VA;
	uint32_t v;

	if (!apple_a5_i2c_mapped)
		return ENXIO;

	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_CTL,
	    A5_I2C_CTL_ENABLE | A5_I2C_CTL_BITS | 15);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_SMSTA,
	    A5_I2C_SMSTA_XEN | A5_I2C_SMSTA_MTN | A5_I2C_SMSTA_ERROR);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_IRQMASK, 0);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_RESET,
	    A5_I2C_RESET_BIT);
	apple_a5_platform_delay(10);
	v = bus_space_read_4(&arm_generic_bs_tag, bsh, A5_I2C_FILTER);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_FILTER,
	    v | A5_I2C_FILTER_DFLT);

	return 0;
}

/*
 * Read up to four bytes from a D1946 register.  This follows iBoot's
 * combined write-address/read-data sequence: the controller keeps the bus
 * after the register address and the read continues on a repeated start.
 */
static int
apple_a5_pmu_read_reg(uint8_t reg, uint8_t *bytes, int len)
{
	const bus_space_handle_t bsh = (bus_space_handle_t)APPLE_A5_I2C_VA;
	uint32_t v;
	int error, i, timeout;

	KASSERT(len > 0 && len <= 4);

	error = apple_a5_i2c_begin();
	if (error != 0)
		return error;

	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO,
	    A5_I2C_MTXFIFO_START | (APPLE_A5_PMU_ADDR << 1));
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO, reg);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO,
	    A5_I2C_MTXFIFO_START | (APPLE_A5_PMU_ADDR << 1) | 1);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO,
	    A5_I2C_MTXFIFO_READ | A5_I2C_MTXFIFO_STOP | len);

	for (i = 0; i < len; i++) {
		for (timeout = 1000; timeout > 0; timeout--) {
			v = bus_space_read_4(&arm_generic_bs_tag, bsh,
			    A5_I2C_MRXFIFO);
			if ((v & A5_I2C_MRXFIFO_EMPTY) == 0)
				break;
			if (bus_space_read_4(&arm_generic_bs_tag, bsh,
			    A5_I2C_SMSTA) & A5_I2C_SMSTA_MTN)
				return EIO;
			apple_a5_platform_delay(10);
		}
		if (timeout == 0)
			return ETIMEDOUT;
		bytes[i] = v & 0xff;
	}

	return 0;
}

/*
 * Write one byte to a D1946 register: START with the write address, the
 * register, then the value with STOP.  The only completion state on this
 * polled path is the controller's error bit, and the three bytes take about
 * 270 us at 100 kHz, so give them 2 ms before looking.
 */
static int
apple_a5_pmu_write_reg(uint8_t reg, uint8_t value)
{
	const bus_space_handle_t bsh = (bus_space_handle_t)APPLE_A5_I2C_VA;
	int error;

	error = apple_a5_i2c_begin();
	if (error != 0)
		return error;

	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO,
	    A5_I2C_MTXFIFO_START | (APPLE_A5_PMU_ADDR << 1));
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO, reg);
	bus_space_write_4(&arm_generic_bs_tag, bsh, A5_I2C_MTXFIFO,
	    A5_I2C_MTXFIFO_STOP | value);

	apple_a5_platform_delay(2000);

	return (bus_space_read_4(&arm_generic_bs_tag, bsh,
	    A5_I2C_SMSTA) & A5_I2C_SMSTA_ERROR) != 0 ? EIO : 0;
}

/* The D1946's four-byte battery-backed seconds counter. */
static int
apple_a5_pmu_read(uint32_t *value)
{
	uint8_t bytes[4];
	int error;

	error = apple_a5_pmu_read_reg(APPLE_A5_PMU_RTC_REG, bytes, 4);
	if (error != 0)
		return error;

	*value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
	    ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
	return 0;
}

/*
 * The Dialog D1946 PMU occasionally drops a write to a GPIO config register
 * (seen on 0x64 REG_ON in ~40% of power cycles on K93/K94).  Retry the write
 * until a read-back confirms the target bits stuck.
 */
static int
apple_a5_pmu_write_verify(uint8_t reg, uint8_t val, uint8_t mask,
    uint8_t *afterp)
{
	uint8_t cur = 0xff;
	int error, tries;

	if (afterp != NULL)
		*afterp = 0xff;

	for (tries = 0; tries < 8; tries++) {
		error = apple_a5_pmu_write_reg(reg, val);
		if (error != 0)
			return error;
		apple_a5_platform_delay(2000);
		error = apple_a5_pmu_read_reg(reg, &cur, 1);
		if (error != 0)
			return error;
		if ((cur & mask) == (val & mask)) {
			if (afterp != NULL)
				*afterp = cur;
			return 0;
		}
	}
	if (afterp != NULL)
		*afterp = cur;
	return EIO;
}

/*
 * The BCM4329's REG_ON is PMU GPIO 3: register 0x64, bit 1, high to run.
 * Always ensure REG_ON stays low for at least 50 ms before raising it
 * (matching Linux's mmc-pwrseq-simple) so a chip left running iOS firmware
 * or just powered down resets cleanly into its SDIO boot ROM before CMD5.
 */
int
apple_a5_pmu_wifi_power(void)
{
	uint8_t before, low, after = 0xff;
	int error;

	error = apple_a5_pmu_read_reg(APPLE_A5_PMU_WIFI_REG, &before, 1);
	if (error != 0) {
		aprint_verbose("apple_a5: PMU 0x%02x unreadable (%d)\n",
		    APPLE_A5_PMU_WIFI_REG, error);
		return error;
	}

	if ((before & APPLE_A5_PMU_WIFI_ON) != 0) {
		low = before & ~APPLE_A5_PMU_WIFI_ON;
		error = apple_a5_pmu_write_verify(APPLE_A5_PMU_WIFI_REG,
		    low, APPLE_A5_PMU_WIFI_ON, &low);
		if (error != 0) {
			aprint_normal("apple_a5: PMU 0x%02x REG_ON drop "
			    "failed (%d, got %#04x)\n",
			    APPLE_A5_PMU_WIFI_REG, error, low);
			return error;
		}
	} else {
		low = before;
	}
	apple_a5_platform_delay(50000);

	error = apple_a5_pmu_write_verify(APPLE_A5_PMU_WIFI_REG,
	    low | APPLE_A5_PMU_WIFI_ON, APPLE_A5_PMU_WIFI_ON, &after);
	if (error != 0) {
		aprint_normal("apple_a5: PMU 0x%02x REG_ON raise failed "
		    "(%d, got %#04x)\n",
		    APPLE_A5_PMU_WIFI_REG, error, after);
		return error;
	}

	aprint_normal("apple_a5: PMU 0x%02x REG_ON %#04x -> %#04x -> %#04x\n",
	    APPLE_A5_PMU_WIFI_REG, before, low, after);

	return 0;
}

/*
 * Arm the charger.  iBEC hands over with the D1946's USB input limit at
 * 0x02, about 100 mA, while a tethered iPad 2 draws 500-750 mA, so a long
 * run drains even while plugged in.  The encoding is 12.5 mA per step from
 * 75 mA: code = (8 * mA - 600) / 100, which makes 500 mA 0x22.  500 mA is
 * what a USB host port guarantees; a larger source needs the charger
 * detection iBEC runs on the PMU's ADC, which this does not attempt.
 */
static void
apple_a5_pmu_arm_charger(void)
{
	uint8_t before, after;
	int error;

	error = apple_a5_pmu_read_reg(APPLE_A5_PMU_CHG_REG, &before, 1);
	if (error != 0) {
		aprint_verbose("apple_a5: PMU charger unreadable (%d)\n", error);
		return;
	}
	if (before >= APPLE_A5_PMU_CHG_500MA) {
		aprint_verbose("apple_a5: PMU USB input limit already %#x\n",
		    before);
		return;
	}

	error = apple_a5_pmu_write_reg(APPLE_A5_PMU_CHG_REG,
	    APPLE_A5_PMU_CHG_500MA);
	if (error != 0) {
		aprint_error("apple_a5: PMU USB input limit write failed (%d)\n",
		    error);
		return;
	}

	if (apple_a5_pmu_read_reg(APPLE_A5_PMU_CHG_REG, &after, 1) != 0)
		after = 0xff;
	aprint_normal(
	    "apple_a5: PMU USB input limit %#x -> %#x (500 mA)\n",
	    before, after);
}

/*
 * The counter's byte order and epoch are not documented.  Compare the
 * plausible interpretations with the payload time and accept only one
 * within ten years; a dead battery or a failed read then falls back to
 * the synthetic clock instead of putting the date decades out.
 */
static bool
apple_a5_pmu_time(uint32_t raw, time_t hint, time_t *result)
{
	const int64_t swapped = apple_a5_bswap32(raw);
	const int64_t candidates[4] = {
		raw, swapped, raw + APPLE_EPOCH_OFFSET,
		swapped + APPLE_EPOCH_OFFSET
	};
	const int64_t limit = 10LL * 365 * 24 * 60 * 60;
	int64_t best = 0;
	uint64_t best_delta = UINT64_MAX;
	int i;

	for (i = 0; i < 4; i++) {
		int64_t delta = candidates[i] - (int64_t)hint;

		if (delta < 0)
			delta = -delta;
		if ((uint64_t)delta < best_delta) {
			best_delta = delta;
			best = candidates[i];
		}
	}
	if (best_delta > (uint64_t)limit)
		return false;
	if (best <= 0)
		return false;

	*result = (time_t)best;
	return true;
}

/*
 * Prefer the PMU's battery-backed clock.  The payload timestamp in
 * /chosen still provides the fallback, and lets us reject a dead RTC.
 */
static time_t apple_a5_todr_base;
static struct timespec apple_a5_todr_attach;
static struct todr_chip_handle apple_a5_todr;

static int
apple_a5_todr_gettime(todr_chip_handle_t ch, struct timeval *tv)
{
	struct timespec now;

	getnanouptime(&now);
	tv->tv_sec = apple_a5_todr_base +
	    (now.tv_sec - apple_a5_todr_attach.tv_sec);
	tv->tv_usec = now.tv_nsec / 1000;

	return 0;
}

static int
apple_a5_todr_settime(todr_chip_handle_t ch, struct timeval *tv)
{
	struct timespec now;

	getnanouptime(&now);
	apple_a5_todr_base = tv->tv_sec -
	    (now.tv_sec - apple_a5_todr_attach.tv_sec);

	return 0;
}

static void
apple_a5_bootinfo(void)
{
	const int chosen = OF_finddevice("/chosen");
	const void *seed;
	uint64_t boottime;
	uint32_t rtc;
	time_t pmutime;
	int len;

	if (chosen < 0)
		return;

	seed = fdtbus_get_prop(chosen, "rng-seed", &len);
	if (seed != NULL && len > 0)
		rnd_add_data(NULL, seed, len, len * NBBY);

	if (of_getprop_uint64(chosen, "netbsd,boottime", &boottime) != 0)
		return;

	if (apple_a5_pmu_read(&rtc) == 0 &&
	    apple_a5_pmu_time(rtc, (time_t)boottime, &pmutime))
		apple_a5_todr_base = pmutime;
	else
		apple_a5_todr_base = (time_t)boottime;
	getnanouptime(&apple_a5_todr_attach);
	apple_a5_todr.cookie = NULL;
	apple_a5_todr.todr_gettime = apple_a5_todr_gettime;
	apple_a5_todr.todr_settime = apple_a5_todr_settime;
	todr_attach(&apple_a5_todr);
}

static void
apple_a5_bootstrap(void)
{

	apple_a5_pmu_arm_charger();
	apple_a5_bootinfo();
	arm_fdt_cpu_bootstrap();
}

static const struct pmap_devmap *
apple_a5_platform_devmap(void)
{
	static const struct pmap_devmap devmap_empty[] = {
		DEVMAP_ENTRY_END
	};
	static struct pmap_devmap devmap[] = {
		DEVMAP_ENTRY(KERNEL_IO_VBASE, 0, PAGE_SIZE),
		DEVMAP_ENTRY(APPLE_A5_I2C_VA, APPLE_A5_I2C_PA, PAGE_SIZE),
		DEVMAP_ENTRY(APPLE_A5_WDT_VA, APPLE_A5_WDT_PA, 0x4000),
		DEVMAP_ENTRY_END
	};
	bus_addr_t uart_base;
	const int phandle = fdtbus_get_stdout_phandle();

	if (phandle <= 0)
		return devmap_empty;
	if (fdtbus_get_reg(phandle, 0, &uart_base, NULL) != 0)
		return devmap_empty;

	devmap[0].pd_pa = DEVMAP_ALIGN(uart_base);
	apple_a5_i2c_mapped = true;
	apple_a5_wdt_mapped = true;

	return devmap;
}

static u_int
apple_a5_platform_uart_freq(void)
{

	return APPLE_A5_UART_FREQ;
}

/*
 * Arm the A5 watchdog for a one-second reset and wait.  The register sequence
 * follows the A5 loader/probe: disable, clear, reload, then enable.
 */
static void
apple_a5_platform_reset(void)
{
	const bus_space_handle_t bsh = (bus_space_handle_t)APPLE_A5_WDT_VA;
	uint32_t cur = UINT32_MAX, bite;
	int i;

	if (!apple_a5_wdt_mapped) {
		aprint_error("apple_a5: watchdog not mapped; reset unavailable\n");
		for (;;)
			__asm volatile("wfi");
	}

	bus_space_write_4(&arm_generic_bs_tag, bsh, APPLE_A5_WDT_CTL, 0);
	__asm volatile("dsb" ::: "memory");
	for (i = 0; i < 16; i++) {
		bus_space_write_4(&arm_generic_bs_tag, bsh, APPLE_A5_WDT_CLR, 0);
		__asm volatile("dsb" ::: "memory");
		cur = bus_space_read_4(&arm_generic_bs_tag, bsh,
		    APPLE_A5_WDT_CLR);
		if (UINT32_MAX - cur >= APPLE_A5_WDT_HZ)
			break;
	}
	bite = (UINT32_MAX - cur < APPLE_A5_WDT_HZ) ?
	    (cur + (APPLE_A5_WDT_HZ / 1000)) : (cur + APPLE_A5_WDT_HZ);
	bus_space_write_4(&arm_generic_bs_tag, bsh, APPLE_A5_WDT_LOAD, bite);
	bus_space_write_4(&arm_generic_bs_tag, bsh, APPLE_A5_WDT_INT, 0);
	__asm volatile("dsb" ::: "memory");
	bus_space_write_4(&arm_generic_bs_tag, bsh, APPLE_A5_WDT_CTL,
	    APPLE_A5_WDT_ENABLE);
	__asm volatile("dsb" ::: "memory");
	(void)bus_space_read_4(&arm_generic_bs_tag, bsh, APPLE_A5_WDT_CTL);

	for (;;)
		__asm volatile("wfi");
}

static const struct arm_platform apple_a5_platform = {
	.ap_devmap = apple_a5_platform_devmap,
	.ap_bootstrap = apple_a5_bootstrap,
	.ap_init_attach_args = apple_a5_platform_init_attach_args,
	.ap_reset = apple_a5_platform_reset,
	.ap_delay = apple_a5_platform_delay,
	.ap_uart_freq = apple_a5_platform_uart_freq,
};

ARM_PLATFORM(apple_a5, "apple,s5l8940x", &apple_a5_platform);
