// SPDX-License-Identifier: GPL-2.0
/*
 * CMIC hardware linkscan for the copper ports (#227, docs/linkscan.md).
 * - The CMIC reads BMSR bit 2 of every PHY in CMIC_MIIM_SCAN_PORTS_0 and raises IRQ_STAT1.PHY_LINKSCAN_LINKSTATUS_CHD.
 * - The handler only kicks phylib (phy_mac_interrupt): phylib stays the source of link, speed and duplex.
 * - Unit 0: us48_cmic_irq hwirq 3 (STAT1 bit 3). Unit 1: shared PCIe INTx through CMC0_PCIE_IRQ_MASK1.
 * - The scan engine shares the MIIM master with software accesses: it is paused around each one (miim_hold hook).
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/phy.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "us48_cmic.h"

/* regdb names (regdb/hr2_regs.tsv); one scan engine per CMIC */
#define LS_SCAN_CTRL		0x11008	/* CMIC_MIIM_SCAN_CTRL */
#define LS_CTRL_LINK_EN		BIT(0)	/* MIIM_LINK_SCAN_EN */
/* ADDR_MAP_ENABLE b29 | OVER_RIDE_EXT_MDIO_MSTR_CNTRL b28 | RX_PAUSE_BIT_POS 1: the value stock writes at init (init-phases-u0.md) */
#define LS_CTRL_BASE		0x30001000
#define LS_SCAN_STATUS		0x1100c	/* CMIC_MIIM_SCAN_STATUS */
#define LS_STATUS_BUSY		BIT(0)	/* MIIM_SCAN_BUSY */
#define LS_AUTO_SCAN_ADDRESS	0x11010	/* CMIC_MIIM_AUTO_SCAN_ADDRESS: CLAUSE_22_REGADR 25:21, LINK_STATUS_BIT_POSITION 30:26 */
#define LS_LINK_STATUS_0	0x11018	/* CMIC_MIIM_LINK_STATUS_0 */
#define LS_SCAN_PORTS_0		0x1103c	/* CMIC_MIIM_SCAN_PORTS_0 */
#define LS_INT_SEL_MAP_0	0x11060	/* CMIC_MIIM_INT_SEL_MAP_0: bit = port's PHY on the internal bus */
#define LS_BUS_SEL_MAP		0x1106c	/* CMIC_MIIM_BUS_SEL_MAP_9_0, then _19_10 ...: 3 bits per port, 10 ports per word */
#define LS_PHY_ADDR_MAP		0x11094	/* CMIC_MIIM_EXT_PHY_ADDR_MAP_3_0, then _7_4 ...: 8 bits (PHY_ID 4:0) per port, 4 ports per word */
#define LS_CLR_SCAN_STATUS	0x11124	/* CMIC_MIIM_CLR_SCAN_STATUS */
#define LS_CLR_LINK_CHANGE	BIT(4)	/* CLR_LINK_STATUS_CHANGE */
#define LS_IRQ_STAT1		0x31404	/* CMIC_CMC0_IRQ_STAT1 */
#define LS_PCIE_IRQ_MASK1	0x31418	/* CMIC_CMC0_PCIE_IRQ_MASK1 */
#define LS_IRQ_LINKSCAN		BIT(3)	/* PHY_LINKSCAN_LINKSTATUS_CHD; us48_cmic_irq hwirq 3 */
#define LS_HWIRQ		3

/* IEEE 802.3 22.2.4.2: BMSR (reg 1) bit 2 = link status; the same bit phylib's genphy_update_link reads */
#define LS_REG			MII_BMSR
#define LS_BIT			2
#define LS_AUTO_SCAN_VAL	((LS_REG << 21) | (LS_BIT << 26))

/* Every scan register (SCAN_PORTS, LINK_STATUS, INT_SEL/BUS_SEL/EXT_PHY_ADDR maps) is indexed by PHYSICAL port on HR2
 * (OpenBCM link.c: port_l2p_mapping, no offset). ports/last/phy[] below use the same index. */
