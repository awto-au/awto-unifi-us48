#ifndef ORACLE_LINUX_KTIME_H
#define ORACLE_LINUX_KTIME_H
/* Elapsed time is only printed on a timeout; the mock has no clock. */
typedef long long ktime_t;
static inline ktime_t ktime_get(void) { return 0; }
static inline long long ktime_us_delta(ktime_t a, ktime_t b) { return a - b; }
#endif
