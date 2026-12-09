// SPDX-License-Identifier: GPL-2.0
/*
 * us48_cmc1tx: unit 1 CMC1 packet DMA against unit 1 SRAM (0x1b000000) driven from a1, no a2 code (#214).
 * Binds the unused aux device us48_pci.bustest.0 (do not load with us48_bustest). Touches CMC1 only, never CMC0.
 * sysfs on the aux device (the normal image has no debugfs):
 *   cmd "tx LEN PORT NPKT MS FLAGS CTRLX"  PORT = logical port | txq << 8; LEN incl FCS; numbers C-style base
 *   result: last result line
 * FLAGS: bit0 STAT on DCBs, bit1 one DCB per packet, bit2 no ring (single pass), bit3 DCBs + frame in a1 host RAM
 * over PCIe (CMC1 remap = case A for the run), bit4 also RX on CMC1 ch1 into SRAM admitting CPU COS = txq only,
 * bit5 RX without RLD_STS_UPD_DIS, bits 9:8 = extra TX channels (ch2, ch3) on the same ring. CTRLX = extra TX
 * DMA_CTRL bits. bit10 = burst mode: MS = number of single-pass bursts of NPKT frames, timed per burst. PORT 0 (CPU port) with txq 0 loops TX frames back into RX (txq > 0 is dropped by the chip).
 */
#include <linux/auxiliary_bus.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/slab.h>
#include "us48_hwdb.h"
#include "us48_pci.h"

#define CMC0		0x31000U
#define CMC1		0x32000U
#define DMA_CTRL(ch)	(CMC1 + 0x140 + 4 * (ch))
#define DMA_STAT	(CMC1 + 0x150)
#define DMA_DESC(ch)	(CMC1 + 0x158 + 4 * (ch))
#define DMA_STAT_CLR	(CMC1 + 0x1a4)
#define PKT_CNT(ch)	(CMC1 + 0x480 + 8 * (ch))	/* +0 RX, +4 TX */
#define COS_RX_0(c, ch)	((c) + 0x168 + 8 * (ch))
#define COS_RX_1(c, ch)	((c) + 0x16c + 8 * (ch))
#define REMAP(i)	(CMC1 + ((i) < 3 ? 0x474 + 4 * (i) : 0x4ac))
static const u32 remap_a[4] = { 0x144d2450, 0x19617595, 0x1e75c6da, 0x1f };	/* case A, driver-internals 14.1 */
#define TX_CH		0
#define RX_CH		1
#define CTRL_DIR_TX	BIT(0)
#define CTRL_EN		BIT(1)
#define CTRL_ABORT	BIT(2)
#define CTRL_RLD_STS_UPD_DIS BIT(7)
#define STAT_ACTIVE(ch)	BIT(8 + (ch))
#define W1_CHAIN	BIT(16)
#define W1_SG		BIT(17)
#define W1_RELOAD	BIT(18)
#define W1_HG		BIT(19)
#define W1_STAT		BIT(20)
#define SRAM		HW_A2_SRAM_BASE
/* SRAM layout: TX DCBs | RX DCBs (16) | TX frame (2 KiB) | RX buffers */
#define TXDCB_OFF	0x0000U
#define RXDCB_OFF	0x0880U
#define TXBUF_OFF	0x0c80U
#define RXBUF_OFF	0x1480U
#define MAX_TXDCB	34
#define MAX_RXDCB	15
/* abort: one in-flight DCB + frame from SRAM, ~20 us est; 200 us = 10x, expiry is logged and fatal for the run */
#define ABORT_POLL_US	200

struct cx {
	struct device *dev;
	struct us48_pci *p;
	void __iomem *cmic;
	struct mutex lock;
	char res[640];
};

static u32 rd(struct cx *c, u32 off) { return readl(c->cmic + off); }
static void wr(struct cx *c, u32 off, u32 v) { writel(v, c->cmic + off); }

