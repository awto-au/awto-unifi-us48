// SPDX-License-Identifier: GPL-2.0
/*
 * Port hardware counters: GPORT (copper) and XLMAC (xe) MIBs + MMU egress drops over the S-channel -> ndo_get_stats64,
 * ethtool -S, ethtool pause stats. Hardware is the truth for packets/bytes (CPU-path frames pass the same MACs).
 * Counter list, addresses, validation state, CPU-path policy: docs/port-stats.md (#220).
 */
#include <linux/ethtool.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "us48_cmic.h"

#define BLK_MMU			12
#define EGRDROP_BASE		0x101000	/* + (cos << 8) + MMU port (= logical port) */
#define NCOS			8
#define NA			0xffff

/* Hot counters (stats64 inputs, wrap-critical bytes) every second; the rest every 8th tick. */
#define STATS_PERIOD		HZ
#define SLOW_TICKS		8
/* ethtool reads reuse a refresh younger than this: S-channel reads cost time. */
#define CACHE_MS		1000

#define F_HOT			BIT(0)
#define F_BYTES			BIT(1)

struct us48_ctr {
	const char *name;
	u16 ge, xl;			/* GPORT / XLMAC register offset, NA = not on that MAC */
	u8 flags;
};

/* Index = table position; stats64 reads these by name. */
enum {
	I_RX_PACKETS,
	I_RX_BYTES,
	I_RX_UNICAST,
	I_RX_MULTICAST,
	I_RX_BROADCAST,
	I_RX_GOOD_PACKETS,
	I_RX_FCS_ERRORS,
	I_RX_ALIGN_ERRORS,
	I_RX_CODE_ERRORS,
	I_RX_LENGTH_ERRORS,
	I_RX_UNDERSIZE,
	I_RX_FRAGMENTS,
	I_RX_OVERSIZE,
	I_RX_JABBER,
	I_RX_MTU_ERRORS,
	I_RX_RUNT_PACKETS,
	I_RX_RUNT_BYTES,
	I_RX_ERR_PACKETS,
	I_RX_PAUSE,
	I_RX_CONTROL,
	I_RX_UNKNOWN_OPCODE,
	I_RX_VLAN,
	I_RX_64,
	I_RX_65_127,
	I_RX_128_255,
	I_RX_256_511,
	I_RX_512_1023,
	I_RX_1024_1518,
	I_RX_1519_1522_VLAN,
	I_RX_1519_2047,
	I_RX_2048_4095,
	I_RX_4096_9216,
	I_RX_9217_16383,
	I_RX_EEE_LPI_EVENTS,
	I_RX_EEE_LPI_DURATION,
	I_TX_PACKETS,
	I_TX_BYTES,
	I_TX_UNICAST,
	I_TX_MULTICAST,
	I_TX_BROADCAST,
	I_TX_GOOD_PACKETS,
	I_TX_PAUSE,
	I_TX_CONTROL,
	I_TX_FCS_ERRORS,
	I_TX_OVERSIZE,
	I_TX_JABBER,
	I_TX_FRAGMENTS,
	I_TX_ERR_PACKETS,
	I_TX_UNDERFLOW,
	I_TX_DEFERRED,
	I_TX_EXCESS_DEFERRED,
	I_TX_SINGLE_COLL,
	I_TX_MULTI_COLL,
	I_TX_LATE_COLL,
	I_TX_EXCESS_COLL,
	I_TX_TOTAL_COLL,
	I_TX_VLAN,
	I_TX_64,
	I_TX_65_127,
	I_TX_128_255,
	I_TX_256_511,
	I_TX_512_1023,
	I_TX_1024_1518,
	I_TX_1519_1522_VLAN,
	I_TX_1519_2047,
	I_TX_2048_4095,
	I_TX_4096_9216,
	I_TX_9217_16383,
	I_TX_EEE_LPI_EVENTS,
	I_TX_EEE_LPI_DURATION,
	NREG
};

