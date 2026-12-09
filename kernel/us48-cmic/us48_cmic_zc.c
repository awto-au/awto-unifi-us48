// SPDX-License-Identifier: GPL-2.0
/*
 * Zero-copy IPv4 route/NAT fast path (#208 row 1, after st1008f 300-39): flows come from the nftables flowtable
 * (flags offload -> ndo_setup_tc TC_SETUP_FT); a hit is rewritten in its RX slot and sent from it. docs/route-nat-fw.md
 */
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/hash.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/ip.h>
#include <linux/jhash.h>
#include <linux/module.h>
#include <linux/rculist.h>
#include <net/checksum.h>
#include <net/flow_offload.h>
#include <net/ip.h>
#include <net/tcp.h>

#include "us48_cmic.h"

bool us48_zc;
module_param_named(zc, us48_zc, bool, 0644);
MODULE_PARM_DESC(zc, "1 = forward flowtable-offloaded IPv4 TCP/UDP flows in place from the RX ring, no skb (#208)");

#define ZC_BITS		10
#define ZC_MAX		4096		/* flow entries (2 per connection) */
#define ZC_HDR		64		/* bytes parsed/rewritten: tag + IPv4 (no options) + L4 up to the TCP checksum */
/* Peer TX ring drain at unit exit: 64 frames x 37 us (unit 1 TX DMA 27 kpps, #207) = 2.4 ms; x1.25. Expiry logged. */
#define ZC_DRAIN_US	3000

#define ZC_DMAC		BIT(0)
#define ZC_SMAC		BIT(1)
#define ZC_SADDR	BIT(2)
#define ZC_DADDR	BIT(3)
#define ZC_SPORT	BIT(4)
#define ZC_DPORT	BIT(5)

struct zc_flow {
	struct hlist_node node;		/* by tuple */
	struct hlist_node cnode;	/* by cookie */
	struct rcu_head rcu;
	unsigned long cookie;
	__be32 saddr, daddr;
	__be16 sport, dport;
	u8 proto;
	u8 set;				/* ZC_* rewrites */
	u8 out_idx;			/* out->u->port[] index (TX stats at reap) */
	struct us48_port *in, *out;
	u8 dmac[ETH_ALEN], smac[ETH_ALEN];
	__be32 nsaddr, ndaddr;
	__be16 nsport, ndport;
	u64 pkts, bytes;		/* NAPI only; read under zc_lock with BH off (UP) */
	u64 rpkts, rbytes;		/* reported to the flowtable so far */
	unsigned long lastused;
};

static struct hlist_head zc_tbl[1 << ZC_BITS], zc_ctbl[1 << ZC_BITS];
static DEFINE_SPINLOCK(zc_lock);	/* table writers, stats */
static DEFINE_MUTEX(zc_mutex);		/* zc_units, cross-unit maps */
static struct us48_cmic *zc_units[2];	/* by modid, probed */
static LIST_HEAD(zc_cb_list);
static int zc_ident;
static unsigned int zc_nflows;

static struct {
	unsigned long fwd, xunit, miss, skip, busy, nomap;	/* NAPI */
	unsigned long adds, rejects, dels, binds;		/* control */
} zs;

static u32 zc_hash(__be32 s, __be32 d, __be16 sp, __be16 dp, u8 proto)
{
	return jhash_3words((__force u32)s, (__force u32)d, ((__force u32)sp << 16 | (__force u16)dp) ^ proto, 0) >>
	       (32 - ZC_BITS);
}

static struct zc_flow *zc_find_cookie(unsigned long cookie)
{
	struct zc_flow *z;

	hlist_for_each_entry(z, &zc_ctbl[hash_long(cookie, ZC_BITS)], cnode)
		if (z->cookie == cookie)
			return z;
	return NULL;
}

/* zc_lock held */
static void zc_unlink(struct zc_flow *z)
{
	hlist_del_rcu(&z->node);
	hlist_del(&z->cnode);
	zc_nflows--;
	kfree_rcu(z, rcu);
}

