// SPDX-License-Identifier: GPL-2.0+
/*
 * DDR 667 -> 800 MHz in place, run from SRAM with DRAM in self-refresh (docs/ddr-fixup.md, #217). UNTESTED.
 * The SRAM routine is position independent like sram_clk.c: no globals, no libgcc, no DRAM access while in self-refresh.
 */

#include <command.h>
#include <cpu_func.h>
#include <errno.h>
#include <vsprintf.h>
#include <asm/io.h>
#include "us48_ddr.h"
#include "us48_ddr800_tab.h"

#define SRAM_TEXT __attribute__((section(".text.us48_ddr"), __noinline__, aligned(16)))
#define RD(a)	(*(volatile u32 *)(a))
#define WR(a, v) (*(volatile u32 *)(a) = (v))
typedef volatile struct us48_ddr_area vdarea_t;

/*
 * Wait limits in us, from global-timer ticks. Expiry = step code + elapsed ticks in the area, then rollback.
 * SR entry: idle count ~1 us + tCKESR, expected < 10 us (I), x5.
 * PLL lock (XGPLL, PHY): expected ~100 us (I; vendor loops are unbounded), x2.5.
 * Controller init-complete after START: SR exit ~1 us, a full init is 180 + 450 us (CTL_03/04), x1.6 of that.
 * VDL calibration: expected < 100 us (I; vendor loop is 5120 reads), x2.5.
 */
#define T_SR_US		50
#define T_PLL_US	250
#define T_INIT_US	1000
#define T_VDL_US	250
#define T_LP_STABLE_US	2	/* LP_STATE must hold this long to count as entered */

/* Must stay first in the section: marks the start of the code to copy */
SRAM_TEXT void us48_ddr_sram_start(void)
{
}

static inline __attribute__((always_inline)) u32 pat(u32 a)
{
	return (a * 0x9e3779b1u) ^ 0x5a5aa5a5u;
}

static inline __attribute__((always_inline)) int wait_bits(vdarea_t *ar, u32 addr, u32 mask, u32 val, u32 us)
{
	u32 t0 = RD(A9_GT_LO), lim = us * ar->ticks_per_us, v;

	for (;;) {
		v = RD(addr);
		if ((v & mask) == val)
			return 1;
		if (RD(A9_GT_LO) - t0 > lim)
			break;
	}
	ar->fail_val = v;
	ar->elapsed_ticks = RD(A9_GT_LO) - t0;
	return 0;
}

/* Sequence as [DL] change_ddr_clock(): hold, release reset, wait lock, release post-divider reset */
static inline __attribute__((always_inline)) int xg_prog(vdarea_t *ar, const volatile u32 *v)
{
	u32 hold = (XG_CTRL1_BASE | XG_CTRL1_SWOVWR) & ~(XG_CTRL1_POST_RESETB | XG_CTRL1_RESETB);
	int ok;

	WR(XG_CTRL4, (RD(XG_CTRL4) & ~0xff) | (v[2] & 0xff));
	WR(XG_CTRL0, v[0]);
	WR(XG_CTRL2, v[1]);
	WR(XG_CTRL1, hold);
	WR(XG_CTRL1, hold | XG_CTRL1_RESETB);
	ok = wait_bits(ar, XG_STATUS, BIT(31), BIT(31), T_PLL_US);
	WR(XG_CTRL1, hold | XG_CTRL1_RESETB | XG_CTRL1_POST_RESETB);
	return ok;
}

