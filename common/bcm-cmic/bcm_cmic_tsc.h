/* SPDX-License-Identifier: GPL-2.0 */
/*
 * TSC SerDes init step table types + the generated steps (bcm_cmic_tsc_init.h, scripts/gen_tsc.py).
 * Runners: Linux us48_tsc_fw.c, awto-uboot bcm_cmic_hr2_tsc.c. docs/driver-internals.md 9.
 */
#ifndef BCM_CMIC_TSC_H
#define BCM_CMIC_TSC_H

#include <linux/types.h>

enum { TSC_RMW, TSC_DELAY, TSC_LANE_RESET, TSC_UC_RX, TSC_FW, TSC_PLL, TSC_CRC, TSC_UC_CMD };
enum { TSC_LANE, TSC_SHARED, TSC_PAIR, TSC_ALL };
struct tsc_step {
	u8 op, scope;
	u16 reg, mask, val;
	u8 devad;
};

#include "bcm_cmic_tsc_init.h"

#endif
