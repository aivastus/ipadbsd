/* $NetBSD: apple_intc.c,v 1.9 2022/06/28 10:42:22 jmcneill Exp $ */

/*-
 * Copyright (c) 2021 Jared McNeill <jmcneill@invisible.ca>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "opt_ddb.h"
#include "opt_multiprocessor.h"

#define	_INTR_PRIVATE

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD: apple_intc.c,v 1.9 2022/06/28 10:42:22 jmcneill Exp $");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/intr.h>
#include <sys/kernel.h>
#include <sys/lwp.h>
#include <sys/systm.h>
#include <sys/cpu.h>
#include <sys/kmem.h>
#include <sys/atomic.h>
#include <sys/timetc.h>

#include <dev/fdt/fdtvar.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <arm/cpu.h>
#include <arm/cpufunc.h>
#include <arm/armreg.h>
#include <arm/locore.h>
#include <arm/pic/picvar.h>
#include <arm/fdt/arm_fdtvar.h>

/*
 * AIC registers
 */
#define	AIC_INFO		0x0004
#define	 AIC_INFO_NIRQ		__BITS(15,0)
#define	AIC_WHOAMI		0x2000
#define	AIC_EVENT		0x2004
#define	 AIC_EVENT_TYPE		__BITS(31,16)
#define	  AIC_EVENT_TYPE_NONE	0
#define	  AIC_EVENT_TYPE_IRQ	1
#define	  AIC_EVENT_TYPE_IPI	4
#define	 AIC_EVENT_DATA		__BITS(15,0)
#define	 AIC_EVENT_IPI_OTHER	1
#define	AIC_IPI_SEND		0x2008
#define	AIC_IPI_ACK		0x200c
#define	AIC_IPI_MASK_CLR	0x2028
#define	AIC_IPI_OTHER		__BIT(0)
#define	AIC_AFFINITY(irqno)	(0x3000 + (irqno) * 4)
#define	AIC_SW_SET(irqno)	(0x4000 + (irqno) / 32 * 4)
#define	AIC_SW_CLR(irqno)	(0x4080 + (irqno) / 32 * 4)
#define	AIC_MASK_SET(irqno)	(0x4100 + (irqno) / 32 * 4)
#define	AIC_MASK_CLR(irqno)	(0x4180 + (irqno) / 32 * 4)
#define	 AIC_MASK_BIT(irqno)	__BIT((irqno) & 0x1f)

#ifndef __aarch64__
/*
 * Apple AIC1 (32-bit S5L8940X / A5):
 *
 * - AIC_CONFIG (+0x0010) must have IMPL bits (0xe0000000) and ENABLE (bit 0)
 *   set for the controller to assert CPU nIRQ.
 * - The 0x2000 alias window reads zero for both EVENT and the local timer;
 *   per-CPU local registers live at 0x5000 + (cpu << 7):
 *     +0x04  EVENT
 *     +0x0c  IPI_ACK
 *     +0x10  TMR_CTL (init 0x0e, bit 0 enables countdown)
 *     +0x14  TMR_COUNT (24 MHz one-shot countdown)
 *     +0x18  TMR_ACK (write 1 to clear)
 *     +0x1c  LOCAL_MASK_SET (bit 1 = timer)
 *     +0x20  LOCAL_MASK_CLR (bit 1 = timer; must be cleared for type-7 events)
 *     +0x24  IPI_MASK_SET
 *     +0x28  IPI_MASK_CLR
 * - Reading EVENT auto-masks the delivered HW line; MASK_CLR re-enables it
 *   after handling without writing SW_SET (which software-triggers on AIC1).
 */
#define	AIC_CONFIG			0x0010
#define	 AIC_CONFIG_ENABLE		__BIT(0)
#define	 AIC_CONFIG_IMPL		0xe0000000U
#define	AIC_IPI_MASK_SET		0x2024
#define	AIC_IPI_SELF			__BIT(31)

#define	AIC_CPU_WINDOW(cpu)		(0x5000 + ((cpu) << 7))
#define	AIC_CPU_EVENT(cpu)		(AIC_CPU_WINDOW(cpu) + 0x04)
#define	AIC_CPU_IPI_ACK(cpu)		(AIC_CPU_WINDOW(cpu) + 0x0c)
#define	AIC_CPU_TMR_CTL(cpu)		(AIC_CPU_WINDOW(cpu) + 0x10)
#define	AIC_CPU_TMR_COUNT(cpu)		(AIC_CPU_WINDOW(cpu) + 0x14)
#define	AIC_CPU_TMR_ACK(cpu)		(AIC_CPU_WINDOW(cpu) + 0x18)
#define	AIC_CPU_LOCAL_MASK_SET(cpu)	(AIC_CPU_WINDOW(cpu) + 0x1c)
#define	AIC_CPU_LOCAL_MASK_CLR(cpu)	(AIC_CPU_WINDOW(cpu) + 0x20)
#define	AIC_CPU_IPI_MASK_SET(cpu)	(AIC_CPU_WINDOW(cpu) + 0x24)
#define	AIC_CPU_IPI_MASK_CLR(cpu)	(AIC_CPU_WINDOW(cpu) + 0x28)

