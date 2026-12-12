#ifndef ORACLE_LINUX_BITS_H
#define ORACLE_LINUX_BITS_H
#include <linux/types.h>
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((~0U << (l)) & (~0U >> (31 - (h))))
#define GENMASK_ULL(h, l) ((~0ULL << (l)) & (~0ULL >> (63 - (h))))
#endif
