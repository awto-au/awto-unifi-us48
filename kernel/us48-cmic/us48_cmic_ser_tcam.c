// SPDX-License-Identifier: GPL-2.0
/*
 * TCAM soft-error (SER) engine: stock setup replay + detect-only error poll (docs/ser-tcam.md, #224).
 * Setup data is generated from the stock trace (scripts/gen_ser_tcam.py). Off by default (ser_tcam=0).
 */
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "us48_cmic.h"
#include "us48_cmic_ser_tcam_data.h"

static bool ser_tcam;
module_param(ser_tcam, bool, 0444);
MODULE_PARM_DESC(ser_tcam, "1 = enable the TCAM SER engine at cold init (stock sequence) and poll its error ring; 0 (default) = untouched (#224)");

/* Latency of a TCAM error report is not critical; one 2-register S-channel read per period. */
static unsigned int ser_tcam_poll_ms = 1000;
module_param(ser_tcam_poll_ms, uint, 0444);
MODULE_PARM_DESC(ser_tcam_poll_ms, "SER error ring poll period in ms, 100..60000 (default 1000)");

/* Write 0 to SER_ERROR_n after reading a result so the next error can latch; not in the stock trace, validate on the board. */
static bool ser_tcam_ack;
module_param(ser_tcam_ack, bool, 0444);
MODULE_PARM_DESC(ser_tcam_ack, "1 = clear SER_ERROR_0/1 after each decoded result (unsourced, needs board validation); 0 (default) = report only changes");

struct ser_unit {
	struct us48_cmic *u;
	struct delayed_work work;
	bool armed;			/* setup completed for this unit */
	bool run;
	u32 cnt[SER_NRANGES + 1];	/* per range; last = range index outside the table */
	u32 total, fail_1b, fail_other, missed;
	u64 last[2];			/* last decoded result per ring, for report-only dedup */
};

static struct ser_unit ser_u[2];
static DEFINE_SPINLOCK(ser_lock);	/* counters vs the sysfs reader */

int us48_ser_tcam_cold(struct device *dev, struct bcm_cmic_unit *cu, int unit)
{
	u32 d[SER_MEMORY_WORDS];
	size_t i;
	int ret;

	if (!ser_tcam)
		return 0;
	for (i = 0; i < ARRAY_SIZE(ser_setup); i++) {
		const struct ser_op *o = &ser_setup[i];
		u32 n;

		if (!o->mem) {
			u32 v = o->b;

			ret = bcm_cmic_schan_op(cu, BCM_SCHAN_WRITE_REG, SER_BLK, o->a, &v, 1, NULL);
			if (ret)
				goto err;
			continue;
		}
		for (n = 0; n < o->b; n++) {
			memset(d, 0, sizeof(d));
			ret = bcm_cmic_schan_op(cu, BCM_SCHAN_WRITE_MEM, SER_BLK, SER_MEMORY_BASE + o->a + n, d,
						SER_MEMORY_WORDS, NULL);
			if (ret)
				goto err;
		}
	}
	ser_u[unit].armed = true;
	dev_info(dev, "unit %d SER TCAM engine on: %d ranges\n", unit, SER_NRANGES);
	return 0;
err:
	dev_err(dev, "unit %d SER TCAM setup failed at op %zu: %d (engine state undefined: reload with ser_tcam=0)\n", unit,
		i, ret);
	return ret;
}

static u64 field(u64 v, int shift, int bits)
{
	return (v >> shift) & GENMASK_ULL(bits - 1, 0);
}

