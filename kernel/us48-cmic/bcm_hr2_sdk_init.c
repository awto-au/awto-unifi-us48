// SPDX-License-Identifier: GPL-2.0
/*
 * HR2 init phases written from the OpenBCM 6.5.16 SDK (src/soc/esw/hurricane2.c), not replayed from the stock trace (#233):
 * A5 soc_hu2_init_port_mapping, A10 soc_hurricane2_mmu_init. Map and deviations: docs/sdk-init-map.md.
 * Shared by awto-uboot and the Linux module; verified offline by scripts/init_oracle.py.
 */
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include "bcm_cmic.h"
#include "bcm_cmic_hr2_sdk_data.h"

#define BLK_IPIPE	10	/* S-channel block numbers (regdb/hr2_blocks.tsv) */
#define BLK_EPIPE	11
#define BLK_MMU		12

/* Per-port MMU registers: port in the low byte, cos x 0x100 (regdb NUMELS = 8); gen arrays (E2EFC): index x 0x100. */
#define PORT_COS(reg, cos, port)	(HR2_##reg##_OFFS + ((cos) << 8) + (port))
#define PORT_REG(reg, port)		(HR2_##reg##_OFFS + (port))
#define GEN_IDX(reg, idx)		(HR2_##reg##_OFFS + ((idx) << 8))

/* hurricane2.c:2019-2060 */
#define HU2_MMU_BUFFER_SIZE		(3 * 512 * 1024)	/* 1.5 MiB */
#define HU2_MMU_TOTAL_PORTS		29
#define HU2_MMU_NUM_COS			8
#define HU2_MMU_CELL_SIZE		128
#define HU2_MMU_TOTAL_CELLS		(HU2_MMU_BUFFER_SIZE / HU2_MMU_CELL_SIZE)
#define HU2_MMU_IN_COS_MIN_CELLS	12
#define HU2_MMU_IN_COS_MIN_XQS		8
#define HU2_MMU_IN_PORT_STATIC_CELLS	(HU2_MMU_IN_COS_MIN_XQS * HU2_MMU_IN_COS_MIN_CELLS)
#define HU2_MMU_TOTAL_STATIC_CELLS	(HU2_MMU_TOTAL_PORTS * HU2_MMU_IN_PORT_STATIC_CELLS)
#define HU2_MMU_TOTAL_DYNAMIC_CELLS	(HU2_MMU_TOTAL_CELLS - HU2_MMU_TOTAL_STATIC_CELLS)
#define HU2_MMU_IN_PORT_TOTAL_XQS	1536
#define HU2_MMU_IN_PORT_STATIC_XQS	(HU2_MMU_NUM_COS * HU2_MMU_IN_COS_MIN_XQS)
#define HU2_MMU_IN_PORT_DYNAMIC_XQS	(HU2_MMU_IN_PORT_TOTAL_XQS - HU2_MMU_IN_PORT_STATIC_XQS)
#define HU2_MMU_MAX_PKT_SIZE		9728
#define HU2_MMU_XOFF_CELL_LIMIT		((HU2_MMU_MAX_PKT_SIZE / HU2_MMU_CELL_SIZE) + 4)
#define HU2_MMU_MAX_CELL_LIMIT_PRI_0	5704
#define HU2_MMU_MAX_CELL_LIMIT_PRI_1_7	48
#define HU2_MMU_DYN_CELL_LIMIT		(HU2_MMU_MAX_CELL_LIMIT_PRI_0 + (HU2_MMU_NUM_COS - 1) * HU2_MMU_MAX_CELL_LIMIT_PRI_1_7)

