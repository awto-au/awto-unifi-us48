// SPDX-License-Identifier: GPL-2.0
/*
 * S-channel failure counters (both units) and unit 1 PCIe error interrupts (#225).
 * CMIC has no S-channel error interrupt bit (STAT0 SCHAN_OP_DONE is completion only): failures are counted where the op returns.
 * Unit 1: IRQ_STAT1 PCIE_ECRC_ERR_INTR (b1) + PCIEINTF_NEEDS_CLEANUP (b27) -> PCIE_IRQ_MASK1 -> the shared INTx (hr2_regs.tsv).
 * One shot: the handler masks the bit, a 1 s work reports + re-arms it only once STAT1 shows it clear (<= 1 irq/s per source).
 */
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/ratelimit.h>
#include "us48_cmic.h"
#include "bcm_cmic.h"

#define CMC0_SCHAN_ERR		0x31008
#define CMC0_IRQ_STAT1		0x31404
#define CMC0_PCIE_IRQ_MASK1	0x31418
#define STAT1_ECRC		BIT(1)
#define STAT1_CLEANUP		BIT(27)
#define STAT1_ERRS		(STAT1_ECRC | STAT1_CLEANUP)
#define SCHAN_CTRL_SER_FAIL	BIT(20)
#define SCHAN_CTRL_NACK		BIT(21)
#define SCHAN_CTRL_TIMEOUT	BIT(22)
#define REARM_DELAY		HZ	/* caps each source at 1 interrupt/s while its status stays asserted */

static bool pcie_err_irq = true;
module_param(pcie_err_irq, bool, 0444);
MODULE_PARM_DESC(pcie_err_irq, "unit 1: raise PCIE_ECRC_ERR / PCIEINTF_NEEDS_CLEANUP on the PCIe INTx, count + log (0 = off, #225)");

static struct us48_cmic *err_units[2];
static DEFINE_MUTEX(err_lock);

static u32 err_rd(struct us48_cmic *u, u32 off)
{
	return ioread32(u->cmic + off);
}

/* PCIE_IRQ_MASK1 read-modify-write; read back after a mask: the write is posted and the line is shared. */
static void err_mask(struct us48_cmic *u, u32 bits, bool on)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&u->irq_lock, flags);
	v = err_rd(u, CMC0_PCIE_IRQ_MASK1);
	iowrite32(on ? v | bits : v & ~bits, u->cmic + CMC0_PCIE_IRQ_MASK1);
	if (!on)
		err_rd(u, CMC0_PCIE_IRQ_MASK1);
	spin_unlock_irqrestore(&u->irq_lock, flags);
}

/* Caller holds that unit's schan_seq; ret is bcm_cmic_schan_raw's. */
void us48_err_schan(struct us48_cmic *u, u32 op, u32 blk, u32 addr, int ret)
{
	struct us48_err *e = &u->err;
	u32 ctrl = u->cu.err_ctrl, serr;

	if (ret == -ENOENT) {	/* expected NACK: key absent / FIFO empty */
		atomic_inc(&e->schan_quiet_nack);
		return;
	}
	if (ret != -EIO && ret != -ETIMEDOUT)
		return;
	serr = err_rd(u, CMC0_SCHAN_ERR);
	atomic_inc(&e->schan_fail);
	if (ctrl & SCHAN_CTRL_NACK)
		atomic_inc(&e->schan_nack);
	if (ctrl & SCHAN_CTRL_SER_FAIL)
		atomic_inc(&e->schan_ser);
	if (ctrl & SCHAN_CTRL_TIMEOUT)
		atomic_inc(&e->schan_timeout);
	if (ret == -ETIMEDOUT)
		atomic_inc(&e->schan_nodone);
	e->last_op = op;
	e->last_blk = blk;
	e->last_addr = addr;
	e->last_ctrl = ctrl;
	e->last_serr = serr;
	dev_warn_ratelimited(u->dev, "unit %u schan op %02x blk %u addr %08x failed (%d): ctrl %08x SCHAN_ERR %08x\n",
			     u->modid, op, blk, addr, ret, ctrl, serr);
}

/* INTx handler, only when no DMA source is pending: a level error bit keeps the line up once the DMA source is masked. */
bool us48_err_irq(struct us48_cmic *u)
{
	struct us48_err *e = &u->err;
	u32 st;

	if (!READ_ONCE(e->armed))
		return false;
	st = err_rd(u, CMC0_IRQ_STAT1) & READ_ONCE(e->unmasked) & STAT1_ERRS;
	if (!st)
		return false;
	err_mask(u, st, false);
	WRITE_ONCE(e->unmasked, e->unmasked & ~st);
	e->off |= st;
	e->stat1 = st;
	if (st & STAT1_ECRC)
		atomic_inc(&e->pcie_ecrc);
	if (st & STAT1_CLEANUP)
		atomic_inc(&e->pcie_cleanup);
	schedule_delayed_work(&e->work, REARM_DELAY);
	return true;
}

