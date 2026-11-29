/* $NetBSD$ */

#ifndef _ARM_APPLE_APPLE_A5_PMU_H_
#define _ARM_APPLE_APPLE_A5_PMU_H_

/*
 * The Dialog D1946 is reached through the polled I2C0 path in the platform
 * glue.  Drivers use this one operation rather than their own transactions.
 */

/* Release the BCM4329's REG_ON (PMU GPIO 3) from reset.  0 on success. */
int	apple_a5_pmu_wifi_power(void);

#endif /* _ARM_APPLE_APPLE_A5_PMU_H_ */
