// SPDX-License-Identifier: GPL-2.0
/*
 * Per-port MAC learn limit + station-move counters (#226, docs/switchdev.md "Learn limit").
 * - Limit: PORT_OR_TRUNK_MAC_LIMIT[128 + lport] (LIMIT, OVER_LIMIT_DROP, OVER_LIMIT_TOCPU) behind SYS_MAC_LIMIT_CONTROL.ENABLE;
 *   SDK bcm/esw/l2.c _bcm_tr_l2_learn_limit_set (port index = lport + trunk table size 128), regdb/hr2_mems.tsv.
 * - Moves: L2_MOD_FIFO STATION_MOVE (bit 161) on LEARN/INSERT, REPLACED_ASSOC_DATA = the old port/module.
 * - Interface: per-netdev sysfs learn_limit / learn_count / l2_moves; the kernel has no switchdev learning-limit attr yet.
 */
#include <linux/bitops.h>
#include <linux/bitmap.h>
#include <linux/ctype.h>
#include <linux/rtnetlink.h>
#include <linux/string.h>

#include "us48_cmic.h"

#define LL_MEM_COUNT		0x1c200000	/* PORT_OR_TRUNK_MAC_COUNT, 1 w, COUNT 0:15 */
#define LL_MEM_LIMIT		0x1c240000	/* PORT_OR_TRUNK_MAC_LIMIT, 3 w: LIMIT 2:15, OVER_LIMIT_DROP 1, OVER_LIMIT_TOCPU 0 */
#define LL_MEM_LIMIT_N		158		/* indexes 0..157 = 128 trunks + 30 ports */
#define LL_PORT_BASE		128
#define LL_VLAN_LIMIT		0x1c2c0000	/* VLAN_OR_VFI_MAC_LIMIT, 3 w, same fields, 4096 entries */
#define LL_VLAN_LIMIT_N		4096
#define LL_SYS_CTRL		0x1e000300	/* SYS_MAC_LIMIT_CONTROL: ENABLE 17, SYS_LIMIT 2:15, SYS_OVER_LIMIT_DROP 1, TOCPU 0 */
#define LL_SYS_ENABLE		BIT(17)
#define LL_MAX			16383		/* SDK BCM_MAC_LIMIT_MAX = L2X entries - 1; the "no limit" LIMIT value */
#define LL_DROP			BIT(1)
#define LL_TOCPU		BIT(0)

/* L2_MOD_FIFO (regdb hr2_mems.tsv): OPERATION 0:4, L2_ENTRY_DATA 20:101, REPLACED_ASSOC_DATA 121:37, STATION_MOVE 161 */
#define LM_OP_INSERT		3
#define LM_OP_LEARN		5
#define LM_MOVE			161
#define LM_NEW_PORT		(20 + 62)	/* L2X PORT_NUM 62:6, MODULE_ID 68:7, T 75 */
#define LM_NEW_MOD		(20 + 68)
#define LM_NEW_T		(20 + 75)
#define LM_OLD_PORT		121		/* assoc data starts at L2X bit 62: same offsets minus 62 */
#define LM_OLD_MOD		127
#define LM_OLD_T		134

#define LL_UNITS		2
#define LL_LPORTS		32

struct ll_unit {
	DECLARE_BITMAP(on, LL_LPORTS);		/* ports with a limit set; rtnl */
	bool tabs;				/* limit tables initialised to "no limit" */
	u32 mv_in[LL_LPORTS], mv_out[LL_LPORTS];
};

static struct ll_unit ll_units[LL_UNITS];

static u32 bits(const u32 *f, int lsb, int w)
{
	u64 v = f[lsb / 32] >> (lsb % 32);

	if (lsb % 32 + w > 32)
		v |= (u64)f[lsb / 32 + 1] << (32 - lsb % 32);
	return v & (BIT_ULL(w) - 1);
}