#define C(n, g, x, f)		{ n, g, x, f }
static const struct us48_ctr ctrs[] = {
	[I_RX_PACKETS] = C("rx_packets",              0x1b00, 0x0b00, F_HOT),
	[I_RX_BYTES] = C("rx_bytes",                0x1c00, 0x3d00, F_HOT | F_BYTES),
	[I_RX_UNICAST] = C("rx_unicast",              0x1d00, 0x0c00, 0),
	[I_RX_MULTICAST] = C("rx_multicast",            0x0f00, 0x0d00, F_HOT),
	[I_RX_BROADCAST] = C("rx_broadcast",            0x1000, 0x0e00, 0),
	[I_RX_GOOD_PACKETS] = C("rx_good_packets",         0x1e00, 0x2200, 0),
	[I_RX_FCS_ERRORS] = C("rx_fcs_errors",           0x0000, 0x0f00, F_HOT),
	[I_RX_ALIGN_ERRORS] = C("rx_align_errors",         0x0400, 0x1600, F_HOT),
	[I_RX_CODE_ERRORS] = C("rx_code_errors",          0x0600, NA, F_HOT),
	[I_RX_LENGTH_ERRORS] = C("rx_length_errors",        0x0500, 0x1700, F_HOT),
	[I_RX_UNDERSIZE] = C("rx_undersize",            0x0c00, 0x3400, F_HOT),
	[I_RX_FRAGMENTS] = C("rx_fragments",            0x0d00, 0x3500, F_HOT),
	[I_RX_OVERSIZE] = C("rx_oversize",             0x0800, 0x1a00, F_HOT),
	[I_RX_JABBER] = C("rx_jabber",               0x0900, 0x1b00, F_HOT),
	[I_RX_MTU_ERRORS] = C("rx_mtu_errors",           0x0a00, 0x1c00, F_HOT),
	[I_RX_RUNT_PACKETS] = C("rx_runt_packets",         0x0b00, 0x3f00, 0),
	[I_RX_RUNT_BYTES] = C("rx_runt_bytes",           0x0e00, 0x3e00, F_BYTES),
	[I_RX_ERR_PACKETS] = C("rx_err_packets",          NA, 0x1800, F_HOT),
	[I_RX_PAUSE] = C("rx_pause",                0x0200, 0x1100, 0),
	[I_RX_CONTROL] = C("rx_control",              0x0100, 0x1000, 0),
	[I_RX_UNKNOWN_OPCODE] = C("rx_unknown_opcode",       0x0300, 0x1300, 0),
	[I_RX_VLAN] = C("rx_vlan",                 NA, 0x1f00, 0),
	[I_RX_64] = C("rx_64",                   0x1100, 0x0000, 0),
	[I_RX_65_127] = C("rx_65_127",               0x1200, 0x0100, 0),
	[I_RX_128_255] = C("rx_128_255",              0x1300, 0x0200, 0),
	[I_RX_256_511] = C("rx_256_511",              0x1400, 0x0300, 0),
	[I_RX_512_1023] = C("rx_512_1023",             0x1500, 0x0400, 0),
	[I_RX_1024_1518] = C("rx_1024_1518",            0x1600, 0x0500, 0),
	[I_RX_1519_1522_VLAN] = C("rx_1519_1522_vlan",       0x1700, 0x0600, 0),
	[I_RX_1519_2047] = C("rx_1519_2047",            0x1800, 0x0700, 0),
	[I_RX_2048_4095] = C("rx_2048_4095",            0x1900, 0x0800, 0),
	[I_RX_4096_9216] = C("rx_4096_9216",            0x1a00, 0x0900, 0),
	[I_RX_9217_16383] = C("rx_9217_16383",           NA, 0x0a00, 0),
	[I_RX_EEE_LPI_EVENTS] = C("rx_eee_lpi_events",       0x3c00, 0x3600, 0),
	[I_RX_EEE_LPI_DURATION] = C("rx_eee_lpi_duration",     0x3d00, 0x3700, 0),
	[I_TX_PACKETS] = C("tx_packets",              0x3800, 0x4c00, F_HOT),
	[I_TX_BYTES] = C("tx_bytes",                0x3900, 0x6f00, F_HOT | F_BYTES),
	[I_TX_UNICAST] = C("tx_unicast",              0x3a00, 0x4d00, 0),
	[I_TX_MULTICAST] = C("tx_multicast",            0x2c00, 0x4e00, 0),
	[I_TX_BROADCAST] = C("tx_broadcast",            0x2d00, 0x4f00, 0),
	[I_TX_GOOD_PACKETS] = C("tx_good_packets",         0x3b00, 0x4b00, 0),
	[I_TX_PAUSE] = C("tx_pause",                0x1f00, 0x5000, 0),
	[I_TX_CONTROL] = C("tx_control",              0x2200, 0x5400, 0),
	[I_TX_FCS_ERRORS] = C("tx_fcs_errors",           0x2100, 0x5300, F_HOT),
	[I_TX_OVERSIZE] = C("tx_oversize",             0x2300, 0x5500, F_HOT),
	[I_TX_JABBER] = C("tx_jabber",               0x2000, 0x5200, F_HOT),
	[I_TX_FRAGMENTS] = C("tx_fragments",            0x2a00, 0x5c00, F_HOT),
	[I_TX_ERR_PACKETS] = C("tx_err_packets",          NA, 0x5d00, F_HOT),
	[I_TX_UNDERFLOW] = C("tx_underflow",            NA, 0x6100, F_HOT),
	[I_TX_DEFERRED] = C("tx_deferred",             0x2400, 0x5600, 0),
	[I_TX_EXCESS_DEFERRED] = C("tx_excess_deferred",      0x2500, 0x5700, 0),
	[I_TX_SINGLE_COLL] = C("tx_single_coll",          0x2600, 0x5800, 0),
	[I_TX_MULTI_COLL] = C("tx_multi_coll",           0x2700, 0x5900, 0),
	[I_TX_LATE_COLL] = C("tx_late_coll",            0x2800, 0x5a00, F_HOT),
	[I_TX_EXCESS_COLL] = C("tx_excess_coll",          0x2900, 0x5b00, F_HOT),
	[I_TX_TOTAL_COLL] = C("tx_total_coll",           0x2b00, 0x6e00, F_HOT),
	[I_TX_VLAN] = C("tx_vlan",                 NA, 0x5e00, 0),
	[I_TX_64] = C("tx_64",                   0x2e00, 0x4000, 0),
	[I_TX_65_127] = C("tx_65_127",               0x2f00, 0x4100, 0),
	[I_TX_128_255] = C("tx_128_255",              0x3000, 0x4200, 0),
	[I_TX_256_511] = C("tx_256_511",              0x3100, 0x4300, 0),
	[I_TX_512_1023] = C("tx_512_1023",             0x3200, 0x4400, 0),
	[I_TX_1024_1518] = C("tx_1024_1518",            0x3300, 0x4500, 0),
	[I_TX_1519_1522_VLAN] = C("tx_1519_1522_vlan",       0x3400, 0x4600, 0),
	[I_TX_1519_2047] = C("tx_1519_2047",            0x3500, 0x4700, 0),
	[I_TX_2048_4095] = C("tx_2048_4095",            0x3600, 0x4800, 0),
	[I_TX_4096_9216] = C("tx_4096_9216",            0x3700, 0x4900, 0),
	[I_TX_9217_16383] = C("tx_9217_16383",           NA, 0x4a00, 0),
	[I_TX_EEE_LPI_EVENTS] = C("tx_eee_lpi_events",       0x3e00, 0x6a00, 0),
	[I_TX_EEE_LPI_DURATION] = C("tx_eee_lpi_duration",     0x3f00, 0x6b00, 0),
};

