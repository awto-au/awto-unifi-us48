// SPDX-License-Identifier: GPL-2.0
/*
 * HR2 init phases written from the OpenBCM 6.5.16 SDK (src/soc/esw/hurricane2.c), not replayed from the stock trace (#233):
 * A5 soc_hu2_init_port_mapping, A7/A8 soc_hurricane2_misc_init, A9 _soc_hu2_tdm_init + mmu_init head, A10 soc_hurricane2_mmu_init.
 * Map and deviations from the stock trace: docs/sdk-init-map.md.
 * Shared by awto-uboot and the Linux module; verified offline by scripts/init_oracle.py.
 */
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include "bcm_cmic.h"
#include "bcm_cmic_hr2_sdk_data.h"

#define BLK_XLPORT0	5	/* S-channel block numbers (regdb/hr2_blocks.tsv) */
#define BLK_IPIPE	10
#define BLK_EPIPE	11
#define BLK_MMU		12
#define BLK_TOP		16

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
	.ge = (const struct bcm_hr2_gport[])BCM_HR2_U0_GE,
	.nge = BCM_HR2_U0_GE_N,
	.xl_phys0 = BCM_HR2_U0_XL_PHYS0,
	.nxl = BCM_HR2_U0_XL_NBLK,
	.tsc_gt1g = BCM_HR2_U0_TSC_GT1G,
	.config_id = 1,			/* 1 and 10 take the same paths here (cascade TDM, DUAL XLPORT except port 26) */
	.blks = BIT(2),			/* GPORT0 only: the replay kept no GPORT1/2 or XLPORT writes (dropped-write groups) */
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

/* ---- A7 / A8: soc_hurricane2_misc_init (hurricane2.c:3990), BCM53344 ---- */

static bool blk_on(const struct bcm_hr2_cfg *cfg, u32 blk) { return cfg->blks & BIT(blk); }

/* Physical port of a logical port: inverse of p2l (drv.c:7324). */
static int l2p(const struct bcm_hr2_cfg *cfg, u32 port)
{
	unsigned int phys;

	for (phys = 0; phys < cfg->nphys; phys++)
		if (cfg->p2l[phys] == (s8)port)
			return phys;
	return -1;
}

static void rmw(struct sdk *s, u32 blk, u32 addr, u32 clr, u32 set)
{
	wreg(s, blk, addr, (rreg(s, blk, addr) & ~clr) | set);
}