#define	AIC_TMR_LO			0x0020
#define	AIC_TMR_HI			0x0028
#define	AIC_EVENT_TYPE_TIMER		7
#define	AIC_EVENT_NUM_TIMER		1
#define	AIC_TMR_CTL_ENABLE		__BIT(0)
#define	AIC_TMR_CTL_IBOOT		0x0eU
#define	AIC_LOCAL_TIMER			__BIT(1)
#define	AIC_TMR_HZ			24000000
#define	AIC_MAX_IRQ			1024
#define	AIC_FALLBACK_NIRQ		192
#define	AIC_A5_NCPUS			2
#define	AIC_IRQ_LOOP_LIMIT		256
#endif

#ifdef __aarch64__
#define	APPLE_AIC_INTR_MASK	(DAIF_I | DAIF_F)
#else
#define	APPLE_AIC_INTR_MASK	(I32_bit)
#endif

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "aic,1" },
	{ .compat = "apple,aic" },
	DEVICE_COMPAT_EOL
};

struct apple_intc_softc;

struct apple_intc_percpu {
	struct apple_intc_softc *pc_sc;
	u_int pc_cpuid;
	u_int pc_ipimask;

	struct pic_softc pc_pic;
};

#define	LOCALPIC_SOURCE_TIMER	0
#define	LOCALPIC_SOURCE_IPI	1

struct apple_intc_softc {
	device_t sc_dev;		/* device handle */
	bus_space_tag_t sc_bst;		/* mmio tag */
	bus_space_handle_t sc_bsh;	/* mmio handle */
	u_int sc_nirq;			/* number of supported IRQs */
	u_int *sc_cpuid;		/* map of cpu index to AIC CPU ID */
	struct apple_intc_percpu *sc_pc; /* per-CPU data for timer and IPIs */
#ifndef __aarch64__
	bool sc_timer_started;		/* local timer established and live */
#endif

	struct pic_softc sc_pic;
};

static struct apple_intc_softc *intc_softc;

#define	PICTOSOFTC(pic) container_of(pic, struct apple_intc_softc, sc_pic)
#define	PICTOPERCPU(pic) container_of(pic, struct apple_intc_percpu, pc_pic)

#define	AIC_READ(sc, reg) \
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define	AIC_WRITE(sc, reg, val) \
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))

#ifndef __aarch64__
static u_int	apple_intc_counts_per_hz;
static void	apple_intc_timer_disarm(struct apple_intc_softc *, u_int);
static void	apple_intc_timer_arm_delta(struct apple_intc_softc *, u_int,
		    uint32_t);
static int	apple_intc_timer_intr(void *);
void		apple_intc_timer_init(void);
#endif

static void
apple_intc_unblock_irqs(struct pic_softc *pic, size_t irqbase, uint32_t mask)
{
	struct apple_intc_softc * const sc = PICTOSOFTC(pic);

#ifdef __aarch64__
	AIC_WRITE(sc, AIC_SW_SET(irqbase), mask);
#endif
	AIC_WRITE(sc, AIC_MASK_CLR(irqbase), mask);
}

static void
apple_intc_block_irqs(struct pic_softc *pic, size_t irqbase, uint32_t mask)
{
#ifndef __aarch64__
	struct apple_intc_softc * const sc = PICTOSOFTC(pic);

	AIC_WRITE(sc, AIC_MASK_SET(irqbase), mask);
#endif
}

static void
apple_intc_establish_irq(struct pic_softc *pic, struct intrsource *is)
{
	struct apple_intc_softc * const sc = PICTOSOFTC(pic);

	KASSERT(is->is_type == IST_LEVEL);

	/* Route to primary PE by default */
	AIC_WRITE(sc, AIC_AFFINITY(is->is_irq), __BIT(0));
	AIC_WRITE(sc, AIC_MASK_CLR(is->is_irq),
	    AIC_MASK_BIT(is->is_irq));
}

static void
apple_intc_set_priority(struct pic_softc *pic, int ipl)
{
	curcpu()->ci_cpl = ipl;
}