/* Returns 0 or the DDRFIX_ step that failed. use_old = write back the values found at entry */
static SRAM_TEXT int bring_up(vdarea_t *ar, const volatile u32 *xg, int use_old)
{
	u32 i, v;

	WR(DDR_CTL_START, RD(DDR_CTL_START) & ~1);
	if (!xg_prog(ar, xg))
		return DDRFIX_XGPLL;
	WR(DDR_PHY_PLL_CONFIG, RD(DDR_PHY_PLL_CONFIG) | 2);
	WR(DDR_PHY_PLL_CONFIG, RD(DDR_PHY_PLL_CONFIG) & ~2);
	if (!wait_bits(ar, DDR_PHY_PLL_STATUS, 1, 1, T_PLL_US))
		return DDRFIX_PHYPLL;
	for (i = 0; i < ar->nctl; i++) {
		v = use_old ? ar->ctl_old[i] : ar->ctl[i][1];
		if (ar->ctl[i][0] == 0)
			v &= ~1;
		WR(DDR_CTL(ar->ctl[i][0]), v);
	}
	WR(DDR_CTL_SREXIT, RD(DDR_CTL_SREXIT) | BIT(16));	/* START exits self-refresh instead of a full init */
	WR(DDR_CTL_INT_ACK, 0x3ffffff);
	if (RD(DDR_CTL_INT) & DDR_INT_INIT_DONE) {		/* a stale flag would pass the wait below */
		ar->fail_val = RD(DDR_CTL_INT);
		return DDRFIX_CTL_INIT;
	}
	WR(DDR_CTL_START, RD(DDR_CTL_START) | 1);
	if (!wait_bits(ar, DDR_CTL_INT, DDR_INT_INIT_DONE, DDR_INT_INIT_DONE, T_INIT_US))
		return DDRFIX_CTL_INIT;
	WR(DDR_PHY_ZQ_PVT, 1 << 20);
	WR(DDR_PHY_VDL_CAL, 0x101);
	if (!wait_bits(ar, DDR_PHY_VDL_STATUS, 1, 1, T_VDL_US))
		return DDRFIX_VDL;
	for (i = 0; i < ar->npair; i++)
		WR(ar->pair[i][0], use_old ? ar->pair_old[i] : ar->pair[i][1]);
	return 0;
}

/* check_old: the pattern left by the caller must have survived. Then the inverse must write and read back. 1 = fail */
static SRAM_TEXT int test_win(vdarea_t *ar, u32 base, int check_old)
{
	u32 i, a;

	for (i = 0; check_old && i < DDR_TEST_WORDS; i++) {
		a = base + 4 * i;
		if (RD(a) != pat(a)) {
			ar->fail_val = a;
			return 1;
		}
	}
	for (i = 0; i < DDR_TEST_WORDS; i++) {
		a = base + 4 * i;
		WR(a, ~pat(a));
	}
	for (i = 0; i < DDR_TEST_WORDS; i++) {
		a = base + 4 * i;
		if (RD(a) != ~pat(a)) {
			ar->fail_val = a;
			return 1;
		}
	}
	return 0;
}