static void err_read_pcie(struct us48_cmic *u)
{
	struct us48_err *e = &u->err;
	struct pci_dev *pdev;
	int pos;
	u16 lnk = 0;

	if (!u->dma_dev || !dev_is_pci(u->dma_dev))
		return;
	pdev = to_pci_dev(u->dma_dev);
	pos = pci_find_ext_capability(pdev, PCI_EXT_CAP_ID_ERR);
	if (pos) {	/* read only: the AER driver owns clearing */
		pci_read_config_dword(pdev, pos + PCI_ERR_UNCOR_STATUS, &e->aer_uncor);
		pci_read_config_dword(pdev, pos + PCI_ERR_COR_STATUS, &e->aer_cor);
	}
	pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &lnk);
	e->lnksta = lnk;
}

static void err_work(struct work_struct *w)
{
	struct us48_err *e = container_of(w, struct us48_err, work.work);
	struct us48_cmic *u = container_of(e, struct us48_cmic, err);
	u32 off = e->off, stat1, clear;

	if (!READ_ONCE(e->armed))
		return;
	stat1 = err_rd(u, CMC0_IRQ_STAT1);
	err_read_pcie(u);
	dev_warn_ratelimited(u->dev, "unit %u PCIe error status: STAT1 %08x (ECRC %u, NEEDS_CLEANUP %u) AER uncor %08x cor %08x LNKSTA %04x\n",
			     u->modid, stat1, atomic_read(&e->pcie_ecrc), atomic_read(&e->pcie_cleanup), e->aer_uncor,
			     e->aer_cor, e->lnksta);
	clear = off & ~stat1;
	if (off & stat1) {
		atomic_inc(&e->pcie_stuck);
		schedule_delayed_work(&e->work, REARM_DELAY);
	}
	if (clear) {
		e->off &= ~clear;
		WRITE_ONCE(e->unmasked, e->unmasked | clear);
		err_mask(u, clear, true);
	}
}

int us48_err_init(struct us48_cmic *u)
{
	struct us48_err *e = &u->err;

	INIT_DELAYED_WORK(&e->work, err_work);
	mutex_lock(&err_lock);
	err_units[u->modid] = u;
	mutex_unlock(&err_lock);
	if (u->irq_mode != 2 || !pcie_err_irq)
		return 0;
	e->unmasked = STAT1_ERRS;
	WRITE_ONCE(e->armed, true);
	err_mask(u, STAT1_ERRS, true);
	return 0;
}

/* Idempotent: unbind and quiesce both call it. */
void us48_err_exit(struct us48_cmic *u)
{
	struct us48_err *e = &u->err;

	if (READ_ONCE(e->armed)) {
		WRITE_ONCE(e->armed, false);
		err_mask(u, STAT1_ERRS, false);
		if (u->pcie_irq)
			synchronize_irq(u->pcie_irq);
		cancel_delayed_work_sync(&e->work);
	}
	mutex_lock(&err_lock);
	if (err_units[u->modid] == u)
		err_units[u->modid] = NULL;
	mutex_unlock(&err_lock);
}

static int err_stats_get(char *buf, const struct kernel_param *kp)
{
	int n = 0, i;

	mutex_lock(&err_lock);
	for (i = 0; i < 2; i++) {
		struct us48_cmic *u = err_units[i];
		struct us48_err *e;

		if (!u)
			continue;
		e = &u->err;
		n += sysfs_emit_at(buf, n, "unit %d schan: fail %d nack %d ser_check_fail %d timeout %d nodone %d quiet_nack %d last op %02x blk %u addr %08x ctrl %08x schan_err %08x\n",
				   i, atomic_read(&e->schan_fail), atomic_read(&e->schan_nack), atomic_read(&e->schan_ser),
				   atomic_read(&e->schan_timeout), atomic_read(&e->schan_nodone),
				   atomic_read(&e->schan_quiet_nack), e->last_op, e->last_blk, e->last_addr, e->last_ctrl,
				   e->last_serr);
		if (u->irq_mode == 2)
			n += sysfs_emit_at(buf, n, "unit %d pcie: armed %d ecrc %d needs_cleanup %d stuck %d masked %x last_stat1 %08x aer_uncor %08x aer_cor %08x lnksta %04x\n",
					   i, e->armed, atomic_read(&e->pcie_ecrc), atomic_read(&e->pcie_cleanup),
					   atomic_read(&e->pcie_stuck), e->off, e->stat1, e->aer_uncor, e->aer_cor, e->lnksta);
	}
	mutex_unlock(&err_lock);
	return n;
}

static const struct kernel_param_ops err_stats_ops = { .get = err_stats_get };
module_param_cb(err_stats, &err_stats_ops, NULL, 0444);
MODULE_PARM_DESC(err_stats, "per unit: S-channel failures by ctrl bit (nack/ser_check_fail/timeout/nodone), quiet NACKs; unit 1 PCIe error irqs, AER, link status");