static void
apple_intc_cpu_init(struct pic_softc *pic, struct cpu_info *ci)
{
	struct apple_intc_softc * const sc = PICTOSOFTC(pic);
	const u_int cpuno = cpu_index(ci);

#ifndef __aarch64__
	KASSERT(cpuno < AIC_A5_NCPUS);
	sc->sc_cpuid[cpuno] = cpuno;
	AIC_WRITE(sc, AIC_CPU_IPI_ACK(cpuno), AIC_IPI_SELF | AIC_IPI_OTHER);
	AIC_WRITE(sc, AIC_CPU_IPI_MASK_CLR(cpuno), ~0U);
	if (cpuno == 0) {
		AIC_WRITE(sc, AIC_IPI_ACK, AIC_IPI_SELF | AIC_IPI_OTHER);
		AIC_WRITE(sc, AIC_IPI_MASK_CLR, AIC_IPI_SELF | AIC_IPI_OTHER);
	} else if (atomic_load_acquire(&sc->sc_timer_started)) {
		AIC_WRITE(sc, AIC_CPU_TMR_CTL(cpuno), AIC_TMR_CTL_IBOOT);
		apple_intc_timer_arm_delta(sc, cpuno, apple_intc_counts_per_hz);
	} else {
		apple_intc_timer_disarm(sc, cpuno);
	}
	dsb(sy);
#else
	sc->sc_cpuid[cpuno] = AIC_READ(sc, AIC_WHOAMI);
#endif
}

static const struct pic_ops apple_intc_picops = {
	.pic_unblock_irqs = apple_intc_unblock_irqs,
	.pic_block_irqs = apple_intc_block_irqs,
	.pic_establish_irq = apple_intc_establish_irq,
	.pic_set_priority = apple_intc_set_priority,
#ifdef MULTIPROCESSOR
	.pic_cpu_init = apple_intc_cpu_init,
#endif
};

static void
apple_intc_local_unblock_irqs(struct pic_softc *pic, size_t irqbase,
    uint32_t mask)
{
	KASSERT(irqbase == 0);

	if ((mask & __BIT(LOCALPIC_SOURCE_TIMER)) != 0) {
#ifdef __aarch64__
		gtmr_cntv_ctl_write(gtmr_cntv_ctl_read() & ~CNTCTL_IMASK);
		isb();
#else
		struct apple_intc_percpu * const pc = PICTOPERCPU(pic);
		struct apple_intc_softc * const sc = pc->pc_sc;

		if (!sc->sc_timer_started)
			return;
		/*
		 * If a timer interrupt arrived at >= IPL_CLOCK and was
		 * deferred by pic_dispatch(is, NULL) during splx(), the
		 * one-shot countdown is still disarmed.  Re-arm a minimal
		 * shot so hardware immediately delivers an IRQ with a real
		 * clockframe.
		 */
		if ((AIC_READ(sc, AIC_CPU_TMR_CTL(pc->pc_cpuid)) &
		    AIC_TMR_CTL_ENABLE) == 0) {
			apple_intc_timer_arm_delta(sc, pc->pc_cpuid, 16);
		} else {
			AIC_WRITE(sc, AIC_CPU_LOCAL_MASK_CLR(pc->pc_cpuid),
			    AIC_LOCAL_TIMER);
			dsb(sy);
		}
#endif
	}
}

static void
apple_intc_local_block_irqs(struct pic_softc *pic, size_t irqbase,
    uint32_t mask)
{
	KASSERT(irqbase == 0);

	if ((mask & __BIT(LOCALPIC_SOURCE_TIMER)) != 0) {
#ifdef __aarch64__
		gtmr_cntv_ctl_write(gtmr_cntv_ctl_read() | CNTCTL_IMASK);
		isb();
#else
		struct apple_intc_percpu * const pc = PICTOPERCPU(pic);
		struct apple_intc_softc * const sc = pc->pc_sc;

		AIC_WRITE(sc, AIC_CPU_LOCAL_MASK_SET(pc->pc_cpuid),
		    AIC_LOCAL_TIMER);
		dsb(sy);
#endif
	}
}

static void
apple_intc_local_establish_irq(struct pic_softc *pic, struct intrsource *is)
{
}

