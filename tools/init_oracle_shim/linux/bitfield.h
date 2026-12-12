#ifndef ORACLE_LINUX_BITFIELD_H
#define ORACLE_LINUX_BITFIELD_H
#include <linux/bits.h>
/* mask type decides the width, as in the kernel macros */
#define FIELD_PREP(mask, v) ((((__typeof__(mask))(v)) << __builtin_ctzll(mask)) & (mask))
#define FIELD_GET(mask, v) ((((__typeof__(mask))(v)) & (mask)) >> __builtin_ctzll(mask))
#endif