#define LS_MAXPORT		32	/* SCAN_PORTS_0 / LINK_STATUS_0 / INT_SEL_MAP_0 cover physical ports 0..31 */
/* One C22 frame = 64 bits at 2.5 MHz MDC = 26 us (MIIM_TIMEOUT_US comment); a pass = one frame per scanned port, x1.25. Expiry logged. */
#define LS_FRAME_US		26
/* Mode 2 only: phylib is kicked for every attached PHY this often, bounding a missed scan event to 5x the old 1 s poll at 1/5 the MDIO load. */
#define LS_BACKSTOP_MS		5000
/* Consecutive services that leave the status bit set after the clear: the source is not what we think; stop instead of storming. */
#define LS_STUCK_MAX		3

static uint linkscan;
module_param(linkscan, uint, 0444);
MODULE_PARM_DESC(linkscan, "copper link detection: 0 (default) = phylib polls each PHY once a second; 1 = CMIC linkscan interrupt kicks phylib, phylib poll kept; 2 = linkscan interrupt only + 5 s phylib kick (#227)");

struct us48_ls {
	struct us48_cmic *u;
	spinlock_t lock;		/* register RMWs, ports/phy/last/held */
	u32 ports;			/* scanned ports (bit = physical port) */
	u32 last;			/* hardware link bits at the last service */
	int held;			/* software MIIM transactions in flight */
	unsigned int busy_us;		/* scan pass bound while pausing */
	bool touched;			/* SCAN_CTRL written: exit must disable it */
	bool dead;			/* exited or storm-stopped: scan off */
	bool exited;			/* us48_ls_exit ran */
	bool nopoll;			/* mode 2 and running */
	int virq;			/* unit 0 */
	int pcie_irq;			/* unit 1 */
	struct phy_device *phy[LS_MAXPORT];
	struct delayed_work backstop;
	unsigned int nirq, nchg, nkick, stuck, busy_to;
	bool storm;
};

static struct us48_cmic *ls_units[2];

static u32 ls_rd(struct us48_ls *ls, u32 off) { return ioread32(ls->u->cmic + off); }
static void ls_wr(struct us48_ls *ls, u32 off, u32 v) { iowrite32(v, ls->u->cmic + off); }

static void ls_rmw(struct us48_ls *ls, u32 off, u32 mask, u32 val)
{
	ls_wr(ls, off, (ls_rd(ls, off) & ~mask) | val);
}

/* lock held: scan runs while ports are listed and no software MIIM transaction is in flight */
static void ls_ctrl(struct us48_ls *ls)
{
	bool on = ls->ports && !ls->held && !ls->dead;

	ls_wr(ls, LS_SCAN_CTRL, LS_CTRL_BASE | (on ? LS_CTRL_LINK_EN : 0));
	ls->touched = true;
}

void us48_ls_hold(struct bcm_cmic_unit *cu, bool hold)
{
	struct us48_cmic *u = cu->priv;
	struct us48_ls *ls = u ? READ_ONCE(u->ls) : NULL;
	unsigned long flags;
	u32 st;

	if (!ls)
		return;
	spin_lock_irqsave(&ls->lock, flags);
	if (hold) {
		if (!ls->held++ && ls->ports && !ls->dead) {
			ls_ctrl(ls);
			if (readl_poll_timeout_atomic(ls->u->cmic + LS_SCAN_STATUS, st, !(st & LS_STATUS_BUSY), 1, ls->busy_us)) {
				if (!ls->busy_to++)
					dev_err(ls->u->dev, "unit %u: linkscan still busy %u us after SCAN_CTRL disable (MIIM access races the scan)\n",
						ls->u->modid, ls->busy_us);
			}
		}
	} else if (!WARN_ON_ONCE(!ls->held) && !--ls->held && ls->ports && !ls->dead) {
		ls_ctrl(ls);
	}
	spin_unlock_irqrestore(&ls->lock, flags);
}

