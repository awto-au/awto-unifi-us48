// SPDX-License-Identifier: GPL-2.0
/*
 * us48_cmc1tx: unit 1 CMC1 TX DMA against unit 1 SRAM (0x1b000000) driven from a1, no a2 code (#214 step 1).
 * Binds the unused aux device us48_pci.bustest (do not load with us48_bustest). Touches CMC1 only, never CMC0.
 * sysfs on the aux device: cmd "tx LEN PORT NPKT MS FLAGS CTRLX" (numbers, C-style base), result (last line); the
 * normal image has no debugfs.
 * FLAGS: bit0 STAT on DCBs, bit1 one DCB per packet, bit2 no ring (single pass), bit3 DCBs + frame in a1 host RAM
 * over PCIe (CMC1 remap set to case A for the run, driver-internals 14) for comparison; CTRLX = extra DMA_CTRL bits.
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

#define CMC1		0x32000U
#define DMA_CTRL(ch)	(CMC1 + 0x140 + 4 * (ch))
#define DMA_STAT	(CMC1 + 0x150)
#define DMA_DESC(ch)	(CMC1 + 0x158 + 4 * (ch))
#define DMA_STAT_CLR	(CMC1 + 0x1a4)
#define PKT_TX(ch)	(CMC1 + 0x480 + 8 * (ch) + 4)
#define CURR_DESC(ch)	(CMC1 + 0x1a8 + 4 * (ch))
#define CH		0
#define REMAP(i)	(CMC1 + ((i) < 3 ? 0x474 + 4 * (i) : 0x4ac))
static const u32 remap_a[4] = { 0x144d2450, 0x19617595, 0x1e75c6da, 0x1f };	/* case A, driver-internals 14.1 */
#define CTRL_DIR_TX	BIT(0)
#define CTRL_EN		BIT(1)
#define CTRL_ABORT	BIT(2)
#define STAT_ACTIVE	BIT(8 + CH)
#define STAT_ERRS	GENMASK(31, 12)	/* addr-decode + ECC errors, driver-internals 5 */
#define W1_CHAIN	BIT(16)
#define W1_SG		BIT(17)
#define W1_RELOAD	BIT(18)
#define W1_HG		BIT(19)
#define W1_STAT		BIT(20)
#define SRAM		HW_A2_SRAM_BASE
#define BUF_OFF		0x3800U		/* frame buffer; DCBs below it */
#define MAX_PAIRS	100
/* abort: one in-flight DCB + frame from SRAM, ~20 us est; 200 us = 10x, expiry is logged and fatal for the run */
#define ABORT_POLL_US	200