#define HU2_SKID_EXTRA		4	/* "skid mark + 4 XQs" per inactive COSQ (mmu_init:3496) */
#define HU2_RESERVED_XQS	9	/* "9 (reserved xqs)" (mmu_init:3509) */
#define HU2_HOL_RESET_GAP	4	/* HOLCOSPKTRESETLIMIT = set - 4 */
#define HU2_CELLMAX_RESUME_GAP	12	/* CELLMAXRESUMELIMIT = max - 12 */
#define HU2_DYNCELL_RESET_GAP	24	/* DYNCELLRESETLIMIT / TOTALDYNCELLRESETLIMIT = set - 24 */
#define HU2_TSC_FIRST_LPORT	26	/* E2EFC_HG_*_TX_TIMER index = port - 26 (mmu_init:3668) */
#define HU2_TM_CAM		0x10	/* "Apply TM=0x10 setting for all CAMs" (mmu_init:3832) */

/* Not in SDK 6.5.16 mmu_init for this chip: taken from the stock trace (docs/sdk-init-map.md A10). */
#define E2EFC_RESET_PKT		9
#define E2EFC_RESET_CELL	60
#define E2EFC_HG_MIN_TIMER	20

const struct bcm_hr2_cfg bcm_hr2_u0_cfg = {
	.p2l = (const s8[])BCM_HR2_U0_P2L,
	.nphys = BCM_HR2_U0_P2L_N,
	.hg_pbmp = BCM_HR2_U0_HG_PBMP,
};

unsigned int bcm_hr2_sdk_ops;

struct sdk {
	struct bcm_cmic_unit *u;
	int bad;
};

static void put(struct sdk *s, u32 op, u32 blk, u32 addr, u32 val)
{
	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(s->u, op, blk, addr, &val, 1, NULL))
		s->bad++;
}

static void wreg(struct sdk *s, u32 blk, u32 addr, u32 val) { put(s, BCM_SCHAN_WRITE_REG, blk, addr, val); }

static u32 rreg(struct sdk *s, u32 blk, u32 addr)
{
	u32 val = 0;

	if (bcm_cmic_reg_read(s->u, blk, addr, &val, 1, NULL))
		s->bad++;
	return val;
}

/* PBMP_ALL: CPU plus every logical port the p2l map holds. */
static u32 pbmp_all(const struct bcm_hr2_cfg *cfg)
{
	u32 pbm = 1;
	unsigned int phys;

	for (phys = 0; phys < cfg->nphys; phys++)
		if (cfg->p2l[phys] >= 0)
			pbm |= 1U << cfg->p2l[phys];
	return pbm;
}

static int pbmp_count(u32 pbm)
{
	int n = 0;

	for (; pbm; pbm &= pbm - 1)
		n++;
	return n;
}

#define NUM_PORT	(HR2_MEM_PORT_TAB_INDEX_MAX + 1)	/* soc_mem_index_count(PORT_TABm) */
#define NUM_PHYS	(HR2_MEM_ING_PHYSICAL_TO_LOGICAL_PORT_NUMBER_MAPPING_TABLE_INDEX_MAX + 1)

/* A5: soc_hu2_init_port_mapping (hurricane2.c:2065). XLPORT_MIB_RESET (blk 5/6) stays in the dropped-write list. */
int bcm_hr2_port_maps(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	s8 l2p[NUM_PORT];
	unsigned int phys, port;

	if (cfg->nphys != NUM_PHYS)
		return 1;
	for (port = 0; port < NUM_PORT; port++)
		l2p[port] = -1;
	for (phys = 0; phys < NUM_PHYS; phys++)		/* drv.c:7324 port_l2p_mapping; p2m == p2l, so m2p == l2p */
		if (cfg->p2l[phys] >= 0 && cfg->p2l[phys] < NUM_PORT)
			l2p[cfg->p2l[phys]] = phys;
	for (phys = 0; phys < NUM_PHYS; phys++)		/* ING: logical, 0x1f = none */
		put(&s, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, HR2_MEM_ING_PHYSICAL_TO_LOGICAL_PORT_NUMBER_MAPPING_TABLE_BASE + phys,
		    cfg->p2l[phys] == -1 ? 0x1f : cfg->p2l[phys]);
	for (port = 0; port < NUM_PORT; port++)		/* EGR: physical, 0x3f = none */
		wreg(&s, BLK_EPIPE, PORT_REG(EGR_LOGICAL_TO_PHYSICAL_PORT_NUMBER_MAPPING, port),
		     FIELD_PREP(HR2_EGR_LOGICAL_TO_PHYSICAL_PORT_NUMBER_MAPPING_PHYSICAL_PORT_NUMBER_MASK,
				l2p[port] == -1 ? 0x3f : l2p[port]));
	for (port = 0; port < NUM_PORT; port++)		/* MMU: only mapped ports */
		if (l2p[port] != -1)
			wreg(&s, BLK_MMU, PORT_REG(LOG_TO_PHY_PORT_MAPPING, port),
			     FIELD_PREP(HR2_LOG_TO_PHY_PORT_MAPPING_PHY_PORT_MASK, l2p[port]));
	return s.bad;
}

