#ifndef ORACLE_LINUX_ERRNO_H
#define ORACLE_LINUX_ERRNO_H
/* Not <errno.h>: glibc includes <linux/errno.h> and would find this shim. */
#define ENOENT 2
#define EIO 5
#define EINVAL 22
#define EBUSY 16
#define ETIMEDOUT 110
#define EMSGSIZE 90
#endif