struct cx {
	struct device *dev;
	struct us48_pci *p;
	void __iomem *cmic;
	struct mutex lock;
	char res[320];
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

static void put_dcb(u32 *d, u32 addr, u32 w1, u32 port)
{
	d[0] = addr;
	d[1] = w1;
	if (w1 & W1_HG) {	/* module header as bcm_cmic_hr2.c TX */
		d[2] = 0x81000000;
		d[3] = port;
		d[4] = 0x00040000;
	}
}

static int abort_ch(struct cx *c, u32 *stat_out)
{
	u32 st, ctrl = rd(c, DMA_CTRL(CH));
	int ret = 0;

	wr(c, DMA_CTRL(CH), ctrl | CTRL_EN | CTRL_ABORT);
	if (readl_poll_timeout_atomic(c->cmic + DMA_STAT, st, !(st & STAT_ACTIVE), 5, ABORT_POLL_US)) {
		dev_err(c->dev, "abort ch%d timed out after %d us: DMA_STAT %08x DMA_CTRL %08x\n", CH, ABORT_POLL_US,
			st, rd(c, DMA_CTRL(CH)));
		ret = -ETIMEDOUT;
	}
	wr(c, DMA_CTRL(CH), CTRL_DIR_TX);
	wr(c, DMA_STAT_CLR, BIT(CH));
	*stat_out = rd(c, DMA_STAT);
	return ret;
}

static int run_tx(struct cx *c, unsigned int len, u32 port, unsigned int npkt, unsigned int ms, u32 flags, u32 ctrlx)
{
	bool stat = flags & 1, single = flags & 2, noring = flags & 4, host = flags & 8;
	u32 base = SRAM, rm_old[4] = { };
	dma_addr_t hb = 0;
	u32 *hv = NULL;
	u32 *sram, *dcb, *buf, ctrl0, st, p0, p1, stat_end, curr, d0w15, ctrl_run;
	unsigned int n = max_t(unsigned int, len - 4, ETH_ZLEN), i, ndcb;	/* len incl FCS; XLMAC replaces the last 4 B */
	u64 t0, t1;
	int ret = 0;

	if (npkt < 1 || npkt > MAX_PAIRS || n + 16 + 4 > HW_A2_SRAM_SIZE - BUF_OFF)
		return -EINVAL;
	ctrl0 = rd(c, DMA_CTRL(CH));
	st = rd(c, DMA_STAT);
	if ((ctrl0 & CTRL_EN) || (st & STAT_ACTIVE)) {
		dev_err(c->dev, "ch%d not idle: DMA_CTRL %08x DMA_STAT %08x\n", CH, ctrl0, st);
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
	dcb = buf;
	ndcb = single ? npkt : 2 * npkt;
	{
		u8 *f = (u8 *)buf + BUF_OFF;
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
			bool last = i == npkt - 1;
			u32 chain = (last && noring) ? 0 : W1_CHAIN;

			if (single) {
				put_dcb(d, base + BUF_OFF, (n + 4) | chain | w1 | W1_HG, port);
			} else {
				put_dcb(d, base + BUF_OFF, 12 | W1_CHAIN | W1_SG | w1 | W1_HG, port);
				put_dcb(d + 16, base + BUF_OFF + 16, (n + 4 - 12) | chain | w1 | W1_HG, port);
			}
		}
		if (!noring)
			put_dcb(dcb + 16 * ndcb, base, W1_CHAIN | W1_RELOAD, 0);
	}
	if (host) {
		memcpy(hv, buf, HW_A2_SRAM_SIZE);
		for (i = 0; i < 4; i++) {
			rm_old[i] = rd(c, REMAP(i));
			wr(c, REMAP(i), remap_a[i]);
		}
	} else {
		ret = sram_xfer(c, buf, true);
		if (ret)
			goto restore;
	}

	wr(c, DMA_STAT_CLR, BIT(CH));
	ctrl_run = CTRL_DIR_TX | ctrlx;
	wr(c, DMA_CTRL(CH), ctrl_run);
	wr(c, DMA_DESC(CH), base);
	p0 = rd(c, PKT_TX(CH));
	wmb();
	t0 = ktime_get_ns();
	wr(c, DMA_CTRL(CH), ctrl_run | CTRL_EN);
	msleep(ms);
	p1 = rd(c, PKT_TX(CH));
	t1 = ktime_get_ns();
	curr = rd(c, CURR_DESC(CH));
	stat_end = rd(c, DMA_STAT);
	ret = abort_ch(c, &st);
	if (ret)
		goto restore;
	{
		u32 dcb_rb[16];
		void __iomem *va = host ? NULL : us48_pci_win_get(c->p, SRAM);

		d0w15 = host ? hv[15] : 0;
		if (!host && !IS_ERR(va)) {
			memcpy_fromio(dcb_rb, va, sizeof(dcb_rb));
			d0w15 = dcb_rb[15];
			us48_pci_win_put(c->p);
		}
	}
	{
		u64 dt = t1 - t0, dp = (u32)(p1 - p0);

		snprintf(c->res, sizeof(c->res),
			 "ok len=%u port=%u npkt=%u flags=%x ctrlx=%x pkts=%llu dt_us=%llu pps=%llu running_stat=%08x curr_desc=%08x end_stat=%08x dcb0_w15=%08x",
			 len, port, npkt, flags, ctrlx, dp, div_u64(dt, 1000), div64_u64(dp * 1000000000ULL, dt ?: 1),
			 stat_end, curr, st, d0w15);
	}
restore:
	if (host) {
		for (i = 0; i < 4; i++)
			if (rd(c, REMAP(i)) != rm_old[i] && rm_old[i])
				wr(c, REMAP(i), rm_old[i]);
	}
	if (ret) {
		u32 s2;

		snprintf(c->res, sizeof(c->res), "fail %d", ret);
		abort_ch(c, &s2);
	}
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
	if (rd(c, DMA_CTRL(CH)) & CTRL_EN)
		abort_ch(c, &st);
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

MODULE_DESCRIPTION("UniFi US-48-500W unit 1 CMC1 TX DMA from SRAM test (#214)");
MODULE_LICENSE("GPL");