/* 4 KiB window pages; sram[] is SRAM-sized and moved to/from the chip under the window lock */
static int sram_xfer(struct cx *c, u32 *sram, bool write)
{
	u32 pg;

	for (pg = 0; pg < HW_A2_SRAM_SIZE; pg += 0x1000) {
		void __iomem *va = us48_pci_win_get(c->p, SRAM + pg);

		if (IS_ERR(va))
			return PTR_ERR(va);
		if (write)
			__iowrite32_copy(va, sram + pg / 4, 0x1000 / 4);
		else
			__ioread32_copy(sram + pg / 4, va, 0x1000 / 4);
		readl(va);	/* flush posted writes before the window moves */
		us48_pci_win_put(c->p);
	}
	return 0;
}

static void put_dcb(u32 *d, u32 addr, u32 w1, u32 port, u32 txq)
{
	d[0] = addr;
	d[1] = w1;
	if (w1 & W1_HG) {	/* module header as bcm_cmic_hr2.c TX */
		d[2] = 0x81000000;
		d[3] = port;
		d[4] = 0x00040000 | (txq << 8);
	}
}

static int abort_ch(struct cx *c, int ch, u32 dir, u32 *stat_out)
{
	u32 st;
	int ret = 0;

	wr(c, DMA_CTRL(ch), rd(c, DMA_CTRL(ch)) | CTRL_EN | CTRL_ABORT);
	if (readl_poll_timeout_atomic(c->cmic + DMA_STAT, st, !(st & STAT_ACTIVE(ch)), 5, ABORT_POLL_US)) {
		dev_err(c->dev, "abort ch%d timed out after %d us: DMA_STAT %08x DMA_CTRL %08x\n", ch, ABORT_POLL_US,
			st, rd(c, DMA_CTRL(ch)));
		ret = -ETIMEDOUT;
	}
	wr(c, DMA_CTRL(ch), dir);
	wr(c, DMA_STAT_CLR, BIT(ch));
	*stat_out = rd(c, DMA_STAT);
	return ret;
}


/*
 * Stop a TX ring without ABORT (an abort mid-frame into the CPU-port loop wedges the chip's TX path, #214): clear CHAIN
 * on the last data DCB, wait for CHAIN_DONE. Limit = 3 laps of the ring at <= 7 us per 1518 B frame, 16 frames, 2 DCBs
 * (~110 us per lap) = 400 us; expiry is logged and falls back to ABORT.
 */
#define STOP_POLL_US	400
static int stop_tx(struct cx *c, int ch, u32 dir, u32 *stat_out)
{
	u32 st;

	if (readl_poll_timeout_atomic(c->cmic + DMA_STAT, st, (st & BIT(ch)) || !(st & STAT_ACTIVE(ch)), 5, STOP_POLL_US)) {
		dev_err(c->dev, "stop ch%d: no CHAIN_DONE after %d us, DMA_STAT %08x: abort\n", ch, STOP_POLL_US, st);
		return abort_ch(c, ch, dir, stat_out);
	}
	wr(c, DMA_CTRL(ch), dir);
	wr(c, DMA_STAT_CLR, BIT(ch));
	*stat_out = rd(c, DMA_STAT);
	return 0;
}

static int chain_cut(struct cx *c, bool host, u32 *hv, unsigned int ndcb)
{
	u32 off = TXDCB_OFF + 64 * (ndcb - 1) + 4;	/* w1 of the last data DCB */
	void __iomem *va;

	if (host) {
		hv[off / 4] &= ~W1_CHAIN;
		wmb();
		return 0;
	}
	va = us48_pci_win_get(c->p, SRAM + off);
	if (IS_ERR(va))
		return PTR_ERR(va);
	writel(readl(va) & ~W1_CHAIN, va);
	readl(va);
	us48_pci_win_put(c->p);
	return 0;
}