bool us48_ls_nopoll(const struct us48_cmic *u)
{
	struct us48_ls *ls = READ_ONCE(u->ls);

	return ls && ls->nopoll && !ls->dead;
}

/* lock held */
static void ls_map(struct us48_ls *ls, const struct port_cfg *c)
{
	u32 n = c->phys, sh;

	ls_rmw(ls, LS_INT_SEL_MAP_0, BIT(n), c->external_phy ? 0 : BIT(n));
	sh = n % 10 * 3;
	ls_rmw(ls, LS_BUS_SEL_MAP + 4 * (n / 10), GENMASK(2, 0) << sh, 0);
	sh = n % 4 * 8;
	ls_rmw(ls, LS_PHY_ADDR_MAP + 4 * (n / 4), GENMASK(4, 0) << sh, (u32)c->phy << sh);
}

void us48_ls_port_add(struct us48_port *p)
{
	struct us48_ls *ls = READ_ONCE(p->u->ls);
	u32 n = p->cfg->phys;
	unsigned long flags;

	if (!ls || ls->dead || !p->cfg->copper || !p->ndev->phydev)
		return;
	spin_lock_irqsave(&ls->lock, flags);
	ls_map(ls, p->cfg);
	ls->phy[n] = p->ndev->phydev;
	ls->last = (ls->last & ~BIT(n)) | (ls_rd(ls, LS_LINK_STATUS_0) & BIT(n));
	ls->ports |= BIT(n);
	ls_wr(ls, LS_SCAN_PORTS_0, ls->ports);
	ls_ctrl(ls);
	spin_unlock_irqrestore(&ls->lock, flags);
}

void us48_ls_port_del(struct us48_port *p)
{
	struct us48_ls *ls = READ_ONCE(p->u->ls);
	u32 n = p->cfg->phys;
	unsigned long flags;

	if (!ls || !p->cfg->copper)
		return;
	spin_lock_irqsave(&ls->lock, flags);
	ls->ports &= ~BIT(n);
	ls->phy[n] = NULL;
	ls_wr(ls, LS_SCAN_PORTS_0, ls->ports);
	ls_ctrl(ls);
	spin_unlock_irqrestore(&ls->lock, flags);
}

/* Source off: unit 0 masks the us48_cmic_irq line, unit 1 the endpoint's PCIE_IRQ_MASK1 bit (u->irq_lock: shared register). */
static void ls_irq_enable(struct us48_ls *ls, bool on)
{
	struct us48_cmic *u = ls->u;
	unsigned long flags;
	u32 v;

	if (u->modid == 0) {
		if (on)
			enable_irq(ls->virq);
		else
			disable_irq_nosync(ls->virq);
		return;
	}
	spin_lock_irqsave(&u->irq_lock, flags);
	v = ls_rd(ls, LS_PCIE_IRQ_MASK1);
	ls_wr(ls, LS_PCIE_IRQ_MASK1, on ? v | LS_IRQ_LINKSCAN : v & ~LS_IRQ_LINKSCAN);
	ls_rd(ls, LS_PCIE_IRQ_MASK1);	/* posted write: the read returns after the INTx deassert reached the root complex */
	spin_unlock_irqrestore(&u->irq_lock, flags);
}

/* hardirq: clear the change latch first (a change during the read below sets it again), then diff the link bits */
static void ls_service(struct us48_ls *ls)
{
	unsigned long flags;
	unsigned long chg;
	u32 now;
	int n;

	spin_lock_irqsave(&ls->lock, flags);
	ls_wr(ls, LS_CLR_SCAN_STATUS, LS_CLR_LINK_CHANGE);
	now = ls_rd(ls, LS_LINK_STATUS_0);
	chg = (now ^ ls->last) & ls->ports;
	ls->last = (ls->last & ~ls->ports) | (now & ls->ports);
	ls->nirq++;
	for_each_set_bit(n, &chg, LS_MAXPORT) {
		ls->nchg++;
		if (ls->phy[n])
			phy_mac_interrupt(ls->phy[n]);
	}
	if (ls_rd(ls, LS_IRQ_STAT1) & LS_IRQ_LINKSCAN) {
		if (++ls->stuck >= LS_STUCK_MAX && !ls->storm) {
			ls->storm = true;
			ls->dead = true;
			ls_ctrl(ls);
			ls_irq_enable(ls, false);
			dev_err(ls->u->dev, "unit %u: linkscan IRQ_STAT1 bit 3 stays set after CLR_LINK_STATUS_CHANGE (%u times): linkscan stopped, links need linkscan=0\n",
				ls->u->modid, ls->stuck);
		}
	} else {
		ls->stuck = 0;
	}
	spin_unlock_irqrestore(&ls->lock, flags);
}

