// SPDX-License-Identifier: GPL-2.0
/*
 * Recording mock of the bcm_cmic S-channel/MMIO API for scripts/init_oracle.py (host build, no board).
 * - bcm_cmic_schan_op records every write op in order: "W <op> <blk> <addr> <nwords> <words...>" (hex).
 * - Reads never block: preload > last written value > register reset default > 0; READY masks are OR-ed in so DONE polls end at once.
 * - MMIO: "C <off> <val>" per writel; delays: "D <us>". Preload file lines: "<blk> <addr> <w0> [w1..]", "ready <blk> <addr> <mask>"
 *   or "rst <blk> <addr> <w0> [w1]" (reset default, written by init_oracle.py from regdb rst_lo/rst_hi).
 * Usage: init_oracle_run <record-file> [mask-hex] [preload-file]; entry = ORACLE_ENTRY (default bcm_hr2_u0_cold_init).
 */
#include <linux/errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bcm_cmic.h"

#ifndef ORACLE_ENTRY
#define ORACLE_ENTRY bcm_hr2_u0_cold_init
#endif
int ORACLE_ENTRY(struct bcm_cmic_unit *u, unsigned int mask, int *ops, int *errs);

#define SLOTS (1 << 18)
#define MAXW 22
struct slot { u32 blk, addr; int used, n; u32 w[MAXW]; };
static struct slot *state;	/* last written / preloaded value per (blk, addr) */
static struct slot *preload;
static struct slot *rstdef;	/* regdb reset values of never-written registers */
static struct { u32 blk, addr, mask; } ready[64] = {
	{ 10, 0x02000300, 1u << 18 },	/* ING_HW_RESET_CONTROL_2 DONE */
	{ 11, 0x02000100, 1u << 18 },	/* EGR_HW_RESET_CONTROL_1 DONE */
	{ 10, 0x02000500, 1u << 29 },	/* PER_PORT_AGE_CONTROL COMPLETE */
};
static int nready = 3;
static FILE *rec;
static unsigned long long delay_us;
static u32 mmio[1 << 16];	/* CMIC window, word index = off / 4 */

static struct slot *find(struct slot *t, u32 blk, u32 addr, int make)
{
	u32 h = (blk * 0x9e3779b1u ^ addr * 0x85ebca6bu) & (SLOTS - 1);

	while (t[h].used) {
		if (t[h].blk == blk && t[h].addr == addr)
			return &t[h];
		h = (h + 1) & (SLOTS - 1);
	}
	if (!make)
		return NULL;
	t[h].used = 1;
	t[h].blk = blk;
	t[h].addr = addr;
	return &t[h];
}

void oracle_delay_us(unsigned long us)
{
	delay_us += us;
	if (rec)
		fprintf(rec, "D %lu\n", us);
}

u32 oracle_readl(const void *a)
{
	u32 off = (u32)(uintptr_t)a;

	return off / 4 < (1 << 16) ? mmio[off / 4] : 0;
}

void oracle_writel(u32 v, void *a)
{
	u32 off = (u32)(uintptr_t)a;

	if (off / 4 < (1 << 16))
		mmio[off / 4] = v;
	if (rec)
		fprintf(rec, "C %x %x\n", off, v);
}

