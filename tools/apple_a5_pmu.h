/* $NetBSD$ */

#ifndef _ARM_APPLE_APPLE_A5_PMU_H_
#define _ARM_APPLE_APPLE_A5_PMU_H_

#include <sys/types.h>

/*
 * The Dialog D1946 is reached through the polled I2C0 path in the platform
 * glue.  All helpers serialize on the platform I2C0 lock so they are safe
 * under MULTIPROCESSOR.
 */

/* Release the BCM4329's REG_ON (PMU GPIO 3) from reset.  0 on success. */
int	apple_a5_pmu_wifi_power(void);

/* Read 1..4 bytes starting at a D1946 register.  0 on success. */
int	apple_a5_pmu_read_reg(uint8_t reg, uint8_t *bytes, int len);

/* Write one byte to a D1946 register.  0 on success. */
int	apple_a5_pmu_write_reg(uint8_t reg, uint8_t value);

/*
 * Read the D1946 32-bit battery-backed seconds counter (0x5d..0x60) with
 * rollover protection (two consecutive matching reads).  0 on success.
 */
int	apple_a5_pmu_rtc_read(uint32_t *sec);

#endif /* _ARM_APPLE_APPLE_A5_PMU_H_ */
