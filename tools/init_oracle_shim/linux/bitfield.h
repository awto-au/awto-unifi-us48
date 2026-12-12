#ifndef ORACLE_LINUX_BITFIELD_H
#define ORACLE_LINUX_BITFIELD_H
#include <linux/bits.h>
#define FIELD_PREP(mask, v) ((((u32)(v)) << __builtin_ctz(mask)) & (mask))
#define FIELD_GET(mask, v) ((((u32)(v)) & (mask)) >> __builtin_ctz(mask))
#endif
