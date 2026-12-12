// SPDX-License-Identifier: GPL-2.0
/*
 * Unit 1 stock profile (#231): MMU limits, egress MTU/shaping (group 0) and HiGig E2E flow control (group 1) of every unit 1 port.
 * awto-uboot's unit 1 list only covers CPU/xe49/xe50 at the intermediate profile; values: stock runtime, scripts/gen_u1_profile.py.
 */
#include <linux/kernel.h>
#include <linux/module.h>

#include "us48_cmic.h"
#include "bcm_cmic.h"

static unsigned int u1_profile = 3;
module_param(u1_profile, uint, 0444);
MODULE_PARM_DESC(u1_profile, "unit 1 stock profile: bit 0 MMU limits + egress MTU/shaping, bit 1 HiGig E2E flow control (default 3)");

static const struct {
	u8 group, blk, words;
	u32 addr, v[2];
} prof[] = {
#include "us48_cmic_prof_data.h"
};

void us48_prof_unit_init(struct us48_cmic *u)
{
	int i, n = 0, errs = 0;

	if (u->modid != 1 || !u1_profile)
		return;
	for (i = 0; i < ARRAY_SIZE(prof); i++) {
		u32 v[2] = { prof[i].v[0], prof[i].v[1] };

		if (!(u1_profile & BIT(prof[i].group)))
			continue;
		n++;
		if (us48_sbus(u, BCM_SCHAN_WRITE_REG, prof[i].blk, prof[i].addr, v, prof[i].words))
			errs++;
	}
	dev_info(u->dev, "unit 1 stock profile %#x: %d writes, %d errors\n", u1_profile, n, errs);
}