/* Called per L2_MOD_FIFO entry (rtnl, from l2mod_apply). */
void us48_learn_event(struct us48_cmic *u, const u32 *f)
{
	struct ll_unit *lu = &ll_units[u->modid & 1];
	u32 op = bits(f, 0, 4);

	if ((op != LM_OP_LEARN && op != LM_OP_INSERT) || !bits(f, LM_MOVE, 1))
		return;
	if (!bits(f, LM_NEW_T, 1) && bits(f, LM_NEW_MOD, 7) == u->l2_modid)
		lu->mv_in[bits(f, LM_NEW_PORT, 6) % LL_LPORTS]++;
	if (!bits(f, LM_OLD_T, 1) && bits(f, LM_OLD_MOD, 7) == u->l2_modid)
		lu->mv_out[bits(f, LM_OLD_PORT, 6) % LL_LPORTS]++;
}

static int ll_entry(struct us48_cmic *u, u32 base, u32 idx, u32 limit, u32 act)
{
	u32 e[3] = { (limit << 2) | act, 0, 0 };

	return us48_sbus(u, BCM_SCHAN_WRITE_MEM, BLK_IPIPE, base + idx, e, 3);
}

/* SDK _bcm_enduro_l2_learn_limit_init: every entry LIMIT = max before the feature is enabled (reset value 0 would block all). */
static int ll_tabs_init(struct us48_cmic *u, struct ll_unit *lu)
{
	int i, ret = 0;

	for (i = 0; !ret && i < LL_MEM_LIMIT_N; i++)
		ret = ll_entry(u, LL_MEM_LIMIT, i, LL_MAX, 0);
	for (i = 0; !ret && i < LL_VLAN_LIMIT_N; i++)
		ret = ll_entry(u, LL_VLAN_LIMIT, i, LL_MAX, 0);
	lu->tabs = !ret;
	return ret;
}

static int ll_sys(struct us48_cmic *u, bool en)
{
	u32 r;
	int ret = bcm_cmic_reg_read(&u->cu, BLK_IPIPE, LL_SYS_CTRL, &r, 1, NULL);

	if (ret)
		return ret;
	r = en ? r | LL_SYS_ENABLE : r & ~LL_SYS_ENABLE;
	return bcm_cmic_reg_write(&u->cu, BLK_IPIPE, LL_SYS_CTRL, &r, 1);
}

static int ll_get(struct us48_port *p, u32 *limit, u32 *act)
{
	u32 e[3];
	int ret = us48_sbus(p->u, BCM_SCHAN_READ_MEM, BLK_IPIPE, LL_MEM_LIMIT + LL_PORT_BASE + p->cfg->lport, e, 3);

	*limit = (e[0] >> 2) & GENMASK(14, 0);
	*act = e[0] & (LL_DROP | LL_TOCPU);
	return ret;
}

/* limit < 0 = off. rtnl held. Entries learned before the limit are not counted: the port's dynamic entries go. */
static int ll_set(struct us48_port *p, int limit, u32 act)
{
	struct us48_cmic *u = p->u;
	struct ll_unit *lu = &ll_units[u->modid & 1];
	unsigned int lp = p->cfg->lport;
	bool was = test_bit(lp, lu->on);
	int ret;

	if (lp >= LL_LPORTS || lp >= LL_MEM_LIMIT_N - LL_PORT_BASE)
		return -ERANGE;
	if (limit >= 0 && !lu->tabs) {
		ret = ll_tabs_init(u, lu);
		if (ret)
			return ret;
	}
	if (limit < 0) {
		if (!was)
			return 0;
		ret = ll_entry(u, LL_MEM_LIMIT, LL_PORT_BASE + lp, LL_MAX, 0);
		if (ret)
			return ret;
		clear_bit(lp, lu->on);
		return bitmap_empty(lu->on, LL_LPORTS) ? ll_sys(u, false) : 0;
	}
	ret = ll_entry(u, LL_MEM_LIMIT, LL_PORT_BASE + lp, limit, act);
	if (ret)
		return ret;
	set_bit(lp, lu->on);
	if (!was) {
		ret = ll_sys(u, true);
		us48_sw_port_flush_dynamic(p);
	}
	return ret;
}