#ifdef MULTIPROCESSOR
static void
apple_intc_local_ipi_send(struct pic_softc *pic, const kcpuset_t *kcp, u_long ipi)
{
	struct apple_intc_percpu * const pc = PICTOPERCPU(pic);
	struct apple_intc_softc * const sc = pc->pc_sc;
	const u_int target = sc->sc_cpuid[pc->pc_cpuid];

	membar_release();
	atomic_or_32(&pc->pc_ipimask, __BIT(ipi));
#ifndef __aarch64__
	dsb(sy);
	const u_int self = sc->sc_cpuid[cpu_index(curcpu())];
	AIC_WRITE(sc, AIC_IPI_SEND,
	    target == self ? AIC_IPI_SELF : __BIT(target));
	dsb(sy);
	__asm volatile("sev" ::: "memory");
#else
	AIC_WRITE(sc, AIC_IPI_SEND, __BIT(target));
#endif
}
#endif /* MULTIPROCESSOR */

static const struct pic_ops apple_intc_localpicops = {
	.pic_unblock_irqs = apple_intc_local_unblock_irqs,
	.pic_block_irqs = apple_intc_local_block_irqs,
	.pic_establish_irq = apple_intc_local_establish_irq,
#ifdef MULTIPROCESSOR
	.pic_ipi_send = apple_intc_local_ipi_send,
#endif
};

static void *
apple_intc_fdt_establish(device_t dev, u_int *specifier, int ipl, int flags,
    int (*func)(void *), void *arg, const char *xname)
{
	struct apple_intc_softc * const sc = device_private(dev);

	/* 1st cell is the interrupt type (0=IRQ, 1=FIQ) */
	const u_int type = be32toh(specifier[0]);
	/* 2nd cell is the interrupt number */
	const u_int intno = be32toh(specifier[1]);
	/* 3rd cell is the interrupt flags */

	const u_int mpsafe = (flags & FDT_INTR_MPSAFE) ? IST_MPSAFE : 0;

	if (type == 0)
		return intr_establish_xname(intno, ipl, IST_LEVEL | mpsafe,
		    func, arg, xname);

	/* iterate over CPUs for LOCALPIC_SOURCE_TIMER */
	CPU_INFO_ITERATOR cii;
	struct cpu_info *ci;
	void *ih = NULL;
	for (CPU_INFO_FOREACH(cii, ci)) {
		const cpuid_t cpuno = cpu_index(ci);
		struct apple_intc_percpu * const pc = &sc->sc_pc[cpuno];
		struct pic_softc * const pic = &pc->pc_pic;
		const int irq = pic->pic_irqbase + LOCALPIC_SOURCE_TIMER;

		void *ihn = intr_establish_xname(irq, ipl, IST_LEVEL | mpsafe,
		    func, arg, xname);
		if (cpuno == 0)
			ih = ihn;
	}
	return ih;
}

static void
apple_intc_fdt_disestablish(device_t dev, void *ih)
{
	intr_disestablish(ih);
}

static bool
apple_intc_fdt_intrstr(device_t dev, u_int *specifier, char *buf, size_t buflen)
{
	if (!specifier)
		return false;

	/* 1st cell is the interrupt type (0=IRQ, 1=FIQ) */
	const u_int type = be32toh(specifier[0]);
	/* 2nd cell is the interrupt number */
	const u_int intno = be32toh(specifier[1]);

	snprintf(buf, buflen, "%s %u", type == 0 ? "irq" : "fiq", intno);

	return true;
}

static const struct fdtbus_interrupt_controller_func apple_intc_fdt_funcs = {
	.establish = apple_intc_fdt_establish,
	.disestablish = apple_intc_fdt_disestablish,
	.intrstr = apple_intc_fdt_intrstr,
};

static void
apple_intc_mark_pending(struct pic_softc *pic, u_int intno)
{
	const int base = intno & ~0x1f;
	const uint32_t pending = __BIT(intno & 0x1f);
	pic_mark_pending_sources(pic, base, pending);
}