static int run_tx(struct cx *c, unsigned int len, u32 port, unsigned int npkt, unsigned int ms, u32 flags, u32 ctrlx)
{
	bool stat = flags & 1, single = flags & 2, burst = flags & 1024, noring = (flags & 4) || burst, host = flags & 8, rx = flags & 16;
	u64 mindt = 0;
	u32 txq = port >> 8, lport = port & 0xff, base = SRAM, rm_old[4] = { }, rcos[2] = { };
	u32 *sram, *dcb, *buf, ctrl0, st, st_rx, tx0, tx1, rx0, rx1, stat_end, d0w15, ctrl_run;
	unsigned int n = max_t(unsigned int, len - 4, ETH_ZLEN), i, ndcb, rxn = 0, rxbuf = 0;
	bool remap_done = false, cos_done = false;
	unsigned int xtx = (flags >> 8) & 3;
	dma_addr_t hb = 0;
	u32 *hv = NULL;
	u64 t0, t1;
	int ret = 0;

	ndcb = single ? npkt : 2 * npkt;
	if (npkt < 1 || ndcb + 1 > MAX_TXDCB || n + 16 + 4 > RXBUF_OFF - TXBUF_OFF || txq > 47 || (rx && host) || xtx > 2)
		return -EINVAL;
	if (rx) {
		rxbuf = ALIGN(len + 4, 16);	/* frame + FCS, +4 for a tag */
		rxn = min_t(unsigned int, MAX_RXDCB, (HW_A2_SRAM_SIZE - RXBUF_OFF) / rxbuf);
	}
	ctrl0 = rd(c, DMA_CTRL(TX_CH));
	st = rd(c, DMA_STAT);
	if ((ctrl0 & CTRL_EN) || (st & STAT_ACTIVE(TX_CH)) || (rx && ((rd(c, DMA_CTRL(RX_CH)) & CTRL_EN) || (st & STAT_ACTIVE(RX_CH))))) {
		dev_err(c->dev, "CMC1 not idle: DMA_CTRL %08x/%08x DMA_STAT %08x\n", ctrl0, rd(c, DMA_CTRL(RX_CH)), st);
		return -EBUSY;
	}
	sram = kzalloc(HW_A2_SRAM_SIZE, GFP_KERNEL);
	buf = kzalloc(HW_A2_SRAM_SIZE, GFP_KERNEL);	/* saved SRAM in sram, image to write in buf */
	if (!sram || !buf) {
		ret = -ENOMEM;
		goto out;
	}
	if (host) {
		hv = dma_alloc_coherent(us48_pci_dev(c->p), HW_A2_SRAM_SIZE, &hb, GFP_KERNEL);
		if (!hv || hb + HW_A2_SRAM_SIZE > US48_PCI_DMA_LIMIT) {
			ret = -ENOMEM;
			goto out;
		}
		base = hb;
	} else {
		ret = sram_xfer(c, sram, false);
		if (ret)
			goto out;
	}
	memcpy(buf, sram, HW_A2_SRAM_SIZE);
	memset((u8 *)buf + TXDCB_OFF, 0, TXBUF_OFF - TXDCB_OFF);	/* zeroed DCBs: stale DONE/status words halt the engine */
	dcb = buf + TXDCB_OFF / 4;
	{
		u8 *f = (u8 *)buf + TXBUF_OFF;
		u8 fr[ETH_HLEN] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x0f, 0x02, 0xca, 0xfe, 0x00, 0x00, 0x01, 0x88, 0xb5 };
		u32 w1 = stat ? W1_STAT : 0;

		memset(f, 0, n + 16 + 4);
		if (single) {
			memcpy(f, fr, ETH_HLEN);
		} else {
			memcpy(f, fr, 12);
			memcpy(f + 16, fr + 12, 2);
		}
		for (i = 0; i < npkt; i++) {
			u32 *d = dcb + 16 * (single ? i : 2 * i);
			u32 chain = (i == npkt - 1 && noring) ? 0 : W1_CHAIN;

			if (single) {
				put_dcb(d, base + TXBUF_OFF, (n + 4) | chain | w1 | W1_HG, lport, txq);
			} else {
				put_dcb(d, base + TXBUF_OFF, 12 | W1_CHAIN | W1_SG | w1 | W1_HG, lport, txq);
				put_dcb(d + 16, base + TXBUF_OFF + 16, (n + 4 - 12) | chain | w1 | W1_HG, lport, txq);
			}
		}
		if (!noring)
			put_dcb(dcb + 16 * ndcb, base + TXDCB_OFF, W1_CHAIN | W1_RELOAD, 0, 0);
	}
	if (rx) {
		u32 *rd_ = buf + RXDCB_OFF / 4;

		memset((u8 *)buf + RXBUF_OFF, 0xa5, rxn * rxbuf);	/* untouched buffer = still 0xa5 */
		for (i = 0; i < rxn; i++)
			put_dcb(rd_ + 16 * i, SRAM + RXBUF_OFF + i * rxbuf, rxbuf | W1_CHAIN, 0, 0);
		put_dcb(rd_ + 16 * rxn, SRAM + RXDCB_OFF, W1_CHAIN | W1_RELOAD, 0, 0);
	}
	if (host) {
		memcpy(hv, buf, HW_A2_SRAM_SIZE);
		for (i = 0; i < 4; i++) {
			rm_old[i] = rd(c, REMAP(i));
			wr(c, REMAP(i), remap_a[i]);
		}
		remap_done = true;
	} else {
		ret = sram_xfer(c, buf, true);
		if (ret)
			goto restore;
	}
	if (rx) {
		/* CMC1 ch1 admits only CPU COS txq; CMC0 is not touched (a frame goes to CMC1 while its RX runs) */
		rcos[0] = rd(c, COS_RX_0(CMC1, RX_CH));
		rcos[1] = rd(c, COS_RX_1(CMC1, RX_CH));
		cos_done = true;
		wr(c, COS_RX_0(CMC1, RX_CH), txq < 32 ? BIT(txq) : 0);
		wr(c, COS_RX_1(CMC1, RX_CH), txq < 32 ? 0 : BIT(txq - 32));
		wr(c, DMA_STAT_CLR, BIT(RX_CH));
		wr(c, DMA_CTRL(RX_CH), (flags & 32) ? 0 : CTRL_RLD_STS_UPD_DIS);
		wr(c, DMA_DESC(RX_CH), SRAM + RXDCB_OFF);
		wmb();
		wr(c, DMA_CTRL(RX_CH), rd(c, DMA_CTRL(RX_CH)) | CTRL_EN);
	}

	wr(c, DMA_STAT_CLR, BIT(TX_CH));
	for (i = 0; i < xtx; i++)
		wr(c, DMA_STAT_CLR, BIT(2 + i));
	ctrl_run = CTRL_DIR_TX | ctrlx;
	wr(c, DMA_CTRL(TX_CH), ctrl_run);
	wr(c, DMA_DESC(TX_CH), base + TXDCB_OFF);
	for (i = 0; i < xtx; i++) {
		wr(c, DMA_CTRL(2 + i), ctrl_run);
		wr(c, DMA_DESC(2 + i), base + TXDCB_OFF);
	}
	tx0 = rd(c, PKT_CNT(TX_CH) + 4) + (xtx > 0 ? rd(c, PKT_CNT(2) + 4) : 0) + (xtx > 1 ? rd(c, PKT_CNT(3) + 4) : 0);
	rx0 = rd(c, PKT_CNT(RX_CH));
	wmb();
	if (burst) {
		/* ms = bursts of npkt frames (single pass); time = EN write -> RX count + npkt, IRQs off; 2 ms = 10x a 33 x 1518 B burst (~200 us) */
		u32 rep, rxtot = 0, txtot = 0;
		u64 sum = 0;

		mindt = U64_MAX;
		for (rep = 0; rep < ms && !ret; rep++) {
			u32 ts, rs, got;
			unsigned long fl;
			u64 ta, dt;

			wr(c, DMA_STAT_CLR, BIT(TX_CH));
			wr(c, DMA_CTRL(TX_CH), ctrl_run);
			wr(c, DMA_DESC(TX_CH), base + TXDCB_OFF);
			ts = rd(c, PKT_CNT(TX_CH) + 4);
			rs = rd(c, PKT_CNT(RX_CH));
			local_irq_save(fl);
			ta = ktime_get_ns();
			wr(c, DMA_CTRL(TX_CH), ctrl_run | CTRL_EN);
			while (rd(c, PKT_CNT(RX_CH)) - rs < npkt && ktime_get_ns() - ta < 2000000ULL)
				;
			dt = ktime_get_ns() - ta;
			local_irq_restore(fl);
			got = rd(c, PKT_CNT(RX_CH)) - rs;
			ret = stop_tx(c, TX_CH, CTRL_DIR_TX, &st);
			txtot += rd(c, PKT_CNT(TX_CH) + 4) - ts;
			rxtot += got;
			sum += dt;
			mindt = min(mindt, dt);
		}
		tx0 = rx0 = 0;
		tx1 = txtot;
		rx1 = rxtot;
		t0 = 0;
		t1 = sum;
		stat_end = rd(c, DMA_STAT);
		goto stopped;
	}
	t0 = ktime_get_ns();
	wr(c, DMA_CTRL(TX_CH), ctrl_run | CTRL_EN);
	for (i = 0; i < xtx; i++)
		wr(c, DMA_CTRL(2 + i), ctrl_run | CTRL_EN);
	msleep(ms);
	tx1 = rd(c, PKT_CNT(TX_CH) + 4) + (xtx > 0 ? rd(c, PKT_CNT(2) + 4) : 0) + (xtx > 1 ? rd(c, PKT_CNT(3) + 4) : 0);
	rx1 = rd(c, PKT_CNT(RX_CH));
	t1 = ktime_get_ns();
	stat_end = rd(c, DMA_STAT);
	ret = chain_cut(c, host, hv, ndcb);
	if (!ret)
		ret = stop_tx(c, TX_CH, CTRL_DIR_TX, &st);
	for (i = 0; i < xtx && !ret; i++) {
		u32 s3;

		ret = stop_tx(c, 2 + i, CTRL_DIR_TX, &s3);
	}