/* mmu_init:3753-3828: per-cos aging from the property; no property = aging off. */
static void mmu_pkt_aging(struct sdk *s, const struct bcm_hr2_cfg *cfg)
{
	int age[HU2_MMU_NUM_COS], max_age = 0, min_age = 7162, age_enable = 0, disabled_age = 0, cos;
	u32 regval = 0, timerval;

	for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
		age[cos] = cfg->xq_aging_ms[cos];
		if (age[cos] > 0) {
			age_enable = 1;
			if (age[cos] > 7162)	/* longest age allowed by HW, 7.162 s */
				age[cos] = 7162;
			if (age[cos] < min_age)
				min_age = age[cos];
		} else {
			disabled_age = 1;
			age[cos] = 0;
		}
		if (age[cos] > max_age)
			max_age = age[cos];
	}
	if (!age_enable) {
		wreg(s, BLK_MMU, HR2_PKTAGINGTIMER_OFFS, 0);
		wreg(s, BLK_MMU, HR2_PKTAGINGLIMIT_OFFS, 0);
		return;
	}
	if ((((max_age * 2) + 6) / 7) > min_age)	/* 7:2 ratio between longest and shortest age */
		min_age = ((max_age * 2) + 6) / 7;
	if (disabled_age)
		max_age = min_age * 7 / 2;
	timerval = ((8 * max_age) + 6) / 7;		/* one timer cycle = 1/7 of the longest age, 125 us units */
	wreg(s, BLK_MMU, HR2_PKTAGINGTIMER_OFFS, timerval);
	for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
		if (!age[cos])
			age[cos] = -1;			/* cannot disable one cos once aging runs: max it out */
		else if (age[cos] < min_age)
			age[cos] = min_age;
		age[cos] = age[cos] > 0 ? ((8 * age[cos]) + timerval - 1) / timerval : 7;
		regval |= (7 - age[cos]) << (cos * 3);
	}
	wreg(s, BLK_MMU, HR2_PKTAGINGLIMIT_OFFS, regval);
}

/* E2EFC limits: pkt in bits 27:14, cell in 13:0 (same layout for set/reset/disc). */
static u32 e2efc_limit(u32 pkt, u32 cell)
{
	return FIELD_PREP(HR2_E2EFC_CNT_SET_LIMIT_PKT_SET_LIMIT_MASK, pkt) | FIELD_PREP(HR2_E2EFC_CNT_SET_LIMIT_CELL_SET_LIMIT_MASK, cell);
}

/*
 * A10: soc_hurricane2_mmu_init (hurricane2.c:3461) from the CFAPCONFIG/TDM part onward is A9 and earlier;
 * this is the dev_id != BCM56147 branch (:3515-3590, :3592-3640, :3719-3727), then aging, CAM TM, port enable.
 */