#define RMW_F(s, blk, reg, addr, fld, v) \
	rmw(s, blk, addr, HR2_##reg##_##fld##_MASK, FIELD_PREP(HR2_##reg##_##fld##_MASK, v))

#define SDK_EEE_REF_COUNT	0x1f4	/* :4162-4175 HR2 WAR SDK-60041 */
#define SDK_EEE_PULSE_84M	0x53	/* :4083 time pulse for 1 us */
#define SDK_EEE_PULSE_135M	0x86	/* :4110 */
#define SDK_CORE_MDIV_135M	25	/* :4101 */
#define SDK_MCAST_RANGE		4096	/* SOC_HBX_MULTICAST_RANGE_DEFAULT (bradley.c:918); stock MC_CONTROL values equal */
#define SDK_HASH_CRC32_LOWER	2	/* FB_HASH_CRC32_LOWER, taken from the stock L2/L3_AUX_HASH_CONTROL value */
#define SDK_XL_MODE_QUAD	0	/* SOC_HU2_PORT_MODE_*: values taken from the stock XLPORT_MODE_REG writes */
#define SDK_XL_MODE_DUAL	3

/* A7: core PLL, GPORT EEE timers, METERING_CLK_EN, EEE reference counts (:4060-4175). */
int bcm_hr2_core_misc(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	static const u32 ge_eee[8] = {
		HR2_GE0_EEE_CONFIG_OFFS, HR2_GE1_EEE_CONFIG_OFFS, HR2_GE2_EEE_CONFIG_OFFS, HR2_GE3_EEE_CONFIG_OFFS,
		HR2_GE4_EEE_CONFIG_OFFS, HR2_GE5_EEE_CONFIG_OFFS, HR2_GE6_EEE_CONFIG_OFFS, HR2_GE7_EEE_CONFIG_OFFS,
	};
	struct sdk s = { u };
	u32 pulse = SDK_EEE_PULSE_84M, blk, rval;
	unsigned int i, k;

	/* No TOP_MISC_CONTROL_1.CMIC_TO_CORE_PLL_LOAD write: the stock trace has none (SDK :4096 has it). */
	if (cfg->tsc_gt1g) {
		RMW_F(&s, BLK_TOP, TOP_CORE_PLL_CTRL4, HR2_TOP_CORE_PLL_CTRL4_OFFS, MSTR_CH0_MDIV, SDK_CORE_MDIV_135M);
		rmw(&s, BLK_TOP, HR2_TOP_CORE_PLL_CTRL2_OFFS, 0,
		    HR2_TOP_CORE_PLL_CTRL2_LOAD_EN_CH0_MASK | HR2_TOP_CORE_PLL_CTRL2_LOAD_EN_CH1_MASK);
		pulse = SDK_EEE_PULSE_135M;
	}
	for (blk = 0; blk < 32; blk++) {		/* SOC_BLOCK_ITER GPORT, ports of the block ascending */
		if (!blk_on(cfg, blk))
			continue;
		for (i = 0; i < cfg->nge; i++) {
			if (cfg->ge[i].blk != blk)
				continue;
			rval = (rreg(&s, blk, ge_eee[0]) & ~HR2_GE0_EEE_CONFIG_EEE_DURATION_TIMER_PULSE_MASK) |
			       FIELD_PREP(HR2_GE0_EEE_CONFIG_EEE_DURATION_TIMER_PULSE_MASK, pulse);
			for (k = 0; k < 8; k++)
				wreg(&s, blk, ge_eee[k], rval);
		}
	}
	RMW_F(&s, BLK_MMU, MISCCONFIG, HR2_MISCCONFIG_OFFS, METERING_CLK_EN, 1);
	for (i = 0; i < cfg->nge; i++) {		/* PBMP_E_ITER GE ports */
		u32 b = cfg->ge[i].blk, lane = cfg->ge[i].lane;

		if (!blk_on(cfg, b))
			continue;
		RMW_F(&s, b, UMAC_EEE_REF_COUNT, HR2_UMAC_EEE_REF_COUNT_OFFS + lane, EEE_REF_COUNT, SDK_EEE_REF_COUNT);
		wreg(&s, b, HR2_MII_EEE_WAKE_TIMER_OFFS + lane, 0x1e);
		wreg(&s, b, HR2_GMII_EEE_WAKE_TIMER_OFFS + lane, 0x11);
		wreg(&s, b, HR2_MII_EEE_DELAY_ENTRY_TIMER_OFFS + lane, 0x3c);
		wreg(&s, b, HR2_GMII_EEE_DELAY_ENTRY_TIMER_OFFS + lane, 0x22);
	}
	return s.bad;
}

/* XLPORT block of a logical port and its lane = physical offset in the block. */
static bool xl_pos(const struct bcm_hr2_cfg *cfg, u32 port, u32 *blk, u32 *lane)
{
	int phys = l2p(cfg, port);

	if (phys < (int)cfg->xl_phys0)
		return false;
	*blk = BLK_XLPORT0 + (phys - cfg->xl_phys0) / 4;
	*lane = (phys - cfg->xl_phys0) % 4;
	return true;
}

static void gport_config_all(struct sdk *s, const struct bcm_hr2_cfg *cfg, u32 val, bool per_port)
{
	unsigned int i;
	u32 prev = 0;

	for (i = 0; i < cfg->nge; i++) {
		u32 b = cfg->ge[i].blk;

		if (!blk_on(cfg, b) || (!per_port && b == prev))	/* block-wide register: once per block run */
			continue;
		wreg(s, b, HR2_GPORT_CONFIG_OFFS, val);
		prev = b;
	}
}

/* A8: aux hash, EGR_ENABLE, GPORT/XLPORT enable and mode, ING/EGR config, per-port EP defaults (:4177-4465). */
int bcm_hr2_port_enable(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	u32 pbm = pbmp_all(cfg), port, blk, lane, i, w[2] = { 0, 0 };
	u64 v;

	for (i = 0; i < 2; i++) {			/* dual hash on L2 and L3 */
		u32 reg = i ? HR2_L3_AUX_HASH_CONTROL_OFFS : HR2_L2_AUX_HASH_CONTROL_OFFS;

		rmw(&s, BLK_IPIPE, reg, HR2_L2_AUX_HASH_CONTROL_ENABLE_MASK | HR2_L2_AUX_HASH_CONTROL_HASH_SELECT_MASK |
		    HR2_L2_AUX_HASH_CONTROL_INSERT_LEAST_FULL_HALF_MASK,
		    HR2_L2_AUX_HASH_CONTROL_ENABLE_MASK | FIELD_PREP(HR2_L2_AUX_HASH_CONTROL_HASH_SELECT_MASK, SDK_HASH_CRC32_LOWER) |
		    HR2_L2_AUX_HASH_CONTROL_INSERT_LEAST_FULL_HALF_MASK);
	}
	for (port = 0; port < NUM_PORT; port++)		/* PBMP_ALL: EGR_ENABLE[l2p[port]] */
		if (pbm & BIT(port))
			put(&s, BCM_SCHAN_WRITE_MEM, BLK_EPIPE, HR2_MEM_EGR_ENABLE_BASE + l2p(cfg, port),
			    FIELD_PREP(GENMASK(HR2_MEM_EGR_ENABLE_PRT_ENABLE_BP + HR2_MEM_EGR_ENABLE_PRT_ENABLE_LEN - 1,
					       HR2_MEM_EGR_ENABLE_PRT_ENABLE_BP), 1));
	if (cfg->epc_link)				/* CMIC bit; the driver sets its own bits, so the replay dropped this */
		wreg(&s, BLK_IPIPE, HR2_EPC_LINK_BMAP_64_OFFS, FIELD_PREP(HR2_EPC_LINK_BMAP_64_PORT_BITMAP_LO_MASK, 1));
	gport_config_all(&s, cfg, HR2_GPORT_CONFIG_CLR_CNT_MASK, false);
	gport_config_all(&s, cfg, 0, false);
	for (port = 0; port < NUM_PORT; port++) {	/* PBMP_PORT_ITER HiGig ports: XLPORT_CONFIG.HIGIG_MODE */
		if (!(cfg->hg_pbmp & BIT(port)) || !xl_pos(cfg, port, &blk, &lane) || !blk_on(cfg, blk))
			continue;
		RMW_F(&s, blk, XLPORT_CONFIG, HR2_XLPORT_CONFIG_OFFS + lane, HIGIG_MODE, 1);
	}
	for (i = 0; i < cfg->nxl; i++) {		/* SOC_BLOCK_ITER XLPORT: soft reset, mode, enable */
		u32 bits = 0, mode = SDK_XL_MODE_QUAD, first = 0, b;
		int base = -1;

		blk = BLK_XLPORT0 + i;
		for (port = 0; port < NUM_PORT && base < 0; port++)	/* SOC_BLOCK_PORT: first port of the block */
			if (pbm & BIT(port) && xl_pos(cfg, port, &b, &lane) && b == blk) {
				base = l2p(cfg, port);
				first = port;
			}
		if (base < 0 || !blk_on(cfg, blk))
			continue;
		for (lane = 0; lane < 4; lane++)
			if (base + lane < cfg->nphys && cfg->p2l[base + lane] != -1)
				bits |= BIT(lane);	/* XLPORT_SOFT_RESET / XLPORT_ENABLE_REG PORT<lane> */
		wreg(&s, blk, HR2_XLPORT_SOFT_RESET_OFFS, bits);
		if (first != 26 && (cfg->config_id == 1 || cfg->config_id == 10))	/* :4287-4332, BCM53344 */
			mode = SDK_XL_MODE_DUAL;
		else if (first == 26 && cfg->config_id == 11)
			mode = SDK_XL_MODE_DUAL;
		wreg(&s, blk, HR2_XLPORT_MODE_REG_OFFS, FIELD_PREP(HR2_XLPORT_MODE_REG_XPORT0_CORE_PORT_MODE_MASK, mode) |
		     FIELD_PREP(HR2_XLPORT_MODE_REG_XPORT0_PHY_PORT_MODE_MASK, mode));
		wreg(&s, blk, HR2_XLPORT_SOFT_RESET_OFFS, 0);
		wreg(&s, blk, HR2_XLPORT_ENABLE_REG_OFFS, bits);
	}
	if (bcm_cmic_reg_read(u, BLK_IPIPE, HR2_ING_CONFIG_64_OFFS, w, 2, NULL))	/* 64-bit register */
		s.bad++;
	v = w[0] | (u64)w[1] << 32;
	v |= HR2_ING_CONFIG_64_L3SRC_HIT_ENABLE_MASK | HR2_ING_CONFIG_64_L2DST_HIT_ENABLE_MASK |
	     HR2_ING_CONFIG_64_APPLY_EGR_MASK_ON_L2_MASK | HR2_ING_CONFIG_64_APPLY_EGR_MASK_ON_L3_MASK |
	     HR2_ING_CONFIG_64_ARP_VALIDATION_EN_MASK | HR2_ING_CONFIG_64_IGNORE_HG_HDR_LAG_FAILOVER_MASK;
	v = (v & ~HR2_ING_CONFIG_64_ARP_RARP_TO_FP_MASK) | FIELD_PREP(HR2_ING_CONFIG_64_ARP_RARP_TO_FP_MASK, 3ULL);
	w[0] = (u32)v;
	w[1] = (u32)(v >> 32);
	bcm_hr2_sdk_ops++;
	if (bcm_cmic_schan_op(u, BCM_SCHAN_WRITE_REG, BLK_IPIPE, HR2_ING_CONFIG_64_OFFS, w, 2, NULL))
		s.bad++;
	RMW_F(&s, BLK_EPIPE, EGR_CONFIG_1, HR2_EGR_CONFIG_1_OFFS, RING_MODE, 1);
	/* CMIC_RATE_ADJUST / _INT_MDIO (:4383-4398) are CMIC MMIO, not S-channel: bcm_hr2_cmic_setup() */
	gport_config_all(&s, cfg, HR2_GPORT_CONFIG_CLR_CNT_MASK | HR2_GPORT_CONFIG_GPORT_EN_MASK, true);
	gport_config_all(&s, cfg, HR2_GPORT_CONFIG_GPORT_EN_MASK, true);
	for (port = 0; port < NUM_PORT; port++)		/* PBMP_ALL: VT_MISS_UNTAG 0, REMARK_OUTER_DOT1P 1 */
		if (pbm & BIT(port))
			wreg(&s, BLK_EPIPE, HR2_EGR_VLAN_CONTROL_1_OFFS + port, HR2_EGR_VLAN_CONTROL_1_REMARK_OUTER_DOT1P_MASK);
	/* soc_hbx_higig2_mcast_sizes_set (bradley.c:3149) with the default ranges */
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_1_OFFS, FIELD_PREP(HR2_MC_CONTROL_1_HIGIG2_BC_SIZE_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_2_OFFS, FIELD_PREP(HR2_MC_CONTROL_2_HIGIG2_L2MC_BASE_OFFSET_MASK, SDK_MCAST_RANGE) |
	     FIELD_PREP(HR2_MC_CONTROL_2_HIGIG2_L2MC_SIZE_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_3_OFFS, FIELD_PREP(HR2_MC_CONTROL_3_HIGIG2_IPMC_BASE_OFFSET_MASK, 2 * SDK_MCAST_RANGE) |
	     FIELD_PREP(HR2_MC_CONTROL_3_HIGIG2_IPMC_SIZE_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_IPIPE, HR2_MC_CONTROL_4_OFFS, 0);
	wreg(&s, BLK_EPIPE, HR2_EGR_MC_CONTROL_1_OFFS, FIELD_PREP(HR2_EGR_MC_CONTROL_1_HIGIG2_L2MC_BASE_OFFSET_MASK, SDK_MCAST_RANGE));
	wreg(&s, BLK_EPIPE, HR2_EGR_MC_CONTROL_2_OFFS, FIELD_PREP(HR2_EGR_MC_CONTROL_2_HIGIG2_IPMC_BASE_OFFSET_MASK, 2 * SDK_MCAST_RANGE));
	rmw(&s, BLK_IPIPE, HR2_SW2_FP_DST_ACTION_CONTROL_OFFS, 0,
	    HR2_SW2_FP_DST_ACTION_CONTROL_HGTRUNK_RES_EN_MASK | HR2_SW2_FP_DST_ACTION_CONTROL_LAG_RES_EN_MASK);
	for (port = 1; port < NUM_PORT; port++) {	/* PBMP_PORT_ITER: directed mirroring, EGR_PORT then IEGR_PORT */
		if (!(pbm & BIT(port)))
			continue;
		RMW_F(&s, BLK_EPIPE, EGR_PORT, HR2_EGR_PORT_OFFS + port, EM_SRCMOD_CHANGE, 1);
		RMW_F(&s, BLK_EPIPE, IEGR_PORT, HR2_IEGR_PORT_OFFS + port, EM_SRCMOD_CHANGE, 1);
	}
	/* _hurricane2_ledup_init: the CMIC LEDUP registers are MMIO; XLPORT_LED_CHAIN_CONFIG is a raw S-channel write (:3909) */
	for (i = 0; i < cfg->nxl; i++)
		if (blk_on(cfg, BLK_XLPORT0 + i))
			wreg(&s, BLK_XLPORT0 + i, HR2_XLPORT_LED_CHAIN_CONFIG_OFFS, 6);
	/* _soc_hu2_power_Optimize (:3950) */
	RMW_F(&s, BLK_TOP, TOP_CLOCKING_ENFORCE_PSG, HR2_TOP_CLOCKING_ENFORCE_PSG_OFFS, CLK_ENFORCE_XLPORT, 0);
	for (i = 0; i < cfg->nxl; i++) {		/* unused XLPORT block: power down */
		blk = BLK_XLPORT0 + i;
		if (!blk_on(cfg, blk) || rreg(&s, blk, HR2_XLPORT_ENABLE_REG_OFFS))
			continue;
		wreg(&s, blk, HR2_XLPORT_POWER_SAVE_OFFS, HR2_XLPORT_POWER_SAVE_XPORT_CORE0_MASK);
		rmw(&s, blk, HR2_XLPORT_XGXS0_CTRL_REG_OFFS, HR2_XLPORT_XGXS0_CTRL_REG_TSCCLK_EN_MASK,
		    HR2_XLPORT_XGXS0_CTRL_REG_PWRDWN_MASK | HR2_XLPORT_XGXS0_CTRL_REG_IDDQ_MASK);
	}
	return s.bad;
}

/* ---- A9: _soc_hu2_tdm_init (:3200) + the head of soc_hurricane2_mmu_init (:3478-3501) ---- */

/* hu2_tdm_cascade[75] (:3253-3270): physical ports; BCM53344 with config 1/10/11 (:3363-3369); 63 = idle slot */
static const u8 hu2_tdm_cascade[] = {
	2, 14, 26, 28, 30, 32,
	3, 15, 26, 28, 30, 32,
	4, 16, 26, 28, 30, 32,
	5, 17, 26, 28, 30, 32,
	0,
	6, 18, 26, 28, 30, 32,
	7, 19, 26, 28, 30, 32,
	8, 20, 26, 28, 30, 32,
	9, 21, 26, 28, 30, 32,
	63,
	10, 22, 26, 28, 30, 32,
	11, 23, 26, 28, 30, 32,
	12, 24, 26, 28, 30, 32,
	13, 25, 26, 28, 30, 32,
	63,
};

#define TDM_IDLE		63
#define TDM_WRAP_PTR_LOAD	83	/* :3326 pointer while the table is rewritten, table disabled */
#define MEM_FIELD(m, f)	GENMASK(HR2_MEM_##m##_##f##_BP + HR2_MEM_##m##_##f##_LEN - 1, HR2_MEM_##m##_##f##_BP)
#define SDK_CMICM_CREDITS	32	/* :3499 */

int bcm_hr2_tdm_init(struct bcm_cmic_unit *u, const struct bcm_hr2_cfg *cfg)
{
	struct sdk s = { u };
	const unsigned int n = ARRAY_SIZE(hu2_tdm_cascade);
	unsigned int i;
	u32 val;

	if (cfg->config_id != 1 && cfg->config_id != 10 && cfg->config_id != 11)
		return 1;
	rmw(&s, BLK_IPIPE, HR2_IARB_TDM_CONTROL_OFFS, HR2_IARB_TDM_CONTROL_DISABLE_MASK | HR2_IARB_TDM_CONTROL_TDM_WRAP_PTR_MASK,
	    HR2_IARB_TDM_CONTROL_DISABLE_MASK | FIELD_PREP(HR2_IARB_TDM_CONTROL_TDM_WRAP_PTR_MASK, TDM_WRAP_PTR_LOAD));
	for (i = 0; i < n; i++) {
		u32 phys = hu2_tdm_cascade[i];
		int port = phys != TDM_IDLE && phys < cfg->nphys ? cfg->p2l[phys] : TDM_IDLE;

		put(&s, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, HR2_MEM_IARB_TDM_TABLE_BASE + i,
		    FIELD_PREP(MEM_FIELD(IARB_TDM_TABLE, PORT_NUM), phys));
		put(&s, BCM_SCHAN_WRITE_MEM, BLK_MMU, HR2_MEM_MMU_ARB_TDM_TABLE_BASE + i,
		    FIELD_PREP(MEM_FIELD(MMU_ARB_TDM_TABLE, PORT_NUM), port != -1 ? port : TDM_IDLE) |
		    (i == n - 1 ? FIELD_PREP(MEM_FIELD(MMU_ARB_TDM_TABLE, WRAP_EN), 1) : 0));
	}
	wreg(&s, BLK_IPIPE, HR2_IARB_TDM_CONTROL_OFFS, FIELD_PREP(HR2_IARB_TDM_CONTROL_TDM_WRAP_PTR_MASK, n - 1));
	/* CFAPCONFIG.CFAPPOOLSIZE = last MMU_CFAP index, written only when it differs (:3480-3488) */
	val = rreg(&s, BLK_MMU, HR2_CFAPCONFIG_OFFS);
	if (FIELD_GET(HR2_CFAPCONFIG_CFAPPOOLSIZE_MASK, val) != HR2_MEM_MMU_CFAP_INDEX_MAX)
		wreg(&s, BLK_MMU, HR2_CFAPCONFIG_OFFS, (val & ~HR2_CFAPCONFIG_CFAPPOOLSIZE_MASK) |
		     FIELD_PREP(HR2_CFAPCONFIG_CFAPPOOLSIZE_MASK, HR2_MEM_MMU_CFAP_INDEX_MAX));
	RMW_F(&s, BLK_MMU, MISCCONFIG, HR2_MISCCONFIG_OFFS, SKIDMARKER, 3);
	wreg(&s, BLK_IPIPE, HR2_IP_TO_CMICM_CREDIT_TRANSFER_OFFS,
	     HR2_IP_TO_CMICM_CREDIT_TRANSFER_TRANSFER_ENABLE_MASK |
	     FIELD_PREP(HR2_IP_TO_CMICM_CREDIT_TRANSFER_NUM_OF_CREDITS_MASK, SDK_CMICM_CREDITS));
	return s.bad;
}
