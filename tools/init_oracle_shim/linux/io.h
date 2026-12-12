#ifndef ORACLE_LINUX_IO_H
#define ORACLE_LINUX_IO_H
#include <linux/types.h>
/* CMIC MMIO goes to the mock: writes are recorded (C lines), reads return the last write or a preload. */
u32 oracle_readl(const void *addr);
void oracle_writel(u32 v, void *addr);
#define readl(a) oracle_readl(a)
#define writel(v, a) oracle_writel((v), (a))
#endif