stopped:
	if (rx) {
		u32 r, txf;
		int r2;

		/* let RX take the frames still in flight: RX count catches the final TX count (~us), else log */
		txf = rd(c, PKT_CNT(TX_CH) + 4) + (xtx > 0 ? rd(c, PKT_CNT(2) + 4) : 0) + (xtx > 1 ? rd(c, PKT_CNT(3) + 4) : 0);
		if (readl_poll_timeout_atomic(c->cmic + PKT_CNT(RX_CH), r, r == rx0 + (txf - tx0), 5, 200))
			dev_warn(c->dev, "RX count %u did not reach TX count %u in 200 us\n", r - rx0, txf - tx0);
		r2 = abort_ch(c, RX_CH, 0, &st_rx);
		ret = ret ?: r2;
	}
	if (ret)
		goto restore;
	{
		u32 dcb_rb[16], rxd[16] = { }, rxb[8] = { };
		void __iomem *va = host ? NULL : us48_pci_win_get(c->p, SRAM);

		d0w15 = host ? hv[TXDCB_OFF / 4 + 15] : 0;
		if (!host && !IS_ERR(va)) {
			memcpy_fromio(dcb_rb, va, sizeof(dcb_rb));
			d0w15 = dcb_rb[15];
			us48_pci_win_put(c->p);
		}
		if (rx) {
			va = us48_pci_win_get(c->p, SRAM + RXDCB_OFF);
			if (!IS_ERR(va)) {
				memcpy_fromio(rxd, va, sizeof(rxd));
				us48_pci_win_put(c->p);
			}
			va = us48_pci_win_get(c->p, SRAM + RXBUF_OFF);
			if (!IS_ERR(va)) {
				memcpy_fromio(rxb, va, sizeof(rxb));
				us48_pci_win_put(c->p);
			}
		}
		{
			u64 dt = t1 - t0, dp = (u32)(tx1 - tx0), dr = (u32)(rx1 - rx0);
			int k = snprintf(c->res, sizeof(c->res),
				"ok len=%u port=%u txq=%u npkt=%u flags=%x ctrlx=%x tx_pkts=%llu rx_pkts=%llu dt_us=%llu tx_pps=%llu rx_pps=%llu running_stat=%08x end_stat=%08x rx_stat=%08x dcb0_w15=%08x",
				len, lport, txq, npkt, flags, ctrlx, dp, dr, div_u64(dt, 1000), div64_u64(dp * 1000000000ULL, dt ?: 1),
				div64_u64(dr * 1000000000ULL, dt ?: 1), stat_end, st, st_rx, d0w15);
			k += snprintf(c->res + k, sizeof(c->res) - k, " min_dt_us=%llu", div_u64(mindt, 1000));

			if (rx)
				snprintf(c->res + k, sizeof(c->res) - k, " rxn=%u rxbuf=%u rxdcb0_w1=%08x w15=%08x w2_5=%08x,%08x,%08x,%08x rxbuf0=%08x,%08x,%08x,%08x",
					 rxn, rxbuf, rxd[1], rxd[15], rxd[2], rxd[3], rxd[4], rxd[5], rxb[0], rxb[1], rxb[2], rxb[3]);
		}
	}