int bcm_hr2_mmu_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), skid_mark, dyn_xq_per_port, xq_limit, port, val;
	int cos;

	if (pbmp_count(pbm) != HU2_MMU_TOTAL_PORTS) {
		pr_err("bcm-cmic: mmu_init: %d ports, SDK constants assume %d\n", pbmp_count(pbm), HU2_MMU_TOTAL_PORTS);
		return 1;
	}
	skid_mark = FIELD_GET(HR2_MISCCONFIG_SKIDMARKER_MASK, rreg(&s, BLK_MMU, HR2_MISCCONFIG_OFFS)) + HU2_SKID_EXTRA;
	dyn_xq_per_port = HU2_MMU_IN_PORT_DYNAMIC_XQS - skid_mark - HU2_RESERVED_XQS;
	xq_limit = dyn_xq_per_port + HU2_MMU_IN_COS_MIN_XQS;	/* "includes the static minimum" */

	for (port = 0; port < NUM_PORT; port++) {
		if (!(pbm & BIT(port)))
			continue;
		for (cos = 0; cos < HU2_MMU_NUM_COS; cos++) {
			u32 cell_max = cos ? HU2_MMU_MAX_CELL_LIMIT_PRI_1_7 : HU2_MMU_MAX_CELL_LIMIT_PRI_0;

			wreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTSETLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSPKTSETLIMIT_PKTSETLIMIT_MASK, xq_limit));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSPKTRESETLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSPKTRESETLIMIT_PKTRESETLIMIT_MASK, xq_limit - HU2_HOL_RESET_GAP));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSMINXQCNT, cos, port),
			     FIELD_PREP(HR2_HOLCOSMINXQCNT_HOLCOSMINXQCNT_MASK, HU2_MMU_IN_COS_MIN_XQS));
			wreg(&s, BLK_MMU, PORT_COS(LWMCOSCELLSETLIMIT, cos, port),
			     FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLSETLIMIT_MASK, HU2_MMU_IN_COS_MIN_CELLS) |
			     FIELD_PREP(HR2_LWMCOSCELLSETLIMIT_CELLRESETLIMIT_MASK, HU2_MMU_IN_COS_MIN_CELLS));
			wreg(&s, BLK_MMU, PORT_COS(HOLCOSCELLMAXLIMIT, cos, port),
			     FIELD_PREP(HR2_HOLCOSCELLMAXLIMIT_CELLMAXLIMIT_MASK, cell_max) |
			     FIELD_PREP(HR2_HOLCOSCELLMAXLIMIT_CELLMAXRESUMELIMIT_MASK, cell_max - HU2_CELLMAX_RESUME_GAP));
		}
		wreg(&s, BLK_MMU, PORT_REG(DYNXQCNTPORT, port), FIELD_PREP(HR2_DYNXQCNTPORT_DYNXQCNTPORT_MASK, dyn_xq_per_port));
		wreg(&s, BLK_MMU, PORT_REG(DYNRESETLIMPORT, port),
		     FIELD_PREP(HR2_DYNRESETLIMPORT_DYNRESETLIMPORT_MASK, dyn_xq_per_port - HU2_HOL_RESET_GAP));
		wreg(&s, BLK_MMU, PORT_REG(IBPDISCARDSETLIMIT, port),
		     FIELD_PREP(HR2_IBPDISCARDSETLIMIT_DISCARDSETLIMIT_MASK, HU2_MMU_TOTAL_CELLS - 1));
		wreg(&s, BLK_MMU, PORT_REG(DYNCELLLIMIT, port),
		     FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLSETLIMIT_MASK, HU2_MMU_DYN_CELL_LIMIT) |
		     FIELD_PREP(HR2_DYNCELLLIMIT_DYNCELLRESETLIMIT_MASK, HU2_MMU_DYN_CELL_LIMIT - HU2_DYNCELL_RESET_GAP));
		wreg(&s, BLK_MMU, PORT_REG(IBPPKTSETLIMIT, port),
		     FIELD_PREP(HR2_IBPPKTSETLIMIT_PKTSETLIMIT_MASK, HU2_MMU_IN_COS_MIN_CELLS));
		wreg(&s, BLK_MMU, PORT_REG(IBPCELLSETLIMIT, port),
		     FIELD_PREP(HR2_IBPCELLSETLIMIT_CELLSETLIMIT_MASK, HU2_MMU_XOFF_CELL_LIMIT));
		/* E2EFC: HG ports use the full dynamic pools (the 56147 branch's HG numbers), others the IBP pair */
		if (cfg->hg_pbmp & BIT(port)) {
			wreg(&s, BLK_IPIPE, PORT_REG(IE2E_CONTROL, port),
			     rreg(&s, BLK_IPIPE, PORT_REG(IE2E_CONTROL, port)) | HR2_IE2E_CONTROL_IBP_ENABLE_MASK);
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_HG_MIN_TX_TIMER, port - HU2_TSC_FIRST_LPORT),
			     FIELD_PREP(HR2_E2EFC_HG_MIN_TX_TIMER_TIMER_MASK, E2EFC_HG_MIN_TIMER));
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_HG_MAX_TX_TIMER, port - HU2_TSC_FIRST_LPORT),
			     HR2_E2EFC_HG_MAX_TX_TIMER_LG_MASK | FIELD_PREP(HR2_E2EFC_HG_MAX_TX_TIMER_TIMER_MASK, 640));
			val = e2efc_limit(dyn_xq_per_port, HU2_MMU_TOTAL_DYNAMIC_CELLS);
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_SET_LIMIT, port), val);
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_RESET_LIMIT, port), val);
		} else {
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_SET_LIMIT, port),
			     e2efc_limit(HU2_MMU_IN_COS_MIN_CELLS, HU2_MMU_XOFF_CELL_LIMIT));
			wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_RESET_LIMIT, port), e2efc_limit(E2EFC_RESET_PKT, E2EFC_RESET_CELL));
		}
		wreg(&s, BLK_MMU, GEN_IDX(E2EFC_CNT_DISC_LIMIT, port), e2efc_limit(dyn_xq_per_port, HU2_MMU_TOTAL_DYNAMIC_CELLS));
	}
	wreg(&s, BLK_MMU, HR2_TOTALDYNCELLSETLIMIT_OFFS,
	     FIELD_PREP(HR2_TOTALDYNCELLSETLIMIT_TOTALDYNCELLSETLIMIT_MASK, HU2_MMU_TOTAL_DYNAMIC_CELLS));
	wreg(&s, BLK_MMU, HR2_TOTALDYNCELLRESETLIMIT_OFFS,
	     FIELD_PREP(HR2_TOTALDYNCELLRESETLIMIT_TOTALDYNCELLRESETLIMIT_MASK, HU2_MMU_TOTAL_DYNAMIC_CELLS - HU2_DYNCELL_RESET_GAP));
	mmu_pkt_aging(&s, cfg);
	wreg(&s, BLK_IPIPE, HR2_SW2_RAM_CONTROL_4_OFFS, FIELD_PREP(HR2_SW2_RAM_CONTROL_4_CPU_COS_MAP_TCAM_TM_MASK, HU2_TM_CAM));
	wreg(&s, BLK_IPIPE, HR2_L2_USER_ENTRY_CAM_DBGCTRL_OFFS, FIELD_PREP(HR2_L2_USER_ENTRY_CAM_DBGCTRL_TM_MASK, HU2_TM_CAM));
	val = rreg(&s, BLK_IPIPE, HR2_VLAN_SUBNET_CAM_DBGCTRL_OFFS) & ~HR2_VLAN_SUBNET_CAM_DBGCTRL_TM_MASK;
	wreg(&s, BLK_IPIPE, HR2_VLAN_SUBNET_CAM_DBGCTRL_OFFS, val | FIELD_PREP(HR2_VLAN_SUBNET_CAM_DBGCTRL_TM_MASK, HU2_TM_CAM));
	wreg(&s, BLK_MMU, HR2_MMUPORTENABLE_OFFS, FIELD_PREP(HR2_MMUPORTENABLE_MMUPORTENABLE_MASK, pbm));
	return s.bad;
}