#define NCTR		(NREG + NCOS)		/* + MMU egress drops per COS */

struct us48_cnt {
	u64 acc;
	u32 last;			/* raw value at the previous read */
	u32 t_ms;			/* ktime ms of that read */
};

struct us48_pstats {
	spinlock_t lock;		/* cnt[] vs stats64 readers; stats64 may run in atomic context */
	bool active;			/* open: the poll reads this port; stats_lock */
	bool primed;			/* cnt[] valid; lock */
	u32 refresh_ms;			/* last full refresh, stats_lock */
	u32 rebased, read_err;		/* counter resets seen / failed S-channel reads; lock */
	struct us48_cnt cnt[];
};

static bool ctr_avail(const struct us48_port *p, unsigned int i)
{
	if (i >= NREG)
		return true;
	return (p->cfg->copper ? ctrs[i].ge : ctrs[i].xl) != NA;
}

/* Wire rate bounds of one port: copper 1G max, xe 10G max (min frame 84 B on the wire). */
static u64 ctr_rate(const struct us48_port *p, unsigned int i)
{
	bool ge = p->cfg->copper;

	if (i < NREG && (ctrs[i].flags & F_BYTES))
		return ge ? 125000000ULL : 1250000000ULL;
	return ge ? 1488096ULL : 14880953ULL;
}