int bcm_cmic_schan_op(struct bcm_cmic_unit *u, u32 op, u32 blk, u32 addr, u32 *data, int words, u32 *ack)
{
	struct slot *s;
	int i;

	(void)u;
	if (words < 1 || words > MAXW)
		return -EINVAL;
	if (ack)
		*ack = 0;
	if (op == BCM_SCHAN_WRITE_REG || op == BCM_SCHAN_WRITE_MEM || op == BCM_SCHAN_TABLE_INSERT || op == BCM_SCHAN_TABLE_DELETE) {
		fprintf(rec, "W %x %u %08x %d", op, blk, addr, words);
		for (i = 0; i < words; i++)
			fprintf(rec, " %08x", data[i]);
		fputc('\n', rec);
		if (op == BCM_SCHAN_WRITE_REG || op == BCM_SCHAN_WRITE_MEM) {
			s = find(state, blk, addr, 1);
			s->n = words;
			memcpy(s->w, data, words * 4);
		}
		return 0;
	}
	if (op == BCM_SCHAN_READ_REG || op == BCM_SCHAN_READ_MEM) {
		memset(data, 0, words * 4);
		s = find(preload, blk, addr, 0);
		if (!s)
			s = find(state, blk, addr, 0);
		if (!s)
			s = find(rstdef, blk, addr, 0);
		for (i = 0; s && i < words && i < s->n; i++)
			data[i] = s->w[i];
		for (i = 0; i < nready; i++)
			if (ready[i].blk == blk && ready[i].addr == addr)
				data[0] |= ready[i].mask;
		return 0;
	}
	return -ENOENT;		/* lookup / FIFO pop: nothing there */
}

int bcm_cmic_schan_raw(struct bcm_cmic_unit *u, u32 op, u32 blk, u32 addr, u32 *data, int words, u32 *ack)
{
	return bcm_cmic_schan_op(u, op, blk, addr, data, words, ack);
}

static void load_preload(const char *path)
{
	char ln[512];
	FILE *f = fopen(path, "r");

	if (!f) {
		perror(path);
		exit(2);
	}
	while (fgets(ln, sizeof(ln), f)) {
		unsigned int blk, addr, m, w[MAXW];
		int n;

		if (!strncmp(ln, "rst ", 4)) {	/* "rst <blk> <addr> <w0> [w1 .. w7]": state below written values (reset default, phase pre-state) */
			char *p = ln + 4, *e;
			struct slot *s;

			blk = strtoul(p, &e, 10);
			addr = strtoul(e, &e, 16);
			for (n = 0; n < 8 && *e && *e != '\n'; n++) {
				p = e;
				w[n] = strtoul(p, &e, 16);
				if (e == p)
					break;
			}
			if (!n)
				continue;
			s = find(rstdef, blk, addr, 1);
			s->n = n;
			memcpy(s->w, w, n * 4);
		} else if (sscanf(ln, "ready %u %x %x", &blk, &addr, &m) == 3 && nready < 64) {
			ready[nready].blk = blk;
			ready[nready].addr = addr;
			ready[nready++].mask = m;
		} else if ((n = sscanf(ln, "%u %x %x %x %x %x %x %x %x", &blk, &addr, &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6])) >= 3) {
			struct slot *s = find(preload, blk, addr, 1);

			s->n = n - 2;
			memcpy(s->w, w, s->n * 4);
		}
	}
	fclose(f);
}

int main(int argc, char **argv)
{
	struct bcm_cmic_unit u;
	unsigned int mask = 0x1015f;	/* BCM_HR2_INIT_ALL | BCM_HR2_INIT_FORCE */
	int ops = 0, errs = 0, r;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <record-file> [mask-hex] [preload-file]\n", argv[0]);
		return 2;
	}
	state = calloc(SLOTS, sizeof(*state));
	preload = calloc(SLOTS, sizeof(*preload));
	rstdef = calloc(SLOTS, sizeof(*rstdef));
	rec = fopen(argv[1], "w");
	if (!rec) {
		perror(argv[1]);
		return 2;
	}
	if (argc > 2)
		mask = strtoul(argv[2], NULL, 16);
	if (argc > 3)
		load_preload(argv[3]);
	memset(&u, 0, sizeof(u));
	u.base = NULL;
	r = ORACLE_ENTRY(&u, mask, &ops, &errs);
	fprintf(rec, "E %d %d %d %llu\n", r, ops, errs, delay_us);
	fclose(rec);
	fprintf(stderr, "oracle: entry rc=%d ops=%d errs=%d delay_us=%llu\n", r, ops, errs, delay_us);
	return 0;
}
