// SPDX-License-Identifier: GPL-2.0
/*
 * us48_costbench: per-operation cost of the CMIC packet path building blocks on a1 (#203 budget).
 * `cat /sys/module/us48_costbench/parameters/run` runs every probe (~0.1 s, IRQs off per batch) and prints ns/op.
 * Read-only on hardware: CMIC DMA_STAT reads only (unit 0 AXI, unit 1 PCIe BAR2). Driven by scripts/cpu_path_budget.py.
 */
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <net/checksum.h>

#include "us48_hwdb.h"

#define U0_CMIC		HW_CMIC0_BASE	/* unit 0 CMIC, hwdb */
#define DMA_STAT	0x31150		/* read-only status, us48_cmic.h */
#define RING		256		/* like RX_RING */
#define BUF		2048		/* like BUF_SZ */
#define FRAME		1514

static DEFINE_MUTEX(lock);

struct ctx {
	char *out;
	int n;
};

static void emit(struct ctx *c, const char *what, u64 ns, unsigned int iters)
{
	c->n += sysfs_emit_at(c->out, c->n, "%-26s %8llu ns/op  (%u ops)\n", what, div_u64(ns, iters), iters);
}

/* Time `body` over `iters` with IRQs off; `i` is the loop index. */
#define TIME(c, what, iters, body) do {						\
	unsigned long fl; u64 t0; unsigned int i;				\
	local_irq_save(fl);							\
	t0 = ktime_get_ns();							\
	for (i = 0; i < (iters); i++) { body; }				\
	emit(c, what, ktime_get_ns() - t0, iters);				\
	local_irq_restore(fl);							\
} while (0)

static int run_get(char *out, const struct kernel_param *kp)
{
	struct ctx c = { .out = out };
	struct pci_dev *pdev = NULL;
	struct device *dd;
	void __iomem *u0, *u1 = NULL;
	__le32 *coh;
	dma_addr_t coh_dma, ring_dma;
	char *ring, *dst;
	volatile u32 sink = 0;
	__wsum cs = 0;

	mutex_lock(&lock);
	while ((pdev = pci_get_device(PCI_VENDOR_ID_BROADCOM, 0x8346, pdev)))
		if (PCI_FUNC(pdev->devfn) == 0)
			break;
	if (!pdev) {
		c.n += sysfs_emit_at(out, c.n, "no unit 1 PCI device\n");
		goto out_unlock;
	}
	dd = &pdev->dev;
	u0 = ioremap(U0_CMIC + DMA_STAT, 4);
	u1 = ioremap(pci_resource_start(pdev, 2) + DMA_STAT, 4);
	coh = dma_alloc_coherent(dd, RING * 64, &coh_dma, GFP_KERNEL);
	ring = (char *)__get_free_pages(GFP_KERNEL, get_order(RING * BUF));
	dst = kmalloc(BUF, GFP_KERNEL);
	if (!u0 || !u1 || !coh || !ring || !dst)
		goto out;
	ring_dma = dma_map_single(dd, ring, RING * BUF, DMA_FROM_DEVICE);
	if (dma_mapping_error(dd, ring_dma))
		goto out;

	TIME(&c, "ktime_get_ns", 1000, sink += (u32)ktime_get_ns());
	TIME(&c, "coherent rd (DCB word)", 1000, sink += READ_ONCE(coh[16 * (i % RING) + 15]));
	TIME(&c, "coherent wr 16 words+wmb", 256,
	     { int w; for (w = 0; w < 16; w++) WRITE_ONCE(coh[16 * i + w], w); wmb(); });
	TIME(&c, "u0 CMIC rd (AXI)", 1000, sink += readl(u0));
	TIME(&c, "u1 CMIC rd (PCIe BAR2)", 200, sink += readl(u1));
	/* RX buffer syncs as us48_poll does them (whole BUF_SZ), then sized to the frame */
	TIME(&c, "sync_for_cpu 2048 FROM", RING,
	     dma_sync_single_for_cpu(dd, ring_dma + i * BUF, BUF, DMA_FROM_DEVICE));
	TIME(&c, "sync_for_device 2048 FROM", RING,
	     dma_sync_single_for_device(dd, ring_dma + i * BUF, BUF, DMA_FROM_DEVICE));
	TIME(&c, "sync_for_cpu 1518 FROM", RING,
	     dma_sync_single_for_cpu(dd, ring_dma + i * BUF, FRAME + 4, DMA_FROM_DEVICE));
	TIME(&c, "sync_for_cpu 64 FROM", RING,
	     dma_sync_single_for_cpu(dd, ring_dma + i * BUF, 64, DMA_FROM_DEVICE));
	TIME(&c, "sync_for_device 1530 TO", RING,
	     dma_sync_single_for_device(dd, ring_dma + i * BUF, FRAME + 16, DMA_TO_DEVICE));
	/* data: copy out of an invalidated slot (cold, DRAM) vs hot */
	TIME(&c, "inv 2048 + memcpy 1514 cold", RING,
	     { dma_sync_single_for_cpu(dd, ring_dma + i * BUF, BUF, DMA_FROM_DEVICE);
	       memcpy(dst, ring + i * BUF, FRAME); });
	TIME(&c, "memcpy 1514 hot", 1000, memcpy(dst, ring, FRAME));
	TIME(&c, "memcpy 64 hot", 1000, memcpy(dst, ring, 64));
	TIME(&c, "csum_partial 1460 hot", 1000, cs = csum_partial(ring, 1460, cs));
	TIME(&c, "inv 2048 + csum 1460 cold", RING,
	     { dma_sync_single_for_cpu(dd, ring_dma + i * BUF, BUF, DMA_FROM_DEVICE);
	       cs = csum_partial(ring + i * BUF, 1460, cs); });
	TIME(&c, "netdev_alloc_skb 1600+free", 256,
	     { struct sk_buff *s = netdev_alloc_skb(NULL, 1600); if (s) kfree_skb(s); });
	TIME(&c, "alloc_skb 1600+free", 256,
	     { struct sk_buff *s = alloc_skb(1600, GFP_ATOMIC); if (s) kfree_skb(s); });
	dma_unmap_single(dd, ring_dma, RING * BUF, DMA_FROM_DEVICE);
	c.n += sysfs_emit_at(out, c.n, "sink %u csum %u\n", sink, (u32)cs);
out:
	kfree(dst);
	if (ring)
		free_pages((unsigned long)ring, get_order(RING * BUF));
	if (coh)
		dma_free_coherent(dd, RING * 64, coh, coh_dma);
	if (u1)
		iounmap(u1);
	if (u0)
		iounmap(u0);
	pci_dev_put(pdev);
out_unlock:
	mutex_unlock(&lock);
	return c.n;
}

static const struct kernel_param_ops run_ops = { .get = run_get };
module_param_cb(run, &run_ops, NULL, 0444);
MODULE_PARM_DESC(run, "read: run all probes, ns per op");

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("US-48 a1 packet-path per-operation cost probes (#203)");
