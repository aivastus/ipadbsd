/* $NetBSD$ */

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * Dialog D1946 PMU RTC driver for Apple A5 (S5L8940X).
 *
 * Reads the battery-backed 32-bit seconds counter at D1946 registers
 * 0x5d..0x60 via the platform's serialized I2C0 path.  When the hardware
 * counter holds a Unix or Apple-epoch timestamp within 10 years of
 * /chosen/netbsd,boottime it is used directly; when it holds a monotonic
 * battery-backed seconds count (as on iOS, which stores its epoch offset in
 * encrypted NVRAM), it is anchored to /chosen/netbsd,boottime so live
 * hardware ticks continue to drive todr_gettime().  Under QEMU (no I2C0 or
 * D1946 model), falls back to /chosen/netbsd,boottime + uptime.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/device.h>
#include <sys/mutex.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <dev/clock_subr.h>
#include <dev/fdt/fdtvar.h>
#include <dev/ofw/openfirm.h>

#include <arm/apple/apple_a5_pmu.h>

/* 2001-01-01 00:00:00 UTC relative to the Unix epoch (1970-01-01). */
#define	APPLE_EPOCH_OFFSET	978307200LL

/* Plausibility bounds: 2015-01-01 .. 2050-01-01 UTC, max 10y from hint. */
#define	RTC_MIN_VALID_UNIX	1420070400LL
#define	RTC_MAX_VALID_UNIX	2524608000LL
#define	RTC_MAX_HINT_DELTA	(10LL * 365 * 24 * 60 * 60)

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,d1946-rtc" },
	DEVICE_COMPAT_EOL
};

struct apple_a5_rtc_softc {
	device_t		sc_dev;
	kmutex_t		sc_lock;
	struct todr_chip_handle	sc_todr;
	bool			sc_live;
	bool			sc_have_fallback;
	int64_t			sc_epoch_offset;
	int64_t			sc_user_offset;
	time_t			sc_last_wall;
	struct timespec		sc_last_uptime;
};

static bool
apple_a5_rtc_decode(uint32_t raw, time_t hint, int64_t *epochp, time_t *outp)
{
	/*
	 * Confirmed on real iPad 2 hardware: D1946 0x5d..0x60 is strictly
	 * little-endian (register 0x5d increments at 1 Hz).  Never try
	 * byte-swapped candidates, which can accidentally land inside the
	 * 10-year window.
	 */
	const struct {
		int64_t epoch;
		int64_t val;
	} cands[2] = {
		{ 0,                  (int64_t)raw },
		{ APPLE_EPOCH_OFFSET, (int64_t)raw + APPLE_EPOCH_OFFSET },
	};
	int best = -1;
	uint64_t best_delta = UINT64_MAX;

	for (int i = 0; i < 2; i++) {
		if (cands[i].val < RTC_MIN_VALID_UNIX ||
		    cands[i].val > RTC_MAX_VALID_UNIX)
			continue;
		if (hint > 0) {
			int64_t d = cands[i].val - (int64_t)hint;
			if (d < 0)
				d = -d;
			if (d > RTC_MAX_HINT_DELTA)
				continue;
			if ((uint64_t)d < best_delta) {
				best_delta = (uint64_t)d;
				best = i;
			}
		} else {
			best = i;
			break;
		}
	}
	if (best < 0)
		return false;

	*epochp = cands[best].epoch;
	*outp = (time_t)cands[best].val;
	return true;
}

