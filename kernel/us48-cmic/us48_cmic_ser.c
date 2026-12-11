// SPDX-License-Identifier: GPL-2.0
/*
 * Table parity / ECC error detection (detect only, #219, docs/ser.md): enables the *_PARITY_CONTROL / *_INTR_ENABLE /
 * MMU mask set the way stock init phase A6 does, then decodes + counts + clears what CMIC IRQ_STAT2 reports.
 * Tables: us48_ser_tables.h (scripts/gen_ser_tables.py). No correction writes here.
 */
#include <linux/ethtool.h>
#include <linux/jiffies.h>
#include <linux/ratelimit.h>
#include <linux/workqueue.h>
#include <linux/moduleparam.h>
#include <linux/netdevice.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/slab.h>

#include "bcm_cmic.h"
#include "us48_cmic.h"
#include "us48_ser_tables.h"

#define BLK_MMU		12
#define NFLAT		96	/* all tables x blocks: 12 + 22 + 8 + 18 + 11 + 2 x 9 = 89 */
#define POLL_MS		100	/* STAT2 is level and stays set until cleared: latency only delays the log line */
#define SWEEP_EVERY	10	/* polls: read every group status too, to catch a STAT2 that did not rise */
#define STORM_PER_S	32	/* events of one table per second before its group bit is masked */

static bool ser_detect = true;
module_param(ser_detect, bool, 0444);
MODULE_PARM_DESC(ser_detect, "1 (default) = enable table parity/ECC reporting and count errors (#219); 0 = off, chip left as the init wrote it");
static bool ser_irq;
module_param(ser_irq, bool, 0444);
MODULE_PARM_DESC(ser_irq, "1 = unit 1 also unmasks CMC0 PCIE_IRQ_MASK2 (INTx) and handles STAT2 there; default 0 = poll only. Unit 0 route is unknown: always poll");

struct us48_ser {
	struct us48_cmic *u;
	struct delayed_work work;
	struct ratelimit_state rl;
	bool stop;
	bool irq;			/* MASK2 unmasked, handler hook live */
	bool irq_off;			/* MASK2 left masked after a stuck status */
	u32 cmic_bits;			/* STAT2 bits of the groups enabled */
	u32 en[ARRAY_SIZE(ser_groups)][2];	/* group enable value in force, per group and block */
	u32 cnt[NFLAT];
	u32 last[NFLAT];
	u16 win[NFLAT];
	DECLARE_BITMAP(masked, NFLAT);
	unsigned long win_end;
	unsigned int tick;
	u32 events, dbl, multi, irqs, stat2_miss, io_err, stuck;
};

static struct us48_ser *ser_units[2];

static u32 fld(u32 v, u8 lo, u8 w)
{
	return (v >> lo) & (w >= 32 ? ~0U : BIT(w) - 1);
}

static int gbase(int g)
{
	int i, n = 0;

	for (i = 0; i < g; i++)
		n += ser_groups[i].ntab * ser_groups[i].nblk;
	return n;
}

static int rd1(struct us48_ser *s, u32 blk, u32 addr, u32 *v)
{
	int ret = us48_sbus(s->u, BCM_SCHAN_READ_REG, blk, addr, v, 1);

	if (ret)
		s->io_err++;
	return ret;
}

static int wr1(struct us48_ser *s, u32 blk, u32 addr, u32 v)
{
	int ret = us48_sbus(s->u, BCM_SCHAN_WRITE_REG, blk, addr, &v, 1);

	if (ret)
		s->io_err++;
	return ret;
}

static bool blk_usable(struct us48_cmic *u, u8 blk)
{
	return !(blk == 5 && u->xe_off);	/* powered-down XLPORT0: no S-channel answer, errors there are moot */
}

static void report(struct us48_ser *s, const struct ser_grp *g, int bi, int ti, const char *what, u32 idx, bool multi)
{
	const struct ser_tbl *t = &g->tab[ti];
	int f = gbase(g - ser_groups) + bi * g->ntab + ti;

	s->cnt[f]++;
	s->last[f] = idx;
	s->events++;
	if (multi)
		s->multi++;
	if (__ratelimit(&s->rl))
		dev_err(s->u->dev, "ser: %s blk%u %s: %s entry %u%s\n", g->name, g->blk[bi], t->name, what, idx,
			multi ? " (multiple errors)" : "");
	if (++s->win[f] > STORM_PER_S && !test_and_set_bit(f, s->masked)) {
		s->en[g - ser_groups][bi] &= ~BIT(t->en_bit);
		dev_err(s->u->dev, "ser: %s blk%u %s: more than %u errors in 1 s, reporting masked until reload\n",
			g->name, g->blk[bi], t->name, STORM_PER_S);
	}
}

