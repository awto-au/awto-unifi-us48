/* SPDX-License-Identifier: GPL-2.0+ */
/* DDR 667 -> 800 fixup run from SRAM (docs/ddr-fixup.md, #217). UNTESTED on hardware. */
#ifndef US48_DDR_H
#define US48_DDR_H

#include <linux/types.h>

/* DDR controller (Denali CTL) and PHY, docs/ddr.md */
#define DDR_CTL(n)		(0x18010000 + 4 * (n))
#define DDR_CTL_START		DDR_CTL(0)	/* [0] START */
#define DDR_CTL_SREXIT		DDR_CTL(29)	/* [16] PWRUP_SREFRESH_EXIT */
#define DDR_CTL_LP		DDR_CTL(32)	/* [5:0] LP_STATE, [18:16] LP_AUTO_ENTRY_EN, [26:24] LP_AUTO_EXIT_EN */
#define DDR_CTL_LP_IDLE		DDR_CTL(35)	/* [7:0] LP_AUTO_SR_IDLE */
#define DDR_CTL_INT		DDR_CTL(89)	/* INT_STATUS, [8] init complete */
#define DDR_CTL_INT_ACK		DDR_CTL(90)
#define DDR_INT_INIT_DONE	BIT(8)
#define DDR_LP_ENTRY_SR		(2 << 16)	/* bit 1 = self-refresh (I: PD / SR / SR + gating) */
#define DDR_LP_ENTRY_MASK	(7 << 16)
#define DDR_PHY_PLL_STATUS	0x18010810	/* [0] LOCK */
#define DDR_PHY_PLL_CONFIG	0x18010814	/* [1] RESET */
#define DDR_PHY_ZQ_PVT		0x1801083c
#define DDR_PHY_VDL_CAL		0x18010848
#define DDR_PHY_VDL_STATUS	0x1801084c	/* [0] calibration done (as polled by [DL] ddr_init.c) */

/* XGPLL (DDR clock source): CK = 25 x NDIV x 2 / CH1_MDIV */
#define XG_CTRL0		0x1803fc1c	/* ch5 | ch4 | ch3 | ch0 mdiv, 8 bits each from bit 24 */
#define XG_CTRL1		0x1803fc20
#define XG_CTRL2		0x1803fc24	/* [7:0] ch1 mdiv (DDR CK), [27:20] ch2 */
#define XG_CTRL4		0x1803fc2c	/* [7:0] NDIV */
#define XG_STATUS		0x1803fc30	/* [31] lock */
#define XG_CTRL1_SWOVWR		BIT(27)
#define XG_CTRL1_POST_RESETB	BIT(26)
#define XG_CTRL1_RESETB		BIT(25)
#define XG_CTRL1_BASE		0x0660c000	/* reset value, as [DL] change_ddr_clock() */

/* Rows of [DL] ddr_clk_tab: 667 = {120, 30, 9, 0, 100, 15, 24}, 800 = {128, 32, 8, 0, 80, 16, 24} */
#define XG_NDIV_667		120
#define XG_CH1_667		9
#define XG_NDIV_800		128
#define XG_CH1_800		8
#define XG_CTRL0_800		(24 << 24 | 16 << 16 | 80 << 8 | 32)

#define A9_GT_CTRL		0x19020208	/* global timer, periph clock */
#define A9_GT_LO		0x19020200

/* Pattern windows in bank 1 (128 MiB at 0x68000000), clear of uboot-2 (0x04000000) and of the stock relocation */
#define DDR_TEST_A		0x68100000
#define DDR_TEST_B		0x6e000000
#define DDR_TEST_WORDS		256

/* SRAM: code [0, US48_DDR_CODE_MAX), area above it, stack top at 0x1b003ff0 (8-byte aligned) */
#define US48_DDR_SRAM		0x1b000000
#define US48_DDR_CODE_MAX	0x1400
#define US48_DDR_AREA_OFF	0x1400
#define US48_DDR_STACK_TOP	0x1b003ff0

#define US48_DDR_MAGIC		0x44445234	/* "DDR4" */
#define US48_DDR_MAX_CTL	160
#define US48_DDR_MAX_PAIR	96

/* Failure step codes (area->step) */
#define DDRFIX_OK		0
#define DDRFIX_BADCMD		1
#define DDRFIX_TIMER		2	/* global timer not counting */
#define DDRFIX_PRETEST		3	/* pattern written before SR does not read back */
#define DDRFIX_SR_ENTRY		4	/* LP_STATE never left the active value */
#define DDRFIX_XGPLL		5
#define DDRFIX_PHYPLL		6
#define DDRFIX_CTL_INIT		7	/* init-complete after START */
#define DDRFIX_VDL		8
#define DDRFIX_POSTTEST		9	/* pattern changed over SR or 800 write/read failed */

/* area->rb: 0 = no rollback needed, 1 = 667 restored and tested, 2 = restore failed */
struct us48_ddr_area {
	u32 magic;
	u32 step;		/* DDRFIX_*, 0 = success */
	u32 rb;
	u32 fail_val;		/* last value read by the failing wait or test */
	u32 elapsed_ticks;	/* global timer ticks the failing wait ran */
	u32 lp_active;		/* LP_STATE before SR entry */
	u32 lp_sr;		/* LP_STATE seen in SR */
	u32 ticks_per_us;	/* global timer ticks per us, set by the caller */
	u32 nctl, npair;
	u32 xg_new[3];		/* XG_CTRL0, CTRL2, CTRL4 for the target */
	u32 xg_old[3];		/* same, as found */
	u32 pad[3];
	u32 ctl[US48_DDR_MAX_CTL][2];		/* (index, value) for 800 */
	u32 ctl_old[US48_DDR_MAX_CTL];		/* current value of each index */
	u32 pair[US48_DDR_MAX_PAIR][2];		/* (reg, value) for 800 */
	u32 pair_old[US48_DDR_MAX_PAIR];
};

void us48_ddr_sram_start(void);
int us48_ddr_sram_fixup(struct us48_ddr_area *ar);
void us48_ddr_sram_end(void);

/* mhz 667 = no change, 800 = fixup. Returns 1 no change, 2 switched, 3 already at target, <0 failed (see us48_ddr_report) */
int us48_ddr_fixup(int mhz, u32 periph_hz);
void us48_ddr_report(void);

#endif