static ssize_t learn_limit_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	u32 limit, act;
	int ret;

	if (!test_bit(p->cfg->lport, ll_units[p->u->modid & 1].on))
		return sysfs_emit(buf, "off\n");
	ret = ll_get(p, &limit, &act);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u%s%s\n", limit, act & LL_DROP ? " drop" : "", act & LL_TOCPU ? " cpu" : "");
}

/* "off" | "<n> [drop] [cpu]": over the limit the frame is not learned; drop = also dropped, cpu = copied to the CPU */
static ssize_t learn_limit_store(struct device *d, struct device_attribute *a, const char *buf, size_t len)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	char tmp[40], *s = tmp, *w;
	u32 act = 0;
	int limit = -1, ret;

	if (len >= sizeof(tmp))
		return -EINVAL;
	memcpy(tmp, buf, len);
	tmp[len] = 0;
	s = strim(s);
	if (strcmp(s, "off")) {
		w = strsep(&s, " ");
		ret = kstrtoint(w, 0, &limit);
		if (ret)
			return ret;
		if (limit < 0 || limit >= LL_MAX)
			return -ERANGE;
		while ((w = strsep(&s, " "))) {
			if (!strcmp(w, "drop"))
				act |= LL_DROP;
			else if (!strcmp(w, "cpu"))
				act |= LL_TOCPU;
			else if (*w)
				return -EINVAL;
		}
	}
	if (!rtnl_trylock())
		return restart_syscall();
	ret = ll_set(p, limit, act);
	rtnl_unlock();
	return ret ?: len;
}
static DEVICE_ATTR_RW(learn_limit);

/* PORT_OR_TRUNK_MAC_COUNT[128 + lport]: entries counted against the limit (only while a limit is set) */
static ssize_t learn_count_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	u32 e = 0;
	int ret = us48_sbus(p->u, BCM_SCHAN_READ_MEM, BLK_IPIPE, LL_MEM_COUNT + LL_PORT_BASE + p->cfg->lport, &e, 1);

	return ret ?: sysfs_emit(buf, "%lu\n", e & GENMASK(14, 0));
}
static DEVICE_ATTR_RO(learn_count);

static ssize_t l2_moves_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct us48_port *p = netdev_priv(to_net_dev(d));
	struct ll_unit *lu = &ll_units[p->u->modid & 1];
	unsigned int lp = p->cfg->lport % LL_LPORTS;

	return sysfs_emit(buf, "in %u out %u\n", READ_ONCE(lu->mv_in[lp]), READ_ONCE(lu->mv_out[lp]));
}
static DEVICE_ATTR_RO(l2_moves);

static struct attribute *learn_attrs[] = {
	&dev_attr_learn_limit.attr,
	&dev_attr_learn_count.attr,
	&dev_attr_l2_moves.attr,
	NULL
};
/* netdev has one free sysfs group slot ([3]); learn + storm (#221) attrs share it */
static struct attribute *extra_attrs[8];
static struct attribute_group extra_group = { .attrs = extra_attrs };

const struct attribute_group *us48_learn_group(void)
{
	int i, n = 0;

	if (!extra_attrs[0]) {
		for (i = 0; learn_attrs[i]; i++)
			extra_attrs[n++] = learn_attrs[i];
		for (i = 0; us48_storm_attrs[i]; i++)
			extra_attrs[n++] = us48_storm_attrs[i];
	}
	return &extra_group;
}

/* ethtool -S values for the stats owner: order = us48_learn_stat_names */
const char us48_learn_stat_names[US48_LEARN_NSTATS][ETH_GSTRING_LEN] = { "l2_move_in", "l2_move_out" };

void us48_learn_stats(struct us48_port *p, u64 *data)
{
	struct ll_unit *lu = &ll_units[p->u->modid & 1];
	unsigned int lp = p->cfg->lport % LL_LPORTS;

	data[0] = READ_ONCE(lu->mv_in[lp]);
	data[1] = READ_ONCE(lu->mv_out[lp]);
}