static void decode(struct us48_ser *s, const struct ser_grp *g, int bi, int ti)
{
	const struct ser_tbl *t = &g->tab[ti];
	u8 blk = g->blk[bi];
	u32 v, p;
	int i, b;

	switch (t->type) {
	case SER_PARITY:
	case SER_ECC:
		if (rd1(s, blk, t->st[0].addr, &v))
			return;
		if (!fld(v, t->st[0].err_lo, t->st[0].err_w)) {
			if (__ratelimit(&s->rl))
				dev_err(s->u->dev, "ser: %s blk%u %s: status bit set, table status empty\n", g->name, blk, t->name);
			s->stuck++;
		} else {
			bool dbl = t->st[0].dbl != 0xff && (v >> t->st[0].dbl) & 1;

			if (dbl)
				s->dbl++;
			report(s, g, bi, ti, t->type == SER_ECC ? (dbl ? "double-bit ECC" : "single-bit ECC") : "parity",
			       fld(v, t->st[0].idx_lo, t->st[0].idx_w), (v >> t->st[0].multi) & 1);
		}
		wr1(s, blk, t->st[0].addr, 0);
		break;
	case SER_DUAL:
		for (i = 0; i < 2; i++) {
			const struct ser_st *st = &t->st[i];

			if (!st->addr || rd1(s, blk, st->addr, &v))
				continue;
			p = fld(v, st->err_lo, st->err_w);
			for (b = 0; b < st->err_w; b++)
				if (p & BIT(b))	/* entry = bucket * size * 2 + bit + half * size (hurricane2.c dual parity) */
					report(s, g, bi, ti, "parity", fld(v, st->idx_lo, st->idx_w) * st->err_w * 2 + b + i * st->err_w,
					       (v >> st->multi) & 1);
			wr1(s, blk, st->addr, 0);
		}
		break;
	case SER_E2EFC:
	case SER_IPMC:
		if (rd1(s, blk, t->ptr, &v))
			return;
		if (t->type == SER_E2EFC && !fld(v, t->inst_lo, t->inst_w)) {
			s->stuck++;
			return;
		}
		report(s, g, bi, ti, "parity", fld(v, t->ptr_lo, t->ptr_w), false);
		break;
	default:	/* MMU CBP/CFAP/CCP/XQ/IPMC-over-limit: the chip gives no index */
		report(s, g, bi, ti, "asserted", 0, false);
		break;
	}
}

/* One group on one block: decode every set status bit, clear the sources, re-arm the group bits (hurricane2.c:1490). */
static void scan_block(struct us48_ser *s, int gi, int bi, bool sweep, u32 stat2)
{
	const struct ser_grp *g = &ser_groups[gi];
	u32 gs, en, rearm = 0;
	int ti;

	if (!blk_usable(s->u, g->blk[bi]) || rd1(s, g->blk[bi], g->st, &gs))
		return;
	if (!gs)
		return;
	if (sweep && !(stat2 & (g->cpi << bi)))
		s->stat2_miss++;
	for (ti = 0; ti < g->ntab; ti++) {
		const struct ser_tbl *t = &g->tab[ti];

		if (t->type == SER_OAM || !(gs & BIT(t->st_bit)))
			continue;
		decode(s, g, bi, ti);
		rearm |= BIT(t->en_bit);
	}
	if (g->blk[0] == BLK_MMU)
		wr1(s, g->blk[bi], g->st, 0);
	/* clear then set the group bits: the chip re-latches on the next error only after that */
	if (!rd1(s, g->blk[bi], g->en, &en)) {
		wr1(s, g->blk[bi], g->en, en & ~rearm);
		wr1(s, g->blk[bi], g->en, (en | rearm) & (s->en[gi][bi] | ~rearm));
	}
}

