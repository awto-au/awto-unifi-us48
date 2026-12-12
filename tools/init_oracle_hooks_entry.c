// Oracle entry for scripts/init_oracle_phase.py: the A5/A10 hooks alone (no replay).
#include "bcm_cmic.h"
int hooks_only(struct bcm_cmic_unit *u, unsigned int mask, int *ops, int *errs)
{
	*errs = bcm_hr2_port_maps(u, &bcm_hr2_u0_cfg) + bcm_hr2_mmu_init(u, &bcm_hr2_u0_cfg);
	*ops = bcm_hr2_sdk_ops;
	return 0;
}