static irqreturn_t ls_irq_unit0(int irq, void *data)
{
	ls_service(data);
	return IRQ_HANDLED;
}

/* Shared INTx: ours only when the linkscan bit is pending and unmasked. */
static irqreturn_t ls_irq_unit1(int irq, void *data)
{
	struct us48_ls *ls = data;

	if (!(ls_rd(ls, LS_IRQ_STAT1) & ls_rd(ls, LS_PCIE_IRQ_MASK1) & LS_IRQ_LINKSCAN))
		return IRQ_NONE;
	ls_service(ls);
	ls_rd(ls, LS_IRQ_STAT1);	/* flush the clear before the line is re-sampled */
	return IRQ_HANDLED;
}

static void ls_backstop(struct work_struct *w)
{
	struct us48_ls *ls = container_of(w, struct us48_ls, backstop.work);
	unsigned long flags;
	int n;

	spin_lock_irqsave(&ls->lock, flags);
	for (n = 0; n < LS_MAXPORT; n++) {
		if (ls->phy[n]) {
			ls->nkick++;
			phy_mac_interrupt(ls->phy[n]);
		}
	}
	spin_unlock_irqrestore(&ls->lock, flags);
	if (!READ_ONCE(ls->dead))
		schedule_delayed_work(&ls->backstop, msecs_to_jiffies(LS_BACKSTOP_MS));
}

static int ls_irq_setup(struct us48_ls *ls)
{
	struct us48_cmic *u = ls->u;
	int ret;

	if (u->modid == 0) {
		struct device_node *np = of_find_compatible_node(NULL, NULL, "ubnt,us48-cmic-irq");
		struct irq_domain *dom = np ? irq_find_host(np) : NULL;

		of_node_put(np);
		if (!dom) {
			dev_err(u->dev, "linkscan: no us48_cmic_irq domain: load us48_cmic_irq first\n");
			return -ENODEV;
		}
		ls->virq = irq_create_mapping(dom, LS_HWIRQ);
		if (!ls->virq)
			return -ENOMEM;
		return devm_request_irq(u->dev, ls->virq, ls_irq_unit0, IRQF_NO_AUTOEN, "us48-cmic-ls", ls);
	}
	ls->pcie_irq = dev_is_pci(u->dma_dev) ? to_pci_dev(u->dma_dev)->irq : 0;
	if (!ls->pcie_irq) {
		dev_err(u->dev, "linkscan: unit %u PCI device has no INTx irq\n", u->modid);
		return -ENODEV;
	}
	if (u->irq_mode != 2)
		spin_lock_init(&u->irq_lock);	/* dma_irq=0: the DMA setup did not */
	ret = devm_request_irq(u->dev, ls->pcie_irq, ls_irq_unit1, IRQF_SHARED, "us48-cmic1-ls", ls);
	return ret;
}

