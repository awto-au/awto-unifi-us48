/* SPDX-License-Identifier: GPL-2.0 */
/* Per-port PoE admin memory across ndo_stop/ndo_open (#155); pure logic, host-tested by scripts/poe_harness.py. */
#ifndef US48_CMIC_POE_H
#define US48_CMIC_POE_H

struct us48_poe {
	bool valid;	/* a real admin-down recorded the PI state */
	bool on;	/* PI was admin-enabled at that stop */
};

/* ndo_stop of a live port: remember the PI admin state before the control release may disable it. */
static inline void us48_poe_stop(struct us48_poe *m, bool admin_on)
{
	m->valid = true;
	m->on = admin_on;
}

/* ndo_open: re-enable only what the stop disabled. */
static inline bool us48_poe_restore(const struct us48_poe *m)
{
	return m->valid && m->on;
}

/* Control release: module removal holds the PSE driver's disable so PoE stays as it is. */
static inline bool us48_poe_hold_on_put(bool removing)
{
	return removing;
}

#endif