/* Map in's RX ring for out's TX DMA (cross-unit zc); zc_mutex held. Both rings sit below 128 MiB (probe check). */
static int zc_xmap(struct us48_cmic *in, struct us48_cmic *out)
{
	dma_addr_t a;

	if (in == out || in->zc_xok)
		return 0;
	a = dma_map_single_attrs(out->dma_dev, in->rx_buf, RX_RING * BUF_SZ, DMA_TO_DEVICE, DMA_ATTR_SKIP_CPU_SYNC);
	if (dma_mapping_error(out->dma_dev, a))
		return -ENOMEM;
	if (a + RX_RING * BUF_SZ > SZ_128M) {
		dma_unmap_single_attrs(out->dma_dev, a, RX_RING * BUF_SZ, DMA_TO_DEVICE, DMA_ATTR_SKIP_CPU_SYNC);
		dev_warn(in->dev, "zc: unit %u RX ring at %pad for unit %u: above 128 MiB, no cross-unit zc\n", in->modid,
			 &a, out->modid);
		return -ERANGE;
	}
	in->zc_xdma = a;
	WRITE_ONCE(in->zc_xok, true);
	dev_info(in->dev, "zc: unit %u RX ring (own DMA %pad) mapped for unit %u TX at %pad\n", in->modid, &in->rx_buf_dma,
		 out->modid, &a);
	return 0;
}

static void zc_xunmap(struct us48_cmic *in, struct us48_cmic *out)
{
	if (!in->zc_xok)
		return;
	WRITE_ONCE(in->zc_xok, false);
	dma_unmap_single_attrs(out->dma_dev, in->zc_xdma, RX_RING * BUF_SZ, DMA_TO_DEVICE, DMA_ATTR_SKIP_CPU_SYNC);
}

static int zc_reject(const char *why)
{
	zs.rejects++;
	pr_info_ratelimited("us48_cmic zc: flow not offloaded: %s\n", why);
	return -EOPNOTSUPP;
}

/* Byte-granular mangle (mask byte 0x00 = replaced, 0xff = kept) into dst/set[0, lim); other masks are refused. */
static int zc_mangle(const struct flow_action_entry *a, u8 *dst, u8 *set, unsigned int lim)
{
	const u8 *m = (const u8 *)&a->mangle.mask, *v = (const u8 *)&a->mangle.val;
	int k;

	for (k = 0; k < 4; k++) {
		if (m[k] == 0xff)
			continue;
		if (m[k] || a->mangle.offset + k >= lim)
			return -EINVAL;
		dst[a->mangle.offset + k] = v[k];
		set[a->mangle.offset + k] = 1;
	}
	return 0;
}

static bool all_set(const u8 *set, int n)
{
	return memchr_inv(set, 1, n) == NULL;
}

static bool none_set(const u8 *set, int n)
{
	return memchr_inv(set, 0, n) == NULL;
}