static void ser_decode(struct ser_unit *s, int ring)
{
	struct us48_cmic *u = s->u;
	u32 d[SER_RESULT_WORDS] = { 0 };
	u64 v;
	u32 rng, addr, idx = 0;
	bool in_range;

	if (us48_sbus(u, BCM_SCHAN_READ_MEM, SER_BLK, ring ? SER_RESULT_1_ADDR : SER_RESULT_0_ADDR, d, SER_RESULT_WORDS))
		return;
	v = d[0] | (u64)d[1] << 32;
	if (!ser_tcam_ack && v == s->last[ring])
		return;
	s->last[ring] = v;
	rng = field(v, SER_RESULT_RANGE_SHIFT, SER_RESULT_RANGE_BITS);
	addr = field(v, SER_RESULT_SBUS_ADDR_SHIFT, SER_RESULT_SBUS_ADDR_BITS);
	in_range = rng < SER_NRANGES;
	if (in_range && addr >= ser_ranges[rng].start && addr <= ser_ranges[rng].end)
		idx = addr - ser_ranges[rng].start;
	spin_lock_bh(&ser_lock);
	s->total++;
	s->cnt[in_range ? rng : SER_NRANGES]++;
	if (field(v, SER_RESULT_FAIL_TYPE_SHIFT, SER_RESULT_FAIL_TYPE_BITS))
		s->fail_other++;
	else
		s->fail_1b++;
	spin_unlock_bh(&ser_lock);
	dev_warn_ratelimited(u->dev, "SER ring %d: range %u %s entry %u (sbus %08x blk %llu acc %llu) fail_type %llu 1b %llu corrected %llu\n",
			     ring, rng, in_range ? ser_ranges[rng].name : "?", idx, addr,
			     field(v, SER_RESULT_BLOCK_ID_SHIFT, SER_RESULT_BLOCK_ID_BITS),
			     field(v, SER_RESULT_ACC_TYPE_SHIFT, SER_RESULT_ACC_TYPE_BITS),
			     field(v, SER_RESULT_FAIL_TYPE_SHIFT, SER_RESULT_FAIL_TYPE_BITS),
			     field(v, SER_RESULT_SER_FAIL_1B_SHIFT, SER_RESULT_SER_FAIL_1B_BITS),
			     field(v, SER_RESULT_ECC_CORRECTED_SHIFT, SER_RESULT_ECC_CORRECTED_BITS));
}

static void ser_poll(struct work_struct *w)
{
	struct ser_unit *s = container_of(to_delayed_work(w), struct ser_unit, work);
	static const u32 reg[2] = { SER_ERROR_0, SER_ERROR_1 };
	static const u32 val[2] = { SER_ERROR_0_ERROR_0_VAL, SER_ERROR_1_ERROR_1_VAL };
	u32 e, m = 0;
	int ring;

	for (ring = 0; ring < 2; ring++) {
		if (us48_sbus(s->u, BCM_SCHAN_READ_REG, SER_BLK, reg[ring], &e, 1) || !(e & val[ring]))
			continue;
		ser_decode(s, ring);
		if (ser_tcam_ack) {
			e = 0;
			us48_sbus(s->u, BCM_SCHAN_WRITE_REG, SER_BLK, reg[ring], &e, 1);
		}
	}
	if (!us48_sbus(s->u, BCM_SCHAN_READ_REG, SER_BLK, SER_MISSED_EVENT, &m, 1) && m != s->missed) {
		dev_warn_ratelimited(s->u->dev, "SER missed events: %u\n", m);
		s->missed = m;
	}
	if (s->run)
		schedule_delayed_work(&s->work, msecs_to_jiffies(clamp(ser_tcam_poll_ms, 100U, 60000U)));
}

void us48_ser_tcam_start(struct us48_cmic *u)
{
	struct ser_unit *s = &ser_u[u->modid];
	u32 en;

	if (!ser_tcam) {
		if (!us48_sbus(u, BCM_SCHAN_READ_REG, SER_BLK, SER_RANGE_ENABLE, &en, 1) && en)
			dev_warn(u->dev, "SER_RANGE_ENABLE %#x with ser_tcam=0: engine left on by an earlier load\n", en);
		return;
	}
	if (!s->armed)
		return;
	s->u = u;
	s->run = true;
	INIT_DELAYED_WORK(&s->work, ser_poll);
	schedule_delayed_work(&s->work, msecs_to_jiffies(clamp(ser_tcam_poll_ms, 100U, 60000U)));
}

void us48_ser_tcam_stop(struct us48_cmic *u)
{
	struct ser_unit *s = &ser_u[u->modid];

	if (!s->run)
		return;
	s->run = false;
	cancel_delayed_work_sync(&s->work);
}

static int ser_stats_get(char *buf, const struct kernel_param *kp)
{
	int n = 0, unit, r;

	spin_lock_bh(&ser_lock);
	for (unit = 0; unit < 2; unit++) {
		struct ser_unit *s = &ser_u[unit];

		n += sysfs_emit_at(buf, n, "u%d armed %d total %u 1b %u other %u missed %u:", unit, s->armed, s->total,
				   s->fail_1b, s->fail_other, s->missed);
		for (r = 0; r <= SER_NRANGES; r++)
			n += sysfs_emit_at(buf, n, " %u", s->cnt[r]);
		n += sysfs_emit_at(buf, n, "\n");
	}
	spin_unlock_bh(&ser_lock);
	return n;
}

static const struct kernel_param_ops ser_stats_ops = { .get = ser_stats_get };
module_param_cb(ser_tcam_stats, &ser_stats_ops, NULL, 0444);
MODULE_PARM_DESC(ser_tcam_stats, "per unit: errors total / 1-bit / other / missed, then per range 0..6 and out-of-table");
