// Oracle entries for scripts/init_oracle_phase.py: one SDK hook alone (no replay). ORACLE_FULL = all GPORT/XLPORT blocks + EPC_LINK.
#include "bcm_cmic.h"

#ifdef ORACLE_UNIT1
#define ORACLE_CFG bcm_hr2_u1_cfg
#else
#define ORACLE_CFG bcm_hr2_u0_cfg
#endif

static const struct bcm_hr2_cfg *cfg(void)
{
#ifdef ORACLE_FULL
	static struct bcm_hr2_cfg full;

	full = ORACLE_CFG;
	full.blks = ~0U;
	full.epc_link = true;
	return &full;
#else
	return &ORACLE_CFG;
#endif
}

#define HOOK(name, fn) \
	int name(struct bcm_cmic_unit *u, unsigned int mask, int *ops, int *errs) \
	{ \
		*errs = fn(u, cfg()); \
		*ops = bcm_hr2_sdk_ops; \
		return 0; \
	}

HOOK(hook_A5, bcm_hr2_port_maps)
HOOK(hook_A7, bcm_hr2_core_misc)
HOOK(hook_A8, bcm_hr2_port_enable)
HOOK(hook_A9, bcm_hr2_tdm_init)
HOOK(hook_A10, bcm_hr2_mmu_init)
HOOK(hook_A11, bcm_hr2_port_defaults)
HOOK(hook_B1, bcm_hr2_port_mac)
HOOK(hook_B2, bcm_hr2_port_tpid)
HOOK(hook_B3, bcm_hr2_vlan_stg)
HOOK(hook_B4, bcm_hr2_cosq_init)
HOOK(hook_B5, bcm_hr2_stat_init)
HOOK(hook_A4, bcm_hr2_ipmc_mem_clear)
HOOK(hook_B6a, bcm_hr2_rate_init)
HOOK(hook_B6b, bcm_hr2_field_fn_init)
HOOK(hook_B6c, bcm_hr2_ipmc_repl_init)
HOOK(hook_B6d, bcm_hr2_ipmc_egress_port_init)
HOOK(hook_B6e, bcm_hr2_field_enable)
HOOK(hook_B6f, bcm_hr2_l3_port_enable)
HOOK(hook_B6g, bcm_hr2_mmu_classes)
HOOK(hook_B6h, bcm_hr2_stat_clear_ports)
HOOK(hook_A3, bcm_hr2_pipe_reset)
HOOK(hook_A2, bcm_hr2_tsc_reset)
HOOK(hook_A1, bcm_hr2_top_reset)
HOOK(hook_B6i, bcm_hr2_hg_opcode)
HOOK(hook_B6j, bcm_hr2_mirror_init)
HOOK(hook_B6k, bcm_hr2_l3_defaults)
HOOK(hook_B6l, bcm_hr2_oam_init)
HOOK(hook_B6m, bcm_hr2_hg_port_up)
HOOK(hook_B6n, bcm_hr2_hg2_mode)
HOOK(hook_A6, bcm_hr2_parity_enable)
HOOK(hook_A7a, bcm_hr2_core_pll_load)