static void ser_work(struct work_struct *w)
{
	struct us48_ser *s = container_of(w, struct us48_ser, work.work);
	struct us48_cmic *u = s->u;
	bool sweep = !(++s->tick % SWEEP_EVERY);
	u32 stat2 = ioread32(u->cmic + SER_CMIC_STAT2) & s->cmic_bits;
	int gi, bi;

	if (time_after(jiffies, s->win_end)) {
		memset(s->win, 0, sizeof(s->win));
		s->win_end = jiffies + HZ;
	}
	if (stat2 || sweep) {
		for (gi = 0; gi < ARRAY_SIZE(ser_groups); gi++)
			for (bi = 0; bi < ser_groups[gi].nblk; bi++)
				if (sweep || (stat2 & (ser_groups[gi].cpi << bi)))
					scan_block(s, gi, bi, sweep, stat2);
		if (stat2 && (ioread32(u->cmic + SER_CMIC_STAT2) & s->cmic_bits) && !s->irq_off && s->irq) {
			s->irq_off = true;
			s->stuck++;
			dev_err(u->dev, "ser: STAT2 %#x still set after the scan, INTx left masked (polling continues)\n",
				ioread32(u->cmic + SER_CMIC_STAT2) & s->cmic_bits);
		}
	}
	if (s->irq && !s->irq_off)
		iowrite32(s->cmic_bits, u->cmic + SER_CMIC_PCIE_MASK2);
	if (!READ_ONCE(s->stop))
		schedule_delayed_work(&s->work, msecs_to_jiffies(POLL_MS));
}

/* Unit 1 INTx hook (shared line, called from the DMA handler): mask the source, decode in the work. */
bool us48_ser_irq(struct us48_cmic *u)
{
	struct us48_ser *s = READ_ONCE(u->ser);

	if (!s || !s->irq || !(ioread32(u->cmic + SER_CMIC_STAT2) & ioread32(u->cmic + SER_CMIC_PCIE_MASK2)))
		return false;
	iowrite32(0, u->cmic + SER_CMIC_PCIE_MASK2);
	ioread32(u->cmic + SER_CMIC_PCIE_MASK2);	/* posted write: the deassert must reach the root complex before we return */
	s->irqs++;
	mod_delayed_work(system_wq, &s->work, 0);
	return true;
}

static void enable_all(struct us48_ser *s)
{
	struct us48_cmic *u = s->u;
	u32 v;
	int gi, bi, ti;

	for (gi = 0; gi < ARRAY_SIZE(ser_groups); gi++) {
		const struct ser_grp *g = &ser_groups[gi];

		for (bi = 0; bi < g->nblk; bi++) {
			u32 en = 0;

			if (!blk_usable(u, g->blk[bi]))
				continue;
			for (ti = 0; ti < g->ntab; ti++) {
				const struct ser_tbl *t = &g->tab[ti];

				if (t->type == SER_OAM)	/* parity-unrelated OAM defect interrupts */
					continue;
				if (t->ctl && !rd1(s, g->blk[bi], t->ctl, &v))
					wr1(s, g->blk[bi], t->ctl,
					    (v & ~(fld(~0U, 0, t->ctl_w) << t->ctl_lo)) | 1U << t->ctl_lo);
				en |= BIT(t->en_bit);
			}
			s->en[gi][bi] = en;
			if (!wr1(s, g->blk[bi], g->en, en))
				s->cmic_bits |= g->cpi << bi;
		}
	}
	/* MMU: STAT_CLEAR pulse, then PARITY_CHECK_EN + E2EFC_PARITY_GEN_EN (hurricane2.c:818) */
	if (!rd1(s, BLK_MMU, SER_MISC, &v)) {
		wr1(s, BLK_MMU, SER_MISC, v | SER_MISC_E2EFC_PARITY_STAT_CLEAR);
		wr1(s, BLK_MMU, SER_MISC, (v | SER_MISC_PARITY_CHECK_EN | SER_MISC_E2EFC_PARITY_GEN_EN) &
		    ~SER_MISC_E2EFC_PARITY_STAT_CLEAR);
	}
}