static int ctr_read(struct us48_port *p, unsigned int i, u32 *raw)
{
	u32 d[2] = { 0, 0 };
	int ret;

	if (i < NREG && p->cfg->copper)
		ret = us48_sbus(p->u, 0x0b, p->cfg->blk, ctrs[i].ge | p->cfg->lane, d, 2);
	else if (i < NREG)
		ret = us48_sbus(p->u, 0x0b, BLK_XLPORT, ctrs[i].xl | p->cfg->lane, d, 2);
	else
		ret = us48_sbus(p->u, 0x0b, BLK_MMU, EGRDROP_BASE + ((i - NREG) << 8) + p->cfg->lport, d, 1);
	*raw = d[0];
	return ret;
}

/* Reads outside any spinlock (S-channel sleeps on its mutex); got = bit per counter read ok. Caller holds stats_lock. */
static void stats_refresh(struct us48_port *p, bool full)
{
	struct us48_pstats *st = p->hw;
	DECLARE_BITMAP(got, NCTR) = { };
	u32 raw[NCTR], now = ktime_to_ms(ktime_get()), errs = 0;
	unsigned int i;

	for (i = 0; i < NCTR; i++) {
		if (!ctr_avail(p, i) || (!full && (i >= NREG || !(ctrs[i].flags & F_HOT))))
			continue;
		if (ctr_read(p, i, &raw[i]))
			errs++;
		else
			__set_bit(i, got);
	}
	spin_lock_bh(&st->lock);
	st->read_err += errs;
	for_each_set_bit(i, got, NCTR) {
		struct us48_cnt *c = &st->cnt[i];
		u32 delta = raw[i] - c->last;
		u64 limit = div_u64(ctr_rate(p, i) * ((u32)(now - c->t_ms) + 500), 1000);

		/* A step beyond line rate is a counter reset (MAC re-init), not a wrap: count from the new value. */
		if (!st->primed) {
			delta = 0;
		} else if (delta > limit) {
			delta = raw[i];
			st->rebased++;
		}
		c->acc += delta;
		c->last = raw[i];
		c->t_ms = now;
	}
	st->primed = true;
	spin_unlock_bh(&st->lock);
	if (full)
		st->refresh_ms = now;
}

static void stats_work_fn(struct work_struct *w)
{
	struct us48_cmic *u = container_of(to_delayed_work(w), struct us48_cmic, stats_work);
	bool full;
	int i;

	mutex_lock(&u->stats_lock);
	full = ++u->stats_tick % SLOW_TICKS == 0;
	for (i = 0; i < u->nports && !u->stats_off; i++) {
		struct us48_port *p = u->port[i];

		if (p && p->hw && p->hw->active)
			stats_refresh(p, full);
		cond_resched();
	}
	if (u->stats_nactive && !u->stats_off)
		schedule_delayed_work(&u->stats_work, STATS_PERIOD);
	mutex_unlock(&u->stats_lock);
}

