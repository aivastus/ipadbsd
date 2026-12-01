/* $NetBSD$ */

/*-
 * Clock bring-up for Apple A5.
 *
 * The clock hardware is the AIC1's own: a 64-bit 24 MHz timebase and a
 * per-CPU one-shot countdown, both driven by the Apple AIC driver in
 * apple_intc.c (which also dispatches the type 7 timer event).
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/cpu.h>
#include <sys/device.h>
#include <sys/kernel.h>

void	apple_intc_timer_init(void);

void
cpu_initclocks(void)
{

	apple_intc_timer_init();
}

void
setstatclockrate(int newhz)
{
}
