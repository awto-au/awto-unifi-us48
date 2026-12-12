#ifndef ORACLE_LINUX_DELAY_H
#define ORACLE_LINUX_DELAY_H
/* Delays are recorded, not slept: the mock sums them (D lines in the record). */
void oracle_delay_us(unsigned long us);
#define udelay(x) oracle_delay_us(x)
#define mdelay(x) oracle_delay_us((unsigned long)(x) * 1000UL)
#endif