restore:
	if (ret) {
		u32 s2;

		snprintf(c->res, sizeof(c->res), "fail %d", ret);
		abort_ch(c, TX_CH, CTRL_DIR_TX, &s2);
		for (i = 0; i < xtx; i++)
			abort_ch(c, 2 + i, CTRL_DIR_TX, &s2);
		if (rx)
			abort_ch(c, RX_CH, 0, &s2);
	}
	if (cos_done) {	/* exact old values back, also on error paths */
		wr(c, COS_RX_0(CMC1, RX_CH), rcos[0]);
		wr(c, COS_RX_1(CMC1, RX_CH), rcos[1]);
	}
	if (remap_done)
		for (i = 0; i < 4; i++)
			wr(c, REMAP(i), rm_old[i]);
	if (!host && sram_xfer(c, sram, true))
		dev_err(c->dev, "SRAM restore failed\n");
out:
	if (hv)
		dma_free_coherent(us48_pci_dev(c->p), HW_A2_SRAM_SIZE, hv, hb);
	kfree(sram);
	kfree(buf);
	return ret;
}

static ssize_t cmd_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t n)
{
	struct cx *c = dev_get_drvdata(dev);
	unsigned int len, port, npkt, ms, flags, ctrlx;
	int ret;

	if (sscanf(buf, "tx %i %i %i %i %i %i", &len, &port, &npkt, &ms, &flags, &ctrlx) != 6 || !ms || ms > 3000)
		return -EINVAL;
	mutex_lock(&c->lock);
	ret = run_tx(c, len, port, npkt, ms, flags, ctrlx);
	mutex_unlock(&c->lock);
	return ret ?: n;
}
static DEVICE_ATTR_WO(cmd);