void us48_stats_unit_init(struct us48_cmic *u)
{
	int i;

	mutex_init(&u->stats_lock);
	INIT_DELAYED_WORK(&u->stats_work, stats_work_fn);
	for (i = 0; i < u->nports; i++) {
		struct us48_port *p = u->port[i];

		p->hw = devm_kzalloc(u->dev, struct_size(p->hw, cnt, NCTR), GFP_KERNEL);	/* NULL: stats64 = CPU path */
		if (p->hw)
			spin_lock_init(&p->hw->lock);
	}
}

void us48_stats_unit_exit(struct us48_cmic *u)
{
	mutex_lock(&u->stats_lock);
	u->stats_off = true;
	mutex_unlock(&u->stats_lock);
	cancel_delayed_work_sync(&u->stats_work);
}

/* ndo_open, after the MAC is up: baseline every counter, start the unit poll. */
void us48_stats_start(struct us48_port *p)
{
	struct us48_cmic *u = p->u;

	if (!p->hw)
		return;
	mutex_lock(&u->stats_lock);
	if (!u->stats_off && !p->hw->active) {
		p->hw->primed = false;
		p->hw->active = true;
		stats_refresh(p, true);
		if (!u->stats_nactive++)
			schedule_delayed_work(&u->stats_work, STATS_PERIOD);
	}
	mutex_unlock(&u->stats_lock);
}

/* ndo_stop, MAC and block still powered: last read, then the port leaves the poll. */
void us48_stats_stop(struct us48_port *p)
{
	struct us48_cmic *u = p->u;
	bool idle;

	if (!p->hw)
		return;
	mutex_lock(&u->stats_lock);
	if (p->hw->active) {
		if (!u->stats_off)
			stats_refresh(p, true);
		p->hw->active = false;
		u->stats_nactive--;
	}
	idle = !u->stats_nactive;
	mutex_unlock(&u->stats_lock);
	if (idle)
		cancel_delayed_work_sync(&u->stats_work);
}

/* CPU-path refresh for ethtool: skipped when the cache is younger than CACHE_MS or the port is not polled. */
static void stats_refresh_cached(struct us48_port *p)
{
	struct us48_pstats *st = p->hw;
	struct us48_cmic *u = p->u;

	mutex_lock(&u->stats_lock);
	if (st->active && !u->stats_off && (u32)(ktime_to_ms(ktime_get()) - st->refresh_ms) >= CACHE_MS)
		stats_refresh(p, true);
	mutex_unlock(&u->stats_lock);
}

void us48_stats64(struct net_device *nd, struct rtnl_link_stats64 *s)
{
	struct us48_port *p = netdev_priv(nd);
	struct us48_pstats *st = p->hw;
	u64 a[NCTR], drops = 0;
	unsigned int i;

	netdev_stats_to_stats64(s, &nd->stats);		/* CPU-path counts: the fallback */
	if (!st)
		return;
	spin_lock_bh(&st->lock);
	if (!st->primed) {
		spin_unlock_bh(&st->lock);
		return;
	}
	for (i = 0; i < NCTR; i++)
		a[i] = st->cnt[i].acc;
	spin_unlock_bh(&st->lock);
	for (i = NREG; i < NCTR; i++)
		drops += a[i];

	s->rx_packets = a[I_RX_PACKETS];
	s->rx_bytes = a[I_RX_BYTES];
	s->tx_packets = a[I_TX_PACKETS];
	s->tx_bytes = a[I_TX_BYTES];
	s->multicast = a[I_RX_MULTICAST];
	s->collisions = a[I_TX_TOTAL_COLL];
	s->rx_crc_errors = a[I_RX_FCS_ERRORS];
	s->rx_frame_errors = a[I_RX_ALIGN_ERRORS] + a[I_RX_CODE_ERRORS];
	s->rx_length_errors = a[I_RX_UNDERSIZE] + a[I_RX_OVERSIZE] + a[I_RX_JABBER] + a[I_RX_LENGTH_ERRORS] +
			      a[I_RX_MTU_ERRORS];
	s->rx_errors = s->rx_crc_errors + s->rx_frame_errors + s->rx_length_errors + a[I_RX_FRAGMENTS];
	/* nd->stats rx/tx packets, bytes and rx_errors are in the hardware counts already: not added. */
	s->rx_dropped = nd->stats.rx_dropped;
	s->tx_aborted_errors = a[I_TX_EXCESS_COLL];
	s->tx_window_errors = a[I_TX_LATE_COLL];
	s->tx_fifo_errors = a[I_TX_UNDERFLOW];
	s->tx_errors = a[I_TX_FCS_ERRORS] + a[I_TX_OVERSIZE] + a[I_TX_JABBER] + a[I_TX_FRAGMENTS] +
		       a[I_TX_ERR_PACKETS] + a[I_TX_UNDERFLOW] + nd->stats.tx_errors;
	s->tx_dropped = drops + nd->stats.tx_dropped;
}