SRAM_TEXT int us48_ddr_sram_fixup(struct us48_ddr_area *arg)
{
	vdarea_t *ar = arg;
	u32 i, t0, s, lp32, lp35, active;
	int step;

	if (ar->magic != US48_DDR_MAGIC || ar->nctl > US48_DDR_MAX_CTL || ar->npair > US48_DDR_MAX_PAIR ||
	    !ar->ticks_per_us) {
		ar->step = DDRFIX_BADCMD;
		return DDRFIX_BADCMD;
	}
	ar->step = 0;
	ar->rb = 0;
	WR(A9_GT_CTRL, RD(A9_GT_CTRL) | 1);
	t0 = RD(A9_GT_LO);
	for (i = 0; i < 64 && RD(A9_GT_LO) == t0; i++)
		;
	if (RD(A9_GT_LO) == t0) {
		ar->step = DDRFIX_TIMER;
		return DDRFIX_TIMER;
	}

	/* nothing has changed yet if the pattern is already gone */
	for (i = 0; i < DDR_TEST_WORDS; i++)
		if (RD(DDR_TEST_A + 4 * i) != pat(DDR_TEST_A + 4 * i) ||
		    RD(DDR_TEST_B + 4 * i) != pat(DDR_TEST_B + 4 * i)) {
			ar->step = DDRFIX_PRETEST;
			return DDRFIX_PRETEST;
		}

	lp32 = RD(DDR_CTL_LP);
	lp35 = RD(DDR_CTL_LP_IDLE);
	active = lp32 & 0x3f;
	ar->lp_active = active;
	WR(DDR_CTL_LP_IDLE, 2);
	WR(DDR_CTL_LP, (lp32 & ~DDR_LP_ENTRY_MASK) | DDR_LP_ENTRY_SR);
	/* in self-refresh = LP_STATE left the active value and held it; no DRAM access from here until restored */
	t0 = RD(A9_GT_LO);
	for (;;) {
		s = RD(DDR_CTL_LP) & 0x3f;
		if (s != active) {
			i = RD(A9_GT_LO);
			while (RD(A9_GT_LO) - i < T_LP_STABLE_US * ar->ticks_per_us)
				;
			if ((RD(DDR_CTL_LP) & 0x3f) == s)
				break;
		}
		if (RD(A9_GT_LO) - t0 > T_SR_US * ar->ticks_per_us) {
			ar->fail_val = s;
			ar->elapsed_ticks = RD(A9_GT_LO) - t0;
			WR(DDR_CTL_LP, lp32);
			WR(DDR_CTL_LP_IDLE, lp35);
			ar->step = DDRFIX_SR_ENTRY;
			return DDRFIX_SR_ENTRY;
		}
	}
	ar->lp_sr = s;

	step = bring_up(ar, ar->xg_new, 0);
	if (!step && test_win(ar, DDR_TEST_A, 1))
		step = DDRFIX_POSTTEST;
	if (!step && test_win(ar, DDR_TEST_B, 1))
		step = DDRFIX_POSTTEST;
	if (step) {
		/* roll back: 667 clock, timings and shmoo values as found, then prove DRAM works */
		ar->step = step;
		ar->rb = 2;
		if (!bring_up(ar, ar->xg_old, 1) && !test_win(ar, DDR_TEST_A, 0) && !test_win(ar, DDR_TEST_B, 0))
			ar->rb = 1;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	return ar->step;
}

/* Must stay last in the section: marks the end of the code to copy */
SRAM_TEXT void us48_ddr_sram_end(void)
{
}

/* DDR side from here: lives in DRAM, runs before and after the SRAM routine only */

/* .data: written before relocation, where .bss overlays .rel.dyn (as the status words in board.c) */
static struct {
	int mhz, status;
	u32 step, rb, fail_val, ticks, tpu, lp_a, lp_s;
} us48_ddr_res __section(".data");

int us48_ddr_fixup(int mhz, u32 periph_hz)
{
	vdarea_t *ar = (vdarea_t *)(US48_DDR_SRAM + US48_DDR_AREA_OFF);
	volatile u32 *dst = (volatile u32 *)US48_DDR_SRAM, *w = (volatile u32 *)ar;
	const u32 *src = (const u32 *)((uintptr_t)us48_ddr_sram_start & ~1UL);
	uintptr_t size = ((uintptr_t)us48_ddr_sram_end & ~1UL) - (uintptr_t)src;
	u32 old0 = readl(XG_CTRL0), old2 = readl(XG_CTRL2), old4 = readl(XG_CTRL4), i, cpsr, ret;
	int (*fn)(struct us48_ddr_area *);
	register struct us48_ddr_area *r0 __asm__("r0") = (struct us48_ddr_area *)ar;

	us48_ddr_res.mhz = mhz;
	if (mhz == 667)
		return us48_ddr_res.status = 1;
	if ((old4 & 0xff) == XG_NDIV_800 && (old2 & 0xff) == XG_CH1_800)
		return us48_ddr_res.status = 3;
	if ((old4 & 0xff) != XG_NDIV_667 || (old2 & 0xff) != XG_CH1_667 || !periph_hz)
		return us48_ddr_res.status = -EINVAL;	/* not the stock 667 row, or no timer rate */
	if (size > US48_DDR_CODE_MAX || US48_DDR800_CTL_N > US48_DDR_MAX_CTL ||
	    US48_DDR800_PAIRS_N > US48_DDR_MAX_PAIR)
		return us48_ddr_res.status = -E2BIG;

	for (i = 0; i < DDR_TEST_WORDS; i++) {
		writel(pat(DDR_TEST_A + 4 * i), DDR_TEST_A + 4 * i);
		writel(pat(DDR_TEST_B + 4 * i), DDR_TEST_B + 4 * i);
	}
	for (i = 0; i < sizeof(*ar) / 4; i++)
		w[i] = 0;
	ar->magic = US48_DDR_MAGIC;
	ar->ticks_per_us = periph_hz / 1000000;
	ar->nctl = US48_DDR800_CTL_N;
	ar->npair = US48_DDR800_PAIRS_N;
	ar->xg_old[0] = old0;
	ar->xg_old[1] = old2;
	ar->xg_old[2] = old4;
	ar->xg_new[0] = XG_CTRL0_800;
	ar->xg_new[1] = (old2 & ~0xff) | XG_CH1_800;
	ar->xg_new[2] = (old4 & ~0xff) | XG_NDIV_800;
	for (i = 0; i < US48_DDR800_CTL_N; i++) {
		ar->ctl[i][0] = us48_ddr800_ctl[i][0];
		ar->ctl[i][1] = us48_ddr800_ctl[i][1];
		ar->ctl_old[i] = readl(DDR_CTL(us48_ddr800_ctl[i][0]));
	}
	for (i = 0; i < US48_DDR800_PAIRS_N; i++) {
		ar->pair[i][0] = us48_ddr800_pairs[i][0];
		ar->pair[i][1] = us48_ddr800_pairs[i][1];
		ar->pair_old[i] = readl(us48_ddr800_pairs[i][0]);
	}
	/* word copies only: SRAM is device memory (sram.md) */
	for (i = 0; i < size / 4; i++)
		dst[i] = src[i];
	flush_dcache_all();
	invalidate_icache_all();
	fn = (int (*)(struct us48_ddr_area *))(US48_DDR_SRAM + (uintptr_t)us48_ddr_sram_fixup -
					       (uintptr_t)us48_ddr_sram_start);

	/* the stack moves to SRAM too: the DRAM stack is unreachable in self-refresh */
	__asm__ volatile("mrs %0, cpsr\n cpsid if" : "=r"(cpsr)::"memory");
	__asm__ volatile("mov r4, sp\n mov sp, %[sp]\n blx %[fn]\n mov sp, r4"
			 : "+r"(r0)
			 : [sp] "r"(US48_DDR_STACK_TOP), [fn] "r"(fn)
			 : "r1", "r2", "r3", "r4", "r12", "lr", "memory", "cc");
	__asm__ volatile("msr cpsr_c, %0" ::"r"(cpsr) : "memory");

	us48_ddr_res.step = ar->step;
	us48_ddr_res.rb = ar->rb;
	us48_ddr_res.fail_val = ar->fail_val;
	us48_ddr_res.ticks = ar->elapsed_ticks;
	us48_ddr_res.tpu = ar->ticks_per_us;
	us48_ddr_res.lp_a = ar->lp_active;
	us48_ddr_res.lp_s = ar->lp_sr;
	ret = ar->step;
	return us48_ddr_res.status = ret ? -(int)ret : 2;
}

void us48_ddr_report(void)
{
	printf("ddr: US48_DDR_MHZ=%d status=%d rb=%u XG ndiv %u ch1 %u LP_STATE active %02x sr %02x\n",
	       us48_ddr_res.mhz, us48_ddr_res.status, us48_ddr_res.rb, readl(XG_CTRL4) & 0xff,
	       readl(XG_CTRL2) & 0xff, us48_ddr_res.lp_a, us48_ddr_res.lp_s);
	if (us48_ddr_res.status < 0)
		printf("ddr: failed at step %u, last value %08x, waited %u us (%s)\n", us48_ddr_res.step,
		       us48_ddr_res.fail_val, us48_ddr_res.tpu ? us48_ddr_res.ticks / us48_ddr_res.tpu : 0,
		       us48_ddr_res.rb == 1 ? "667 restored" : us48_ddr_res.rb == 2 ? "restore FAILED" :
		       "unchanged");
}

static int do_ddr(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	us48_ddr_report();
	printf("ddr: CTL_32 %08x CTL_35 %08x PHY PLL_STATUS %08x XG_STATUS %08x\n", readl(DDR_CTL_LP),
	       readl(DDR_CTL_LP_IDLE), readl(DDR_PHY_PLL_STATUS), readl(XG_STATUS));
	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(ddr, 1, 0, do_ddr, "DDR fixup status", "");