void us48_ls_init(struct us48_cmic *u)
{
	struct us48_ls *ls;
	int i, ncopper = 0, ret;

	if (!linkscan || linkscan > 2) {
		if (linkscan > 2)
			dev_err(u->dev, "unit %u: linkscan=%u not in 0..2, phylib polls\n", u->modid, linkscan);
		return;
	}
	for (i = 0; i < u->nports; i++) {
		if (!u->cfgs[i].copper)
			continue;
		ncopper++;
		if (u->cfgs[i].phys >= LS_MAXPORT) {
			dev_err(u->dev, "unit %u: linkscan: copper physical port %u beyond SCAN_PORTS_0, phylib polls\n", u->modid, u->cfgs[i].phys);
			return;
		}
	}
	if (!ncopper || u->modid > 1)
		return;
	ls = devm_kzalloc(u->dev, sizeof(*ls), GFP_KERNEL);
	if (!ls) {
		dev_err(u->dev, "unit %u: linkscan: out of memory, phylib polls\n", u->modid);
		return;
	}
	ls->u = u;
	spin_lock_init(&ls->lock);
	INIT_DELAYED_WORK(&ls->backstop, ls_backstop);
	ls->busy_us = ncopper * LS_FRAME_US * 5 / 4;
	ret = ls_irq_setup(ls);
	if (ret) {
		dev_err(u->dev, "unit %u: linkscan: interrupt setup failed (%d), phylib polls\n", u->modid, ret);
		return;
	}
	/* link bit = BMSR b2, not flipped; scan stays off until the first PHY attaches */
	ls_wr(ls, LS_AUTO_SCAN_ADDRESS, LS_AUTO_SCAN_VAL);
	ls_wr(ls, LS_CLR_SCAN_STATUS, LS_CLR_LINK_CHANGE);
	ls->nopoll = linkscan == 2;
	u->cu.miim_hold = us48_ls_hold;
	WRITE_ONCE(u->ls, ls);
	WRITE_ONCE(ls_units[u->modid], u);
	ls_irq_enable(ls, true);
	if (ls->nopoll)
		schedule_delayed_work(&ls->backstop, msecs_to_jiffies(LS_BACKSTOP_MS));
	dev_info(u->dev, "unit %u: CMIC linkscan mode %u, %d copper ports, irq %d\n", u->modid, linkscan, ncopper,
		 u->modid ? ls->pcie_irq : ls->virq);
}

void us48_ls_exit(struct us48_cmic *u)
{
	struct us48_ls *ls = READ_ONCE(u->ls);
	unsigned long flags;

	if (!ls || ls->exited)
		return;
	ls->exited = true;
	WRITE_ONCE(ls_units[u->modid], NULL);
	spin_lock_irqsave(&ls->lock, flags);
	ls->dead = true;
	ls->nopoll = false;
	ls->ports = 0;
	ls_wr(ls, LS_SCAN_PORTS_0, 0);
	ls_ctrl(ls);
	spin_unlock_irqrestore(&ls->lock, flags);
	ls_irq_enable(ls, false);
	if (u->modid)
		synchronize_irq(ls->pcie_irq);
	else
		synchronize_irq(ls->virq);
	cancel_delayed_work_sync(&ls->backstop);
}

static int ls_stats_get(char *buf, const struct kernel_param *kp)
{
	int n = 0, i, k;

	for (i = 0; i < 2; i++) {
		struct us48_cmic *u = READ_ONCE(ls_units[i]);
		struct us48_ls *ls = u ? u->ls : NULL;
		u32 phylink = 0;

		if (!ls)
			continue;
		for (k = 0; k < LS_MAXPORT; k++)
			if (ls->phy[k] && ls->phy[k]->link)
				phylink |= BIT(k);
		n += sysfs_emit_at(buf, n,
				   "unit %d: mode %u ports %08x hw %08x phylib %08x irq %u chg %u kick %u stuck %u busy_to %u scan_status %08x\n",
				   i, linkscan, ls->ports, ls_rd(ls, LS_LINK_STATUS_0) & ls->ports, phylink & ls->ports, ls->nirq,
				   ls->nchg, ls->nkick, ls->stuck, ls->busy_to, ls_rd(ls, LS_SCAN_STATUS));
	}
	return n;
}
static const struct kernel_param_ops ls_stats_ops = { .get = ls_stats_get };
module_param_cb(linkscan_stats, &ls_stats_ops, NULL, 0444);