static int zc_add(struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	u8 eth[12] = {}, ethm[12] = {}, ip4[20] = {}, ip4m[20] = {}, l4[4] = {}, l4m[4] = {};
	struct flow_match_ipv4_addrs ip;
	struct flow_match_ports ports;
	struct flow_match_basic basic;
	struct flow_match_meta meta;
	struct net_device *odev = NULL, *idev;
	struct us48_port *in = NULL, *out;
	struct flow_action_entry *a;
	struct zc_flow *z, *old;
	int i, ret;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) || !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS) || !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return zc_reject("match keys (IPv4 TCP/UDP only)");
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN) || flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_CONTROL))
		return zc_reject("VLAN / tunnel match");
	flow_rule_match_basic(rule, &basic);
	if (basic.key->n_proto != htons(ETH_P_IP) ||
	    (basic.key->ip_proto != IPPROTO_TCP && basic.key->ip_proto != IPPROTO_UDP))
		return zc_reject("not IPv4 TCP/UDP");
	flow_action_for_each(i, a, &rule->action) {
		switch (a->id) {
		case FLOW_ACTION_MANGLE:
			switch (a->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:	/* LE host: the 16-bit pieces are byte-correct (st1008f #85) */
				ret = zc_mangle(a, eth, ethm, sizeof(eth));
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				ret = zc_mangle(a, ip4, ip4m, sizeof(ip4));
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				ret = zc_mangle(a, l4, l4m, sizeof(l4));
				break;
			default:
				ret = -EINVAL;
			}
			if (ret)
				return zc_reject("mangle outside MACs / IPv4 addresses / ports");
			break;
		case FLOW_ACTION_CSUM:
			break;		/* checksums are updated incrementally */
		case FLOW_ACTION_REDIRECT:
			odev = a->dev;
			break;
		default:
			return zc_reject("action (VLAN/PPPoE/tunnel)");
		}
	}
	if (!odev || !us48_is_port(odev))
		return zc_reject("egress not a us48 port");
	out = netdev_priv(odev);
	flow_rule_match_meta(rule, &meta);
	rcu_read_lock();
	idev = dev_get_by_index_rcu(dev_net(odev), meta.key->ingress_ifindex);
	if (idev && us48_is_port(idev))
		in = netdev_priv(idev);
	rcu_read_unlock();
	if (!in)
		return zc_reject("ingress not a us48 port");
	if (!none_set(ip4m, 12) || (!none_set(ip4m + 12, 4) && !all_set(ip4m + 12, 4)) ||
	    (!none_set(ip4m + 16, 4) && !all_set(ip4m + 16, 4)) || (!none_set(l4m, 2) && !all_set(l4m, 2)) ||
	    (!none_set(l4m + 2, 2) && !all_set(l4m + 2, 2)) || (!none_set(ethm, 6) && !all_set(ethm, 6)) ||
	    (!none_set(ethm + 6, 6) && !all_set(ethm + 6, 6)))
		return zc_reject("partial field rewrite");

	z = kzalloc(sizeof(*z), GFP_KERNEL);
	if (!z)
		return -ENOMEM;
	flow_rule_match_ipv4_addrs(rule, &ip);
	flow_rule_match_ports(rule, &ports);
	z->cookie = f->cookie;
	z->proto = basic.key->ip_proto;
	z->saddr = ip.key->src;
	z->daddr = ip.key->dst;
	z->sport = ports.key->src;
	z->dport = ports.key->dst;
	z->in = in;
	z->out = out;
	for (i = 0; i < out->u->nports; i++)
		if (out->u->port[i] == out)
			z->out_idx = i;
	z->set = (ethm[0] ? ZC_DMAC : 0) | (ethm[6] ? ZC_SMAC : 0) | (ip4m[12] ? ZC_SADDR : 0) |
		 (ip4m[16] ? ZC_DADDR : 0) | (l4m[0] ? ZC_SPORT : 0) | (l4m[2] ? ZC_DPORT : 0);
	memcpy(z->dmac, eth, ETH_ALEN);
	memcpy(z->smac, eth + ETH_ALEN, ETH_ALEN);
	memcpy(&z->nsaddr, ip4 + 12, 4);
	memcpy(&z->ndaddr, ip4 + 16, 4);
	memcpy(&z->nsport, l4, 2);
	memcpy(&z->ndport, l4 + 2, 2);
	z->lastused = jiffies;

	mutex_lock(&zc_mutex);
	if (zc_units[in->u->modid] != in->u || zc_units[out->u->modid] != out->u) {
		ret = -ENODEV;
		goto err;
	}
	ret = zc_xmap(in->u, out->u);
	if (ret)
		goto err;
	spin_lock_bh(&zc_lock);
	old = zc_find_cookie(z->cookie);
	if (old)
		zc_unlink(old);		/* REPLACE of a known cookie (refresh) */
	if (zc_nflows >= ZC_MAX) {
		spin_unlock_bh(&zc_lock);
		ret = -ENOSPC;
		goto err;
	}
	hlist_add_head_rcu(&z->node, &zc_tbl[zc_hash(z->saddr, z->daddr, z->sport, z->dport, z->proto)]);
	hlist_add_head(&z->cnode, &zc_ctbl[hash_long(z->cookie, ZC_BITS)]);
	zc_nflows++;
	zs.adds++;
	spin_unlock_bh(&zc_lock);
	mutex_unlock(&zc_mutex);
	return 0;
err:
	mutex_unlock(&zc_mutex);
	kfree(z);
	zs.rejects++;
	return ret;
}

static int zc_del(unsigned long cookie)
{
	struct zc_flow *z;

	spin_lock_bh(&zc_lock);
	z = zc_find_cookie(cookie);
	if (z) {
		zc_unlink(z);
		zs.dels++;
	}
	spin_unlock_bh(&zc_lock);
	return 0;
}

/* Deltas since the last query: the flowtable adds them to conntrack and refreshes the timeout from lastused. */
static int zc_stats(struct flow_cls_offload *f)
{
	struct zc_flow *z;

	spin_lock_bh(&zc_lock);
	z = zc_find_cookie(f->cookie);
	if (z) {
		flow_stats_update(&f->stats, z->bytes - z->rbytes, z->pkts - z->rpkts, 0, z->lastused,
				  FLOW_ACTION_HW_STATS_DELAYED);
		z->rbytes = z->bytes;
		z->rpkts = z->pkts;
	}
	spin_unlock_bh(&zc_lock);
	return 0;
}