static int
apple_a5_rtc_gettime(todr_chip_handle_t ch, struct timeval *tv)
{
	struct apple_a5_rtc_softc * const sc = ch->cookie;
	struct timespec now;

	mutex_enter(&sc->sc_lock);
	getnanouptime(&now);

	if (sc->sc_live) {
		uint32_t raw;
		int error = apple_a5_pmu_rtc_read(&raw);
		if (error == 0) {
			time_t wall = (time_t)((int64_t)raw +
			    sc->sc_epoch_offset + sc->sc_user_offset);
			sc->sc_last_wall = wall;
			sc->sc_last_uptime = now;
			sc->sc_have_fallback = true;
			tv->tv_sec = wall;
			tv->tv_usec = 0;
			mutex_exit(&sc->sc_lock);
			return 0;
		}
	}

	if (!sc->sc_have_fallback) {
		mutex_exit(&sc->sc_lock);
		return EIO;
	}

	tv->tv_sec = sc->sc_last_wall +
	    (now.tv_sec - sc->sc_last_uptime.tv_sec);
	tv->tv_usec = now.tv_nsec / 1000;
	mutex_exit(&sc->sc_lock);
	return 0;
}

static int
apple_a5_rtc_settime(todr_chip_handle_t ch, struct timeval *tv)
{
	struct apple_a5_rtc_softc * const sc = ch->cookie;
	struct timespec now;

	mutex_enter(&sc->sc_lock);
	getnanouptime(&now);

	/*
	 * D1946 0x5d..0x60 is treated as read-only so we never disturb iOS's
	 * RTC epoch offset; track user adjustments as a software offset
	 * against the live hardware counter.
	 */
	if (sc->sc_live) {
		uint32_t raw;
		int error = apple_a5_pmu_rtc_read(&raw);
		if (error != 0) {
			mutex_exit(&sc->sc_lock);
			return error;
		}
		sc->sc_user_offset = (int64_t)tv->tv_sec -
		    ((int64_t)raw + sc->sc_epoch_offset);
	}
	sc->sc_last_wall = tv->tv_sec;
	sc->sc_last_uptime = now;
	sc->sc_have_fallback = true;
	mutex_exit(&sc->sc_lock);
	return 0;
}

static int
apple_a5_rtc_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_rtc_attach(device_t parent, device_t self, void *aux)
{
	struct apple_a5_rtc_softc * const sc = device_private(self);
	const int chosen = OF_finddevice("/chosen");
	uint64_t boottime = 0;
	uint32_t raw = 0;
	time_t decoded = 0;
	int error;

	sc->sc_dev = self;
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_NONE);
	getnanouptime(&sc->sc_last_uptime);

	if (chosen >= 0)
		(void)of_getprop_uint64(chosen, "netbsd,boottime", &boottime);

	aprint_naive("\n");

	error = apple_a5_pmu_rtc_read(&raw);
	if (error == 0 && apple_a5_rtc_decode(raw, (time_t)boottime,
	    &sc->sc_epoch_offset, &decoded)) {
		sc->sc_live = true;
		sc->sc_last_wall = decoded;
		sc->sc_have_fallback = true;
		aprint_normal(": Dialog D1946 PMU RTC (raw %#010x, %s-LE, unix %lld)\n",
		    raw,
		    sc->sc_epoch_offset != 0 ? "Apple" : "Unix",
		    (long long)decoded);
	} else if (error == 0 && raw != 0 && boottime != 0) {
		sc->sc_live = true;
		sc->sc_epoch_offset = (int64_t)boottime - (int64_t)raw;
		sc->sc_last_wall = (time_t)boottime;
		sc->sc_have_fallback = true;
		aprint_normal(": Dialog D1946 PMU RTC (raw %#010x, anchored to boot time)\n",
		    raw);
	} else if (boottime != 0) {
		sc->sc_last_wall = (time_t)boottime;
		sc->sc_have_fallback = true;
		aprint_normal(": Dialog D1946 PMU RTC unavailable (%d); "
		    "using boot timestamp\n", error);
	} else {
		aprint_normal(": Dialog D1946 PMU RTC unavailable (%d)\n", error);
		return;
	}

	sc->sc_todr.cookie = sc;
	sc->sc_todr.todr_gettime = apple_a5_rtc_gettime;
	sc->sc_todr.todr_settime = apple_a5_rtc_settime;
	todr_attach(&sc->sc_todr);
}

CFATTACH_DECL_NEW(apple_a5_rtc, sizeof(struct apple_a5_rtc_softc),
    apple_a5_rtc_match, apple_a5_rtc_attach, NULL, NULL);