static void
apple_intc_irq_handler(void *frame)
{
	struct cpu_info * const ci = curcpu();
	struct apple_intc_softc * const sc = intc_softc;
	struct pic_softc *pic;
	struct intrsource *is;
	const int oldipl = ci->ci_cpl;
	uint16_t evtype, evdata;
	bus_size_t clr_reg;
	uint32_t clr_val;
#ifndef __aarch64__
	const u_int cpuno = cpu_index(ci);
	u_int iter;
#endif

	ci->ci_data.cpu_nintr++;

#ifndef __aarch64__
	for (iter = 0; iter < AIC_IRQ_LOOP_LIMIT; iter++) {
		uint32_t ev = AIC_READ(sc, AIC_CPU_EVENT(cpuno));
		if (ev == 0 && cpuno == 0)
			ev = AIC_READ(sc, AIC_EVENT);
		if (ev == 0 || ev == 0xffffffffU)
			break;
#else
	for (;;) {
		const uint32_t ev = AIC_READ(sc, AIC_EVENT);
#endif
		evtype = __SHIFTOUT(ev, AIC_EVENT_TYPE);
		evdata = __SHIFTOUT(ev, AIC_EVENT_DATA);

		dsb(sy);
		isb();

		if (evtype == AIC_EVENT_TYPE_IRQ) {
#ifndef __aarch64__
			if (evdata >= sc->sc_nirq)
				continue;
#else
			KASSERT(evdata < sc->sc_nirq);
#endif
			pic = &sc->sc_pic;
			is = pic->pic_sources[evdata];
			AIC_WRITE(sc, AIC_SW_CLR(evdata),
			    __BIT(evdata & 0x1f));
#ifndef __aarch64__
			if (is == NULL) {
				AIC_WRITE(sc, AIC_MASK_SET(evdata),
				    AIC_MASK_BIT(evdata));
				continue;
			}
#else
			KASSERT(is != NULL);
#endif
			clr_reg = AIC_MASK_CLR(evdata);
			clr_val = AIC_MASK_BIT(evdata);
		} else if (evtype == AIC_EVENT_TYPE_IPI) {
			pic = &sc->sc_pc[cpu_index(ci)].pc_pic;
			is = pic->pic_sources[LOCALPIC_SOURCE_IPI];
#ifndef __aarch64__
			if (cpuno == 0)
				AIC_WRITE(sc, AIC_IPI_ACK,
				    AIC_IPI_SELF | AIC_IPI_OTHER);
			AIC_WRITE(sc, AIC_CPU_IPI_ACK(cpuno),
			    AIC_IPI_SELF | AIC_IPI_OTHER);
			dsb(sy);
			if (is == NULL) {
				AIC_WRITE(sc, AIC_CPU_IPI_MASK_SET(cpuno), ~0U);
				continue;
			}
#else
			KASSERT(evdata == AIC_EVENT_IPI_OTHER);
			KASSERT(is != NULL);
			AIC_WRITE(sc, AIC_IPI_ACK, AIC_IPI_OTHER);
#endif
			clr_reg = 0;
			clr_val = 0;
#ifndef __aarch64__
		} else if (evtype == AIC_EVENT_TYPE_TIMER) {
			/*
			 * Validate the local event number before disarming
			 * the timer so an unexpected type-7 source cannot
			 * silently stop CPU0's clock.
			 */
			if (evdata != AIC_EVENT_NUM_TIMER) {
				if (evdata < 32) {
					AIC_WRITE(sc,
					    AIC_CPU_LOCAL_MASK_SET(cpuno),
					    __BIT(evdata));
					dsb(sy);
				}
				continue;
			}
			/*
			 * Disarm and mask before dispatching through the
			 * normal IPL/pic path so hardclock() never runs while
			 * ci_cpl >= IPL_CLOCK and an unhandled timer cannot
			 * storm.
			 */
			apple_intc_timer_disarm(sc, cpuno);
			pic = &sc->sc_pc[cpuno].pc_pic;
			is = pic->pic_sources[LOCALPIC_SOURCE_TIMER];
			if (is == NULL)
				continue;
			clr_reg = 0;
			clr_val = 0;
#endif
		} else {
			break;
		}

		if (ci->ci_cpl >= is->is_ipl) {
			apple_intc_mark_pending(pic, is->is_irq);
		} else {
			pic_set_priority(ci, is->is_ipl);
			ENABLE_INTERRUPT();
			pic_dispatch(is, frame);
			DISABLE_INTERRUPT();

			if (clr_val != 0) {
				AIC_WRITE(sc, clr_reg, clr_val);
			}
		}
	}

	if (oldipl != IPL_HIGH) {
		pic_do_pending_ints(APPLE_AIC_INTR_MASK, oldipl, frame);
	}
}

static void
apple_intc_fiq_handler(void *frame)
{
	struct cpu_info * const ci = curcpu();
	struct apple_intc_softc * const sc = intc_softc;
	struct pic_softc * const pic = &sc->sc_pc[cpu_index(ci)].pc_pic;
	const int oldipl = ci->ci_cpl;

	ci->ci_data.cpu_nintr++;

	struct intrsource * const is = pic->pic_sources[LOCALPIC_SOURCE_TIMER];
#ifndef __aarch64__
	if (is == NULL) {
		apple_intc_timer_disarm(sc, cpu_index(ci));
		return;
	}
#endif

	dsb(sy);
	isb();

	if (oldipl >= is->is_ipl) {
		apple_intc_mark_pending(pic, LOCALPIC_SOURCE_TIMER);
	} else {
		pic_set_priority(ci, is->is_ipl);
		pic_dispatch(is, frame);
	}

	if (oldipl != IPL_HIGH) {
		pic_do_pending_ints(APPLE_AIC_INTR_MASK, oldipl, frame);
	}
}

#ifdef MULTIPROCESSOR
static int
apple_intc_ipi_handler(void *priv)
{
	struct apple_intc_percpu * const pc = priv;
	struct apple_intc_softc * const sc = pc->pc_sc;
	uint32_t ipimask, bit;

#ifdef __aarch64__
	AIC_WRITE(sc, AIC_IPI_MASK_CLR, AIC_IPI_OTHER);
#endif
	for (;;) {
		ipimask = atomic_swap_32(&pc->pc_ipimask, 0);
		membar_acquire();

		while ((bit = ffs(ipimask)) > 0) {
			const u_int ipi = bit - 1;

			switch (ipi) {
			case IPI_AST:
				pic_ipi_ast(priv);
				break;
			case IPI_NOP:
				pic_ipi_nop(priv);
				break;
#ifdef __HAVE_PREEMPTION
			case IPI_KPREEMPT:
				pic_ipi_kpreempt(priv);
				break;
#endif
			case IPI_XCALL:
				pic_ipi_xcall(priv);
				break;
			case IPI_GENERIC:
				pic_ipi_generic(priv);
				break;
			case IPI_SHOOTDOWN:
				pic_ipi_shootdown(priv);
				break;
#ifdef DDB
			case IPI_DDB:
				pic_ipi_ddb(priv);
				break;
#endif
			}
			ipimask &= ~__BIT(ipi);
		}

#ifndef __aarch64__
		if (pc->pc_cpuid == 0)
			AIC_WRITE(sc, AIC_IPI_MASK_CLR,
			    AIC_IPI_SELF | AIC_IPI_OTHER);
		AIC_WRITE(sc, AIC_CPU_IPI_MASK_CLR(pc->pc_cpuid),
		    AIC_IPI_SELF | AIC_IPI_OTHER);
		dsb(sy);
		if (atomic_load_relaxed(&pc->pc_ipimask) == 0)
			break;
#else
		break;
#endif
	}

	return 1;
}
#endif /* MULTIPROCESSOR */

#ifndef __aarch64__
static u_int
apple_intc_get_timecount(struct timecounter *tc)
{
	struct apple_intc_softc * const sc = tc->tc_priv;

	return AIC_READ(sc, AIC_TMR_LO);
}

static struct timecounter apple_intc_timecounter = {
	.tc_get_timecount = apple_intc_get_timecount,
	.tc_counter_mask = ~0u,
	.tc_frequency = AIC_TMR_HZ,
	.tc_name = "apple-aic-timer",
	.tc_quality = 400,
};

static void
apple_intc_timer_disarm(struct apple_intc_softc *sc, u_int cpuno)
{
	AIC_WRITE(sc, AIC_CPU_LOCAL_MASK_SET(cpuno), AIC_LOCAL_TIMER);
	AIC_WRITE(sc, AIC_CPU_TMR_CTL(cpuno),
	    AIC_READ(sc, AIC_CPU_TMR_CTL(cpuno)) & ~AIC_TMR_CTL_ENABLE);
	AIC_WRITE(sc, AIC_CPU_TMR_ACK(cpuno), 1);
	dsb(sy);
}

static void
apple_intc_timer_arm_delta(struct apple_intc_softc *sc, u_int cpuno,
    uint32_t delta)
{
	AIC_WRITE(sc, AIC_CPU_TMR_COUNT(cpuno), 0xffffffffU);
	AIC_WRITE(sc, AIC_CPU_TMR_CTL(cpuno),
	    AIC_READ(sc, AIC_CPU_TMR_CTL(cpuno)) | AIC_TMR_CTL_ENABLE);
	AIC_WRITE(sc, AIC_CPU_TMR_ACK(cpuno), 1);
	AIC_WRITE(sc, AIC_CPU_TMR_COUNT(cpuno), delta);
	AIC_WRITE(sc, AIC_CPU_LOCAL_MASK_CLR(cpuno), AIC_LOCAL_TIMER);
	dsb(sy);
}

static int
apple_intc_timer_intr(void *frame)
{
	struct apple_intc_softc * const sc = intc_softc;
	const u_int cpuno = cpu_index(curcpu());

	apple_intc_timer_arm_delta(sc, cpuno, apple_intc_counts_per_hz);
	hardclock((struct clockframe *)frame);
	return 1;
}

static void
apple_intc_quiesce_and_enable(struct apple_intc_softc *sc)
{
	u_int i, cpu, limit;
	uint32_t cfg;

	for (i = 0; i < sc->sc_nirq; i += 32) {
		AIC_WRITE(sc, AIC_MASK_SET(i), ~0U);
		AIC_WRITE(sc, AIC_SW_CLR(i), ~0U);
	}
	for (i = 0; i < sc->sc_nirq; i++)
		AIC_WRITE(sc, AIC_AFFINITY(i), 0);

	AIC_WRITE(sc, AIC_IPI_MASK_SET, ~0U);
	AIC_WRITE(sc, AIC_IPI_ACK, AIC_IPI_SELF | AIC_IPI_OTHER);
	for (cpu = 0; cpu < AIC_A5_NCPUS; cpu++) {
		AIC_WRITE(sc, AIC_CPU_IPI_MASK_SET(cpu), ~0U);
		AIC_WRITE(sc, AIC_CPU_IPI_ACK(cpu),
		    AIC_IPI_SELF | AIC_IPI_OTHER);
		apple_intc_timer_disarm(sc, cpu);
	}

	cfg = AIC_READ(sc, AIC_CONFIG);
	cfg |= AIC_CONFIG_IMPL;
	cfg &= ~AIC_CONFIG_ENABLE;
	AIC_WRITE(sc, AIC_CONFIG, cfg);

	/* Drain any stale events left by iBoot (break early on 0 or ~0). */
	limit = sc->sc_nirq * 2 + 16;
	for (i = 0; i < limit; i++) {
		uint32_t any = AIC_READ(sc, AIC_EVENT);
		if (any == 0xffffffffU)
			break;
		for (cpu = 0; cpu < AIC_A5_NCPUS; cpu++) {
			uint32_t ev = AIC_READ(sc, AIC_CPU_EVENT(cpu));
			if (ev == 0xffffffffU) {
				any = 0;
				break;
			}
			any |= ev;
		}
		if (any == 0)
			break;
	}

	/* Keep all HW lines masked until established, routed to CPU0. */
	for (i = 0; i < sc->sc_nirq; i += 32) {
		AIC_WRITE(sc, AIC_MASK_SET(i), ~0U);
		AIC_WRITE(sc, AIC_SW_CLR(i), ~0U);
	}
	for (i = 0; i < sc->sc_nirq; i++)
		AIC_WRITE(sc, AIC_AFFINITY(i), __BIT(0));

	cfg = AIC_READ(sc, AIC_CONFIG) | AIC_CONFIG_IMPL;
	AIC_WRITE(sc, AIC_CONFIG, cfg);
	cfg = AIC_READ(sc, AIC_CONFIG) | AIC_CONFIG_ENABLE;
	AIC_WRITE(sc, AIC_CONFIG, cfg);
	dsb(sy);
}

void
apple_intc_timer_init(void)
{
	struct apple_intc_softc * const sc = intc_softc;
	CPU_INFO_ITERATOR cii;
	struct cpu_info *ci;

	if (sc == NULL)
		panic("apple_intc_timer_init: AIC not attached");

	apple_intc_counts_per_hz = AIC_TMR_HZ / hz;
	apple_intc_timecounter.tc_priv = sc;
	tc_init(&apple_intc_timecounter);

	/*
	 * Establish the per-CPU timer source on every CPU at IPL_CLOCK with
	 * arg == NULL so pic_dispatch() passes the interrupt clockframe to
	 * apple_intc_timer_intr().
	 */
	for (CPU_INFO_FOREACH(cii, ci)) {
		const cpuid_t cpuno = cpu_index(ci);
		struct pic_softc * const pic = &sc->sc_pc[cpuno].pc_pic;
		void *ih;

		ih = intr_establish_xname(
		    pic->pic_irqbase + LOCALPIC_SOURCE_TIMER,
		    IPL_CLOCK, IST_LEVEL | IST_MPSAFE, apple_intc_timer_intr,
		    NULL, "aic-timer");
		if (ih == NULL)
			panic("apple_intc_timer_init: failed to establish "
			    "AIC timer IRQ for cpu%lu", cpuno);
	}

	AIC_WRITE(sc, AIC_CPU_TMR_CTL(0), AIC_TMR_CTL_IBOOT);
	atomic_store_release(&sc->sc_timer_started, true);

	aprint_normal("apple_a5: 24 MHz AIC timer, %d Hz tick\n", hz);

	apple_intc_timer_arm_delta(sc, 0, apple_intc_counts_per_hz);
}
#endif /* !__aarch64__ */

static int
apple_intc_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_intc_attach(device_t parent, device_t self, void *aux)
{
	struct apple_intc_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	bus_addr_t addr;
	bus_size_t size;
	int error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
#ifndef __aarch64__
	if (size < AIC_CPU_WINDOW(AIC_A5_NCPUS)) {
		aprint_error(": register window too small (%#lx)\n",
		    (unsigned long)size);
		return;
	}
#endif

	sc->sc_dev = self;
	sc->sc_bst = faa->faa_bst;
#ifndef __aarch64__
	if (bus_space_map(sc->sc_bst, addr, size, BUS_SPACE_MAP_NONPOSTED,
	    &sc->sc_bsh) != 0) {
#else
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
#endif
		aprint_error(": couldn't map registers\n");
		return;
	}

	sc->sc_nirq = AIC_READ(sc, AIC_INFO) & AIC_INFO_NIRQ;
#ifndef __aarch64__
	/*
	 * Real S5L8940X AIC1 reports 192 (0xc0); QEMU virt has no AIC model
	 * and reads 0 or 0xffffffff (masked to 0xffff), so fall back to 192.
	 */
	if (sc->sc_nirq == 0 || sc->sc_nirq > AIC_MAX_IRQ ||
	    (sc->sc_nirq % 32) != 0)
		sc->sc_nirq = AIC_FALLBACK_NIRQ;
#endif

	aprint_naive("\n");
	aprint_normal(": Apple AIC (%u IRQs, 1 FIQ)\n", sc->sc_nirq);
	KASSERT(sc->sc_nirq % 32 == 0);

#ifndef __aarch64__
	apple_intc_quiesce_and_enable(sc);
#endif

	sc->sc_pic.pic_ops = &apple_intc_picops;
	sc->sc_pic.pic_maxsources = sc->sc_nirq;
	snprintf(sc->sc_pic.pic_name, sizeof(sc->sc_pic.pic_name), "AIC");
	pic_add(&sc->sc_pic, 0);

	error = fdtbus_register_interrupt_controller(self, phandle,
	    &apple_intc_fdt_funcs);
	if (error) {
		aprint_error_dev(self, "couldn't register with fdtbus: %d\n",
		    error);
		return;
	}

	KASSERT(intc_softc == NULL);
	intc_softc = sc;
	arm_fdt_irq_set_handler(apple_intc_irq_handler);
	arm_fdt_fiq_set_handler(apple_intc_fiq_handler);

	KASSERT(ncpu != 0);
#if defined(MULTIPROCESSOR) && !defined(__aarch64__)
	if (ncpu > AIC_A5_NCPUS)
		panic("apple_intc: 32-bit AIC1 supports at most %u CPUs",
		    AIC_A5_NCPUS);
#endif
	sc->sc_cpuid = kmem_zalloc(sizeof(*sc->sc_cpuid) * ncpu, KM_SLEEP);
	sc->sc_pc = kmem_zalloc(sizeof(*sc->sc_pc) * ncpu, KM_SLEEP);

	CPU_INFO_ITERATOR cii;
	struct cpu_info *ci;
	for (CPU_INFO_FOREACH(cii, ci)) {
		const cpuid_t cpuno = cpu_index(ci);
		struct apple_intc_percpu * const pc = &sc->sc_pc[cpuno];
		struct pic_softc * const pic = &pc->pc_pic;

		pc->pc_sc = sc;
		pc->pc_cpuid = cpuno;
#ifndef __aarch64__
		sc->sc_cpuid[cpuno] = cpuno;
#endif

#ifdef MULTIPROCESSOR
		pic->pic_cpus = ci->ci_kcpuset;
#endif
		pic->pic_ops = &apple_intc_localpicops;
		pic->pic_maxsources = 2;
		snprintf(pic->pic_name, sizeof(pic->pic_name), "AIC/%lu", cpuno);

		pic_add(pic, PIC_IRQBASE_ALLOC);

#ifdef MULTIPROCESSOR
		intr_establish_xname(pic->pic_irqbase + LOCALPIC_SOURCE_IPI,
		    IPL_HIGH, IST_LEVEL | IST_MPSAFE, apple_intc_ipi_handler,
		    pc, "ipi");
#endif
	}

	apple_intc_cpu_init(&sc->sc_pic, curcpu());
}

CFATTACH_DECL_NEW(apple_intc, sizeof(struct apple_intc_softc),
	apple_intc_match, apple_intc_attach, NULL, NULL);