void us48_ser_unit_init(struct us48_cmic *u)
{
	struct us48_ser *s;

	BUILD_BUG_ON(NFLAT < 89);
	if (!ser_detect) {
		dev_info(u->dev, "ser: detection off (ser_detect=0)\n");
		return;
	}
	s = devm_kzalloc(u->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return;
	s->u = u;
	ratelimit_state_init(&s->rl, 10 * HZ, 5);	/* 5 lines per 10 s; the count is in ethtool -S / ser_stats */
	INIT_DELAYED_WORK(&s->work, ser_work);
	s->win_end = jiffies + HZ;
	enable_all(s);
	if (!s->cmic_bits) {
		dev_err(u->dev, "ser: no group could be enabled (S-channel errors), detection off\n");
		return;
	}
	if (ser_irq && u->irq_mode == 2) {
		s->irq = true;
		iowrite32(s->cmic_bits, u->cmic + SER_CMIC_PCIE_MASK2);
	} else if (ser_irq) {
		dev_info(u->dev, "ser: ser_irq: no known GIC route for STAT2 on this unit, polling\n");
	}
	WRITE_ONCE(u->ser, s);
	ser_units[u->modid & 1] = s;
	schedule_delayed_work(&s->work, msecs_to_jiffies(POLL_MS));
	dev_info(u->dev, "ser: parity/ECC detection on, %u table groups, STAT2 mask %#x, %s\n",
		 (unsigned int)ARRAY_SIZE(ser_groups), s->cmic_bits, s->irq ? "INTx + poll" : "poll");
}

void us48_ser_unit_exit(struct us48_cmic *u)
{
	struct us48_ser *s = u->ser;

	if (!s)
		return;
	WRITE_ONCE(s->stop, true);
	if (s->irq) {
		iowrite32(0, u->cmic + SER_CMIC_PCIE_MASK2);
		ioread32(u->cmic + SER_CMIC_PCIE_MASK2);
		synchronize_irq(u->pcie_irq);
	}
	cancel_delayed_work_sync(&s->work);
	WRITE_ONCE(u->ser, NULL);
	ser_units[u->modid & 1] = NULL;
}

/* ---- visibility: ethtool -S of every port netdev, ser_stats / ser_events module parameters ---- */

static const char ser_str[][ETH_GSTRING_LEN] = {
	"ser_events", "ser_double_bit", "ser_multiple", "ser_irqs", "ser_stat2_missed", "ser_io_errors", "ser_stuck",
};

int us48_ser_get_sset_count(struct net_device *nd, int sset)
{
	return sset == ETH_SS_STATS ? ARRAY_SIZE(ser_str) : -EOPNOTSUPP;
}

void us48_ser_get_strings(struct net_device *nd, u32 sset, u8 *data)
{
	if (sset == ETH_SS_STATS)
		memcpy(data, ser_str, sizeof(ser_str));
}

void us48_ser_get_stats(struct net_device *nd, struct ethtool_stats *es, u64 *data)
{
	struct us48_port *p = netdev_priv(nd);
	struct us48_ser *s = READ_ONCE(p->u->ser);

	memset(data, 0, sizeof(ser_str));
	if (!s)
		return;
	data[0] = s->events;
	data[1] = s->dbl;
	data[2] = s->multi;
	data[3] = s->irqs;
	data[4] = s->stat2_miss;
	data[5] = s->io_err;
	data[6] = s->stuck;
}

static int ser_stats_get(char *buf, const struct kernel_param *kp)
{
	int n = 0, i, gi, bi, ti;

	for (i = 0; i < 2; i++) {
		struct us48_ser *s = READ_ONCE(ser_units[i]);

		if (!s)
			continue;
		n += sysfs_emit_at(buf, n, "unit %d: events %u double_bit %u multiple %u irqs %u stat2_missed %u io_errors %u stuck %u masked %d%s\n",
				   i, s->events, s->dbl, s->multi, s->irqs, s->stat2_miss, s->io_err, s->stuck,
				   bitmap_weight(s->masked, NFLAT), s->irq_off ? " intx_off" : "");
		for (gi = 0; gi < ARRAY_SIZE(ser_groups); gi++)
			for (bi = 0; bi < ser_groups[gi].nblk; bi++)
				for (ti = 0; ti < ser_groups[gi].ntab; ti++) {
					int f = gbase(gi) + bi * ser_groups[gi].ntab + ti;

					if (s->cnt[f])
						n += sysfs_emit_at(buf, n, "  %s blk%u %s: %u, last entry %u\n", ser_groups[gi].name,
								   ser_groups[gi].blk[bi], ser_groups[gi].tab[ti].name, s->cnt[f], s->last[f]);
				}
	}
	if (!n)
		n = sysfs_emit(buf, "off\n");
	return n;
}
static const struct kernel_param_ops ser_stats_ops = { .get = ser_stats_get };
module_param_cb(ser_stats, &ser_stats_ops, NULL, 0444);

/* "<unit0>/<unit1>" table error events, "off" when detection is not running (us48-health). */
static int ser_events_get(char *buf, const struct kernel_param *kp)
{
	struct us48_ser *s0 = READ_ONCE(ser_units[0]), *s1 = READ_ONCE(ser_units[1]);

	if (!s0 && !s1)
		return sysfs_emit(buf, "off\n");
	return sysfs_emit(buf, "%u/%u\n", s0 ? s0->events : 0, s1 ? s1->events : 0);
}
static const struct kernel_param_ops ser_events_ops = { .get = ser_events_get };
module_param_cb(ser_events, &ser_events_ops, NULL, 0444);
