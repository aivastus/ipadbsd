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

#include <arm/cpufunc.h>

#include <libfdt.h>

#include <arch/evbarm/fdt/platform.h>

extern struct arm32_bus_dma_tag arm_generic_dma_tag;
extern struct bus_space arm_generic_bs_tag;

/* A5 UARTs run from the fixed 24 MHz reference. */
#define	APPLE_A5_UART_FREQ	24000000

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

/*
 * iBoot does not describe a TOD clock for the A5.  Until the PMU RTC
 * driver exists, the payload supplies the build/boot time in /chosen and
 * this todr advances it with the monotonic clock.  It is a stopgap, not
 * a replacement for the battery-backed clock.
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
	int len;

	if (chosen < 0)
		return;

	seed = fdtbus_get_prop(chosen, "rng-seed", &len);
	if (seed != NULL && len > 0)
		rnd_add_data(NULL, seed, len, len * NBBY);

	if (of_getprop_uint64(chosen, "netbsd,boottime", &boottime) != 0)
		return;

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

	apple_a5_bootinfo();
	arm_fdt_cpu_bootstrap();
}

static const struct pmap_devmap *
apple_a5_platform_devmap(void)
{
	static const struct pmap_devmap devmap_empty[] = {
		DEVMAP_ENTRY_END
	};
	static struct pmap_devmap devmap_uart[] = {
		DEVMAP_ENTRY(KERNEL_IO_VBASE, 0, PAGE_SIZE),
		DEVMAP_ENTRY_END
	};
	bus_addr_t uart_base;
	const int phandle = fdtbus_get_stdout_phandle();

	if (phandle <= 0)
		return devmap_empty;
	if (fdtbus_get_reg(phandle, 0, &uart_base, NULL) != 0)
		return devmap_empty;

	devmap_uart[0].pd_pa = DEVMAP_ALIGN(uart_base);

	return devmap_uart;
}

static u_int
apple_a5_platform_uart_freq(void)
{

	return APPLE_A5_UART_FREQ;
}

/*
 * No reset yet: the A5 reboots by arming the watchdog at 0x3f103020,
 * which needs the register layout confirmed on hardware first.
 */
static void
apple_a5_platform_reset(void)
{

	aprint_normal("apple_a5: reset not implemented\n");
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
