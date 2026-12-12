/* Host shim for the oracle build (scripts/init_oracle.py): just enough of linux/types.h. */
#ifndef ORACLE_LINUX_TYPES_H
#define ORACLE_LINUX_TYPES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef u32 __le32;
#define __iomem
#endif