/* ethtool -S: hardware counters present on the MAC, egress drops per COS, CPU-path counts, stats health. */
static const char *const cpu_names[] = {
	"cpu_rx_packets", "cpu_rx_bytes", "cpu_rx_errors", "cpu_rx_dropped",
	"cpu_tx_packets", "cpu_tx_bytes", "cpu_tx_errors", "cpu_tx_dropped",
	"stats_read_errors", "stats_rebased",
};

int us48_ethtool_sset_count(struct net_device *nd, int sset)
{
	struct us48_port *p = netdev_priv(nd);
	unsigned int i, n = 0;

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;
	for (i = 0; i < NREG; i++)
		n += ctr_avail(p, i);
	return n + NCOS + ARRAY_SIZE(cpu_names) + us48_ser_nstats();
}

void us48_ethtool_strings(struct net_device *nd, u32 sset, u8 *data)
{
	struct us48_port *p = netdev_priv(nd);
	unsigned int i;

	if (sset != ETH_SS_STATS)
		return;
	for (i = 0; i < NREG; i++)
		if (ctr_avail(p, i))
			ethtool_puts(&data, ctrs[i].name);
	for (i = 0; i < NCOS; i++)
		ethtool_sprintf(&data, "egr_drop_cos%u", i);
	for (i = 0; i < ARRAY_SIZE(cpu_names); i++)
		ethtool_puts(&data, cpu_names[i]);
	us48_ser_strings(&data);
}

void us48_ethtool_stats(struct net_device *nd, struct ethtool_stats *es, u64 *data)
{
	struct us48_port *p = netdev_priv(nd);
	struct us48_pstats *st = p->hw;
	unsigned int i;

	if (st)
		stats_refresh_cached(p);
	for (i = 0; i < NREG; i++)
		if (ctr_avail(p, i))
			*data++ = st ? READ_ONCE(st->cnt[i].acc) : 0;
	for (i = NREG; i < NCTR; i++)
		*data++ = st ? READ_ONCE(st->cnt[i].acc) : 0;
	*data++ = nd->stats.rx_packets;
	*data++ = nd->stats.rx_bytes;
	*data++ = nd->stats.rx_errors;
	*data++ = nd->stats.rx_dropped;
	*data++ = nd->stats.tx_packets;
	*data++ = nd->stats.tx_bytes;
	*data++ = nd->stats.tx_errors;
	*data++ = nd->stats.tx_dropped;
	*data++ = st ? READ_ONCE(st->read_err) : 0;
	*data++ = st ? READ_ONCE(st->rebased) : 0;
	us48_ser_stats(p->u, data);
}

void us48_ethtool_pause_stats(struct net_device *nd, struct ethtool_pause_stats *ps)
{
	struct us48_port *p = netdev_priv(nd);
	struct us48_pstats *st = p->hw;

	if (!st || ps->src != ETHTOOL_MAC_STATS_SRC_AGGREGATE)
		return;
	stats_refresh_cached(p);
	ps->rx_pause_frames = READ_ONCE(st->cnt[I_RX_PAUSE].acc);
	ps->tx_pause_frames = READ_ONCE(st->cnt[I_TX_PAUSE].acc);
}