static ssize_t result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct cx *c = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", c->res);
}
static DEVICE_ATTR_RO(result);

static struct attribute *cx_attrs[] = { &dev_attr_cmd.attr, &dev_attr_result.attr, NULL };
ATTRIBUTE_GROUPS(cx);

static int cx_probe(struct auxiliary_device *adev, const struct auxiliary_device_id *id)
{
	struct cx *c = devm_kzalloc(&adev->dev, sizeof(*c), GFP_KERNEL);

	if (!c)
		return -ENOMEM;
	c->dev = &adev->dev;
	c->p = us48_pci_from_adev(adev);
	c->cmic = us48_pci_cmic_base(c->p);
	mutex_init(&c->lock);
	strscpy(c->res, "none", sizeof(c->res));
	auxiliary_set_drvdata(adev, c);
	return device_add_groups(c->dev, cx_groups);
}

static void cx_remove(struct auxiliary_device *adev)
{
	struct cx *c = auxiliary_get_drvdata(adev);
	u32 st;

	device_remove_groups(c->dev, cx_groups);
	if (rd(c, DMA_CTRL(TX_CH)) & CTRL_EN)
		abort_ch(c, TX_CH, CTRL_DIR_TX, &st);
	if (rd(c, DMA_CTRL(RX_CH)) & CTRL_EN)
		abort_ch(c, RX_CH, 0, &st);
}

static const struct auxiliary_device_id cx_ids[] = {
	{ .name = US48_PCI_AUX_ID(US48_PCI_AUX_BUSTEST) },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, cx_ids);

static struct auxiliary_driver cx_driver = {
	.name		= "cmc1tx",
	.id_table	= cx_ids,
	.probe		= cx_probe,
	.remove		= cx_remove,
};
module_auxiliary_driver(cx_driver);

MODULE_DESCRIPTION("UniFi US-48-500W unit 1 CMC1 packet DMA from/to SRAM test (#214)");
MODULE_LICENSE("GPL");