static int zc_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct flow_cls_offload *f = type_data;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;
	switch (f->command) {
	case FLOW_CLS_REPLACE:
		return zc_add(f);
	case FLOW_CLS_DESTROY:
		return zc_del(f->cookie);
	case FLOW_CLS_STATS:
		return zc_stats(f);
	default:
		return -EOPNOTSUPP;
	}
}

static void zc_cb_release(void *cb_priv)
{
	module_put(THIS_MODULE);
}

/*
 * One flowtable = one flow block for all its devices: one refcounted callback per block (st1008f #205). The callback
 * pins the module: a flowtable keeps its callbacks after our netdevs unregister, so rmmod waits for the nft table delete.
 */
int us48_zc_setup_tc(struct net_device *nd, enum tc_setup_type type, void *type_data)
{
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *cb;

	if (type != TC_SETUP_FT || f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;
	f->driver_block_list = &zc_cb_list;
	cb = flow_block_cb_lookup(f->block, zc_cb, &zc_ident);
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (!cb) {
			if (!try_module_get(THIS_MODULE))
				return -ENODEV;
			cb = flow_block_cb_alloc(zc_cb, &zc_ident, NULL, zc_cb_release);
			if (IS_ERR(cb)) {
				module_put(THIS_MODULE);
				return PTR_ERR(cb);
			}
			flow_block_cb_add(cb, f);
			list_add_tail(&cb->driver_list, &zc_cb_list);
		}
		flow_block_cb_incref(cb);
		zs.binds++;
		netdev_info(nd, "zc: flowtable bound (zc=%d)\n", READ_ONCE(us48_zc));
		return 0;
	case FLOW_BLOCK_UNBIND:
		if (!cb)
			return -ENOENT;
		if (!flow_block_cb_decref(cb)) {
			flow_block_cb_remove(cb, f);
			list_del(&cb->driver_list);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * NAPI, slot i of u done (w15 = its status word). A flow hit is rewritten in place (MACs, NAT address/port, TTL,
 * incremental checksums) and queued on the egress port's unit from this slot; the RX tag is skipped by the 2-DCB
 * split (DCB0 = DA+SA, DCB1 = from the ethertype). Only the header lines are synced: the payload never enters the cache.
 */
bool us48_zc_rx(struct us48_cmic *u, int i, u32 w15)
{
	unsigned int len = w15 & 0xffff, l2 = ETH_HLEN, tot, wire, n;
	dma_addr_t slot = u->rx_buf_dma + i * BUF_SZ, base;
	u8 *d = u->rx_buf + i * BUF_SZ, *ip, *l4, proto;
	struct us48_port *p, *o;
	struct us48_cmic *uo;
	struct zc_flow *z;
	__sum16 *ipc, *l4c;
	__be32 saddr, daddr;
	__be16 sport, dport, old;
	__le32 *dcb;
	bool l4ck;

	if ((w15 & DCB_W15_ERR) || len < ETH_ZLEN + ETH_FCS_LEN || len > BUF_SZ)
		goto skip;
	p = us48_port_by_lport(u, le32_to_cpu(u->rx_dcb[16 * i + 12]) & 0xff);
	if (!p || !p->open || READ_ONCE(p->br))
		goto skip;
	dma_sync_single_for_cpu(u->dma_dev, slot, ZC_HDR, DMA_BIDIRECTIONAL);
	if (get_unaligned_be16(d + 12) == ETH_P_8021Q) {
		if ((get_unaligned_be16(d + 14) & VLAN_VID_MASK) != READ_ONCE(p->rx_vid))
			goto skip;
		l2 += VLAN_HLEN;
	}
	wire = len - ETH_FCS_LEN - (l2 - ETH_HLEN);	/* frame as it leaves, without tag and FCS */
	ip = d + l2;
	if (get_unaligned_be16(ip - 2) != ETH_P_IP || ip[0] != 0x45 || ip[8] <= 1 || wire < ETH_ZLEN ||
	    (get_unaligned_be16(ip + 6) & (IP_MF | IP_OFFSET)))
		goto skip;
	proto = ip[9];
	tot = get_unaligned_be16(ip + 2);
	l4 = ip + sizeof(struct iphdr);
	if (l2 + tot + ETH_FCS_LEN > len)
		goto skip;
	if (proto == IPPROTO_TCP) {
		if (tot < sizeof(struct iphdr) + sizeof(struct tcphdr) || (l4[13] & (TCPHDR_SYN | TCPHDR_FIN | TCPHDR_RST)))
			goto skip;	/* connection state changes stay with conntrack */
		l4c = (__sum16 *)(l4 + 16);
	} else if (proto == IPPROTO_UDP) {
		if (tot < sizeof(struct iphdr) + 8)
			goto skip;
		l4c = (__sum16 *)(l4 + 6);
	} else {
		goto skip;
	}
	saddr = get_unaligned((__be32 *)(ip + 12));
	daddr = get_unaligned((__be32 *)(ip + 16));
	sport = get_unaligned((__be16 *)l4);
	dport = get_unaligned((__be16 *)(l4 + 2));

	rcu_read_lock();
	hlist_for_each_entry_rcu(z, &zc_tbl[zc_hash(saddr, daddr, sport, dport, proto)], node)
		if (z->saddr == saddr && z->daddr == daddr && z->sport == sport && z->dport == dport &&
		    z->proto == proto && z->in == p)
			break;
	if (!z) {
		zs.miss++;
		goto out;
	}
	o = z->out;
	uo = o->u;
	if (!READ_ONCE(o->open) || !netif_carrier_ok(o->ndev) || tot > READ_ONCE(o->ndev->mtu)) {
		zs.miss++;
		goto out;
	}
	if (uo == u) {
		base = u->rx_buf_dma;
	} else if (READ_ONCE(u->zc_xok)) {
		base = u->zc_xdma;
	} else {
		zs.nomap++;
		goto out;
	}
	spin_lock(&uo->tx_lock);
	us48_tx_reap_locked(uo);	/* every frame: a finished chain relaunches now, not at the end of the NAPI batch */
	if (uo->tx_head - uo->tx_tail >= TX_RING) {
		spin_unlock(&uo->tx_lock);
		zs.busy++;
		goto out;
	}

	ipc = (__sum16 *)(ip + 10);
	l4ck = proto == IPPROTO_TCP || *l4c;	/* UDP checksum 0 = none */
	if (z->set & ZC_SADDR) {
		csum_replace4(ipc, saddr, z->nsaddr);
		if (l4ck)
			csum_replace4(l4c, saddr, z->nsaddr);
		put_unaligned(z->nsaddr, (__be32 *)(ip + 12));
	}
	if (z->set & ZC_DADDR) {
		csum_replace4(ipc, daddr, z->ndaddr);
		if (l4ck)
			csum_replace4(l4c, daddr, z->ndaddr);
		put_unaligned(z->ndaddr, (__be32 *)(ip + 16));
	}
	if (z->set & ZC_SPORT) {
		if (l4ck)
			csum_replace2(l4c, sport, z->nsport);
		put_unaligned(z->nsport, (__be16 *)l4);
	}
	if (z->set & ZC_DPORT) {
		if (l4ck)
			csum_replace2(l4c, dport, z->ndport);
		put_unaligned(z->ndport, (__be16 *)(l4 + 2));
	}
	if (proto == IPPROTO_UDP && l4ck && !*l4c)
		*l4c = CSUM_MANGLED_0;
	old = get_unaligned((__be16 *)(ip + 8));
	ip[8]--;
	csum_replace2(ipc, old, get_unaligned((__be16 *)(ip + 8)));
	if (z->set & ZC_DMAC)
		memcpy(d, z->dmac, ETH_ALEN);
	if (z->set & ZC_SMAC)
		memcpy(d + ETH_ALEN, z->smac, ETH_ALEN);
	/* clean the rewritten lines to DDR; also the RX hand-back sync of this slot */
	dma_sync_single_for_device(u->dma_dev, slot, ZC_HDR, DMA_BIDIRECTIONAL);

	n = uo->tx_head % TX_RING;
	dcb = us48_tx_slot_dcb(uo, n);
	base += i * BUF_SZ;
	memset(dcb, 0, 128);
	dcb[0] = cpu_to_le32(base);
	dcb[1] = cpu_to_le32(12 | DCB_W1_CHAIN | DCB_W1_SG | DCB_W1_STAT | DCB_W1_HG);
	dcb[2] = cpu_to_le32(0x81000000);
	dcb[3] = cpu_to_le32(o->cfg->lport);
	dcb[4] = cpu_to_le32(0x00040000);		/* txq 0 */
	dcb[16] = cpu_to_le32(base + l2 - 2);
	/* ethertype .. old FCS: XLMAC CRC mode 'replace' overwrites the last 4 bytes with the new FCS */
	dcb[17] = cpu_to_le32((len - (l2 - 2)) | DCB_W1_STAT | DCB_W1_HG);
	memcpy(&dcb[18], &dcb[2], 16);
	uo->tx_meta[n] = z->out_idx << 16 | wire;
	uo->tx_head++;
	us48_tx_launch(uo);		/* idle engine: start now; busy: the reap above chains the backlog */
	spin_unlock(&uo->tx_lock);
	u->zc_kick |= BIT(uo->modid);

	z->pkts++;
	z->bytes += tot;
	z->lastused = jiffies;
	rcu_read_unlock();
	p->ndev->stats.rx_packets++;
	p->ndev->stats.rx_bytes += wire;
	zs.fwd++;
	if (uo != u)
		zs.xunit++;
	return true;
out:
	rcu_read_unlock();
	return false;
skip:
	zs.skip++;
	return false;
}

void us48_zc_kick(struct us48_cmic *u)
{
	u8 k = u->zc_kick;
	int b;

	u->zc_kick = 0;
	rcu_read_lock();
	for (b = 0; b < 2; b++) {
		struct us48_cmic *uo = READ_ONCE(zc_units[b]);

		if (!(k & BIT(b)) || !uo)
			continue;
		spin_lock(&uo->tx_lock);
		us48_tx_reap_locked(uo);
		us48_tx_launch(uo);
		spin_unlock(&uo->tx_lock);
	}
	rcu_read_unlock();
}

void us48_zc_unit_init(struct us48_cmic *u)
{
	mutex_lock(&zc_mutex);
	WRITE_ONCE(zc_units[u->modid], u);
	mutex_unlock(&zc_mutex);
}

void us48_zc_unit_exit(struct us48_cmic *u)
{
	struct us48_cmic *peer;
	struct hlist_node *t;
	struct zc_flow *z;
	unsigned int h, k;
	int ret;

	mutex_lock(&zc_mutex);
	if (zc_units[u->modid] != u) {
		mutex_unlock(&zc_mutex);
		return;
	}
	WRITE_ONCE(zc_units[u->modid], NULL);
	spin_lock_bh(&zc_lock);
	for (k = 0; k < ARRAY_SIZE(zc_tbl); k++)
		hlist_for_each_entry_safe(z, t, &zc_tbl[k], node)
			if (z->in->u == u || z->out->u == u)
				zc_unlink(z);
	spin_unlock_bh(&zc_lock);
	synchronize_rcu();	/* no NAPI still on a removed flow */
	peer = zc_units[!u->modid];
	if (peer) {
		/* frames already queued on the peer may read our RX ring */
		h = READ_ONCE(peer->tx_head);
		ret = read_poll_timeout(READ_ONCE, k, (int)(k - h) >= 0, 100, ZC_DRAIN_US, false, peer->tx_tail);
		if (ret)
			dev_warn(u->dev, "zc: unit %u TX ring not drained after %u us (tail %u, head %u)\n", peer->modid,
				 ZC_DRAIN_US, k, h);
		zc_xunmap(u, peer);
		zc_xunmap(peer, u);
	}
	mutex_unlock(&zc_mutex);
}

static int zc_stats_get(char *buf, const struct kernel_param *kp)
{
	int n, b;

	n = sysfs_emit(buf, "zc %d flows %u fwd %lu xunit %lu miss %lu skip %lu busy %lu nomap %lu adds %lu rejects %lu dels %lu binds %lu\n",
		       READ_ONCE(us48_zc), zc_nflows, zs.fwd, zs.xunit, zs.miss, zs.skip, zs.busy, zs.nomap, zs.adds,
		       zs.rejects, zs.dels, zs.binds);
	mutex_lock(&zc_mutex);
	for (b = 0; b < 2; b++)
		if (zc_units[b])
			n += sysfs_emit_at(buf, n, "unit %d: rx ring %pad, mapped for the other unit: %s\n", b,
					   &zc_units[b]->rx_buf_dma, zc_units[b]->zc_xok ? "yes" : "no");
	mutex_unlock(&zc_mutex);
	return n;
}
static const struct kernel_param_ops zc_stats_ops = { .get = zc_stats_get };
module_param_cb(zc_stats, &zc_stats_ops, NULL, 0444);
MODULE_PARM_DESC(zc_stats, "zc fast path counters (fwd = forwarded in place, xunit = of those to the other unit)");
