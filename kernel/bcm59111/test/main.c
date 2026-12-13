/* Scenarios against the real bcm59111.c (included, so its statics are visible) and the register model in stub.c.
 * Usage: harness <scenario>|list. Exit 0 = PASS. Scenarios named neg_* are negative controls: they must FAIL. */
#include "model.h"
#include "../bcm59111.c"

static const char *cur;
static int fails;
static struct i2c_client cl[NCHIPS];
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", cur); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static void setup(bool fw_running)
{
	model_reset_all(fw_running);
	bcm_init();
	enable_stagger_ms = 0;		/* scenarios that test the stagger set it back */
	fw_check_ms = 0;
	power_poll_ms = 1000;
}

static bool int_prop[NCHIPS];	/* DT int-gpios on this chip's node */
static const unsigned int *dt_prio;	/* brcm,port-priority for the next probe */

static struct bcm59111 *probe_rc(int i, int *rc)
{
	make_client(&cl[i], i);
	if (int_prop[i])
		cl[i].dev.props[cl[i].dev.nprops++] = (struct prop){ "int-gpios", "x", 0, true };
	if (dt_prio) {
		struct prop *pr = &cl[i].dev.props[cl[i].dev.nprops++];

		*pr = (struct prop){ "brcm,port-priority", NULL, 0, true };
		memcpy(pr->arr, dt_prio, sizeof(pr->arr));
	}
	*rc = bcm_probe(&cl[i]);
	return cl[i].dev.drvdata;
}

static struct bcm59111 *probe(int i)
{
	int rc;
	struct bcm59111 *b = probe_rc(i, &rc);

	CHECK(!rc, "probe chip %d rc %d", i, rc);
	return b;
}

static void unbind(int i)
{
	struct device *d = &cl[i].dev;

	while (d->nact) {
		d->nact--;
		d->act_fn[d->nact](d->act_data[d->nact]);
	}
}

static int en(struct bcm59111 *b, int id)
{
	int r;

	mutex_lock(&b->pcdev.lock);
	r = bcm_pse_ops.pi_enable(&b->pcdev, id);
	mutex_unlock(&b->pcdev.lock);
	return r;
}

static int dis(struct bcm59111 *b, int id)
{
	int r;

	mutex_lock(&b->pcdev.lock);
	r = bcm_pse_ops.pi_disable(&b->pcdev, id);
	mutex_unlock(&b->pcdev.lock);
	return r;
}

static struct sensor_device_attribute *const A_EN[4] = { &sensor_dev_attr_port1_enable, &sensor_dev_attr_port2_enable, &sensor_dev_attr_port3_enable, &sensor_dev_attr_port4_enable };
static struct sensor_device_attribute *const A_ST[4] = { &sensor_dev_attr_port1_status, &sensor_dev_attr_port2_status, &sensor_dev_attr_port3_status, &sensor_dev_attr_port4_status };
static struct sensor_device_attribute *const A_MO[4] = { &sensor_dev_attr_port1_mode, &sensor_dev_attr_port2_mode, &sensor_dev_attr_port3_mode, &sensor_dev_attr_port4_mode };
static struct sensor_device_attribute *const A_CN[4] = { &sensor_dev_attr_port1_counters, &sensor_dev_attr_port2_counters, &sensor_dev_attr_port3_counters, &sensor_dev_attr_port4_counters };

static char sbuf[4096];
static const char *status(int chip, int id)
{
	status_show(&cl[chip].dev, &A_ST[id]->dev_attr, sbuf);
	return sbuf;
}
static const char *counters(int chip, int id)
{
	counters_show(&cl[chip].dev, &A_CN[id]->dev_attr, sbuf);
	return sbuf;
}
static int sysfs_enable(int chip, int id, const char *v) { ssize_t r = enable_store(&cl[chip].dev, &A_EN[id]->dev_attr, v, strlen(v)); return r < 0 ? (int)r : 0; }
static int sysfs_mode(int chip, int id, const char *v) { ssize_t r = mode_store(&cl[chip].dev, &A_MO[id]->dev_attr, v, strlen(v)); return r < 0 ? (int)r : 0; }
static int op12(int chip) { return mchip[chip].reg[0x12]; }
static int near(int a, int b, int tol) { return abs(a - b) <= tol; }

static void all_probe(void) { for (int i = 0; i < NCHIPS; i++) probe(i); }

/* ---- probe safety ---- */

static void probe_stock(void)
{
	struct bcm59111 *b;

	setup(true);
	mchip[5].reg[0x12] = 0xff;	/* stock left ports on */
	b = probe(5);
	CHECK(b->fw_ok, "PSE not registered");
	CHECK(nwlog == 1 && wlog[0].reg == 0x12 && wlog[0].val == 0, "writes at probe: %d (first reg 0x%02x)", nwlog, nwlog ? wlog[0].reg : -1);
	CHECK(op12(5) == 0, "reg 0x12 = 0x%02x", op12(5));
	CHECK(b->pcdev.nr_lines == 4 && b->pcdev.pi[0].rdev, "lines/pi");
	CHECK(log_has("firmware rev 0x15") || log_has("firmware rev 0x"), "rev line missing");
}

static void probe_wrong_id(void)
{
	struct bcm59111 *b;

	setup(true);
	mchip[0].reg[0x43] = 0x80;
	b = probe(0);
	CHECK(!b->fw_ok && nwlog == 0, "no PSE and no write expected (writes %d)", nwlog);
	CHECK(log_has("not a BCM59111"), "log");
}

static void probe_id_other_revision(void)
{
	setup(true);
	mchip[0].reg[0x43] = 0xc3;	/* silicon revision in the low bits: accepted as stock does */
	CHECK(probe(0)->fw_ok, "0xc3 refused");
}

static void probe_no_answer(void)
{
	struct bcm59111 *b;

	setup(true);
	mchip[0].answers = false;
	b = probe(0);
	CHECK(!b->fw_ok && nwlog == 0, "writes %d", nwlog);
	CHECK(log_has("no answer"), "log");
}

static void probe_no_fw_load_off(void)
{
	struct bcm59111 *b;

	setup(false);
	b = probe(0);
	CHECK(!b->fw_ok && nwlog == 0, "writes %d", nwlog);
	CHECK(log_has("fw_load=0"), "log");
	CHECK(b->label, "hwmon half still registered");
}

static void probe_readback_fail(void)
{
	struct bcm59111 *b;

	setup(true);
	mchip[0].stick12 = true;
	b = probe(0);
	CHECK(!b->fw_ok, "PSE registered although 0x12 did not read back 0");
	CHECK(log_has("ports not shut down"), "log");
}

static void probe_cold_config_unconfigured(void)
{
	setup(true);
	mchip[0].reg[0x01] = 0;
	probe(0);
	CHECK(log_has("applying the cold config"), "log");
	CHECK(mchip[0].reg[0x01] == 0x66 && mchip[0].reg[0x13] == 0x0f && mchip[0].reg[0x14] == 0xff && mchip[0].reg[0x44] == 0x0f, "cold config regs");
	CHECK(mchip[0].reg[0x47] == 0xe2 && mchip[0].reg[0x48] == 0xc0 && mchip[0].reg[0x46 + 15] == 0x01 && mchip[0].reg[0x47 + 15] == 0xe2, "per channel ICUT/ILIM/HP mode");
	CHECK(wlog[nwlog - 1].reg == 0x01 && wlog[nwlog - 1].val == 0x66, "marker is not the last write");
	CHECK(wlog[0].reg == 0x12 && op12(0) == 0, "ports off first");
}

/* ---- firmware load ---- */

static void fw_load_single(void)
{
	setup(false);
	fw_load = true;
	fw_bcast = false;
	probe(3);
	CHECK(mchip[3].fw_running && !memcmp(mchip[3].fwimg, harness_fw_image(), FW_IMG), "image not delivered");
	CHECK(cl[3].dev.drvdata && ((struct bcm59111 *)cl[3].dev.drvdata)->fw_ok, "PSE not registered after load");
	CHECK(op12(3) == 0, "ports off after load");
	CHECK(mchip[3].reg[0x01] == 0x66, "cold config marker");
	CHECK(bcast_loads == 0 && resets == 0, "no broadcast / reset expected");
}

static void fw_load_bad_size(void)
{
	struct bcm59111 *b;

	setup(false);
	fw_load = true;
	fw_bcast = false;
	fw_size_override = 100;
	b = probe(3);
	CHECK(!b->fw_ok && !mchip[3].fw_running, "short image accepted");
	CHECK(log_has("expected 16384"), "log");
}

static void fw_load_broadcast(void)
{
	setup(false);
	fw_load = true;
	fw_bcast = true;
	all_probe();
	CHECK(resets == 1 && bcast_loads == 1, "resets %d broadcasts %d", resets, bcast_loads);
	for (int i = 0; i < NCHIPS; i++) {
		struct bcm59111 *b = cl[i].dev.drvdata;

		CHECK(mchip[i].fw_running && b->fw_ok, "chip %d not running/registered", i);
		CHECK(mchip[i].reg[0x01] == 0x66 && op12(i) == 0, "chip %d config/ports", i);
	}
}

/* ---- enable_ports, stagger ---- */

static void enable_ports_mask(void)
{
	setup(true);
	/* front 5..8 = chip 2 (PoE-02) ports 0-3, front 48 = PoE-12 port 3 */
	enable_ports = (0xfULL << 4) | (1ULL << 47);
	all_probe();
	CHECK(op12(1) == 0xff, "PoE-02 reg 0x12 = 0x%02x", op12(1));
	CHECK(op12(11) == 0xc0, "PoE-12 reg 0x12 = 0x%02x", op12(11));
	for (int i = 0; i < NCHIPS; i++)
		CHECK(i == 1 || i == 11 || op12(i) == 0, "chip %d enabled by mistake", i);
	CHECK(mchip[11].reg[0x14] == 0x88 && mchip[1].reg[0x14] == 0xff, "detect+class enable bits 0x%02x 0x%02x", mchip[11].reg[0x14], mchip[1].reg[0x14]);
	CHECK(harness_total_used() == 5 * 30000, "regulator total %d", harness_total_used());
	CHECK(budget_used == 0, "module budget off by default");
}

static void enable_stagger(void)
{
	struct bcm59111 *b;
	static const struct { int chip, id; } want[3] = { { 0, 0 }, { 0, 1 }, { 1, 0 } };

	setup(true);
	enable_stagger_ms = 200;
	enable_ports = 0x13;	/* front 1, 2 and 5 */
	all_probe();
	CHECK(op12(0) == 0 && op12(1) == 0, "nothing enabled before the worker runs");
	CHECK(stag_work.work.pending && stag_work.delay == 200, "worker delay %lu", stag_work.delay);
	for (int n = 0; n < 3; n++) {
		run_work(&stag_work.work);
		b = cl[want[n].chip].dev.drvdata;
		CHECK((op12(want[n].chip) >> (2 * want[n].id)) & 3, "step %d: port not enabled", n);
		CHECK(!(n < 2 && !stag_work.work.pending), "step %d: worker stopped early", n);
	}
	CHECK(!stag_work.work.pending, "worker still pending after the last port");
	CHECK(op12(0) == 0x0f && op12(1) == 0x03, "final 0x%02x 0x%02x", op12(0), op12(1));
}

static void stagger_over_budget(void)
{
	setup(true);
	enable_stagger_ms = 200;
	enable_ports = 0xf;
	all_probe();
	total_mw = power_limit_mw;
	run_work(&stag_work.work);
	CHECK(op12(0) == 0, "port enabled over the measured budget");
	CHECK(log_has("boot enable: measured"), "log");
	CHECK(((struct bcm59111 *)cl[0].dev.drvdata)->blocked[0] && ((struct bcm59111 *)cl[0].dev.drvdata)->blocked[3], "ports not blocked");
	CHECK(!stag_work.work.pending, "worker keeps running");
}

/* ---- budget ---- */

static void budget_module_cap(void)
{
	struct bcm59111 *b;
	int w;

	setup(true);
	budget_mw = 60000;
	b = probe(0);
	CHECK(!en(b, 0) && !en(b, 1), "first two (2 x 30 W) must fit 60 W");
	w = nwlog;
	CHECK(en(b, 2) == -ERANGE, "third must be -ERANGE");
	CHECK(nwlog == w, "refused enable wrote %d registers", nwlog - w);
	CHECK(!dis(b, 0) && !en(b, 2), "disable must release 30 W");
	CHECK(budget_used == 60000, "budget_used %u", budget_used);
}

static void budget_dt_chain(void)
{
	struct bcm59111 *b;

	setup(true);
	card_limit_mw = 40000;
	b = probe(0);
	CHECK(!en(b, 0), "first port fits the card");
	CHECK(en(b, 1) == -ERANGE, "second exceeds the card (30+30 > 40 W)");
	CHECK(budget_used == 0 && harness_total_used() == 30000, "rollback: module %u total %d", budget_used, harness_total_used());
	CHECK(op12(0) == 0x3, "refused port stays off (0x%02x)", op12(0));
}

static void enable_fail_rollback(void)
{
	struct bcm59111 *b;

	setup(true);
	budget_mw = 100000;
	b = probe(0);
	mchip[0].fail_write_reg = 0x12;
	CHECK(en(b, 0) == -EIO, "write error not propagated");
	CHECK(budget_used == 0 && harness_total_used() == 0 && !b->want[0] && !b->reserved[0], "reservation leaked");
}

static void unbind_ports_off(void)
{
	struct bcm59111 *b;

	setup(true);
	budget_mw = 100000;
	b = probe(0);
	en(b, 0);
	en(b, 3);
	unbind(0);
	CHECK(op12(0) == 0, "ports left on at unbind");
	CHECK(budget_used == 0 && harness_total_used() == 0, "reservations leaked at unbind");
	CHECK(log_has("all 4 ports shut down"), "log");
}

/* ---- status, class, power ---- */

static void status_class_power(void)
{
	struct bcm59111 *b;
	struct pse_admin_state as = {};
	struct pse_pw_status ps = {};
	int vm = 8963, cm, exp;
	static const int nib[] = { 1, 2, 3, 4, 6 }, cls[] = { 1, 2, 3, 4, 0 };

	setup(true);
	b = probe(0);
	for (int k = 0; k < 5; k++) {
		chip_set_pd(0, 0, nib[k], 20000);
		CHECK(!en(b, 0), "enable");
		CHECK(bcm_pi_get_pw_class(&b->pcdev, 0) == cls[k], "class nibble %d -> %d", nib[k], bcm_pi_get_pw_class(&b->pcdev, 0));
		dis(b, 0);
	}
	chip_set_pd(0, 0, 4, 20000);
	en(b, 0);
	bcm_pi_get_admin_state(&b->pcdev, 0, &as);
	bcm_pi_get_pw_status(&b->pcdev, 0, &ps);
	CHECK(as.c33_admin_state == ETHTOOL_C33_PSE_ADMIN_STATE_ENABLED, "admin");
	CHECK(ps.c33_pw_status == ETHTOOL_C33_PSE_PW_D_STATUS_DELIVERING, "delivering");
	CHECK(bcm_pi_get_voltage(&b->pcdev, 0) == vm * 5835, "voltage %d", bcm_pi_get_voltage(&b->pcdev, 0));
	cm = mchip[0].reg[0x30] | mchip[0].reg[0x31] << 8;
	exp = (int)(vm * 0.005835 * cm * 0.00012207 * 1000.0);
	CHECK(near(bcm_pi_get_actual_pw(&b->pcdev, 0), exp, 2) && near(exp, 20000, 100), "power %d (want ~%d)", bcm_pi_get_actual_pw(&b->pcdev, 0), exp);
	CHECK(strstr(status(0, 0), "delivering class 4"), "status line: %s", sbuf);
	dis(b, 0);
	bcm_pi_get_pw_status(&b->pcdev, 0, &ps);
	CHECK(ps.c33_pw_status == ETHTOOL_C33_PSE_PW_D_STATUS_DISABLED, "disabled");
	CHECK(bcm_pi_get_actual_pw(&b->pcdev, 0) == 0, "no power when off");
}

static void detect_states(void)
{
	struct bcm59111 *b;
	struct pse_pw_status ps = {};

	setup(true);
	b = probe(0);
	en(b, 0);
	bcm_pi_get_pw_status(&b->pcdev, 0, &ps);
	CHECK(ps.c33_pw_status == ETHTOOL_C33_PSE_PW_D_STATUS_SEARCHING, "open port: searching");
	mchip[0].pd[0] = (struct pd){ .present = true, .shorted = true };
	bcm_pi_get_pw_status(&b->pcdev, 0, &ps);
	CHECK(ps.c33_pw_status == ETHTOOL_C33_PSE_PW_D_STATUS_FAULT, "detect nibble 1: fault");
	netdev_exists = true;
	stub_netdev.carrier = true;
	bcm_pi_get_pw_status(&b->pcdev, 0, &ps);
	CHECK(ps.c33_pw_status == ETHTOOL_C33_PSE_PW_D_STATUS_SEARCHING, "short with an Ethernet link: searching");
	stub_netdev.carrier = false;
	netdev_exists = false;
	for (int d = 2; d <= 5; d += (d == 3) ? 2 : 1) {
		mchip[0].pd[0] = (struct pd){ .present = true, .detect = d };
		bcm_pi_get_pw_status(&b->pcdev, 0, &ps);
		CHECK(ps.c33_pw_status == ETHTOOL_C33_PSE_PW_D_STATUS_SEARCHING, "detect nibble %d: searching", d);
		CHECK(bcm_pi_get_pw_class(&b->pcdev, 0) == 0, "no class without good detection");
	}
}

/* ---- hwmon, temperature ---- */

static void hwmon_values(void)
{
	long v;
	struct bcm59111 *b4, *b12;

	setup(true);
	b4 = probe(3);
	b12 = probe(11);
	chip_set_temp_raw(3, 150);
	chip_set_temp_raw(11, 150);
	CHECK(!bcm_read(&cl[3].dev, hwmon_temp, hwmon_temp_input, 0, &v) && v == 67000, "temp %ld", v);
	CHECK(!bcm_read(&cl[3].dev, hwmon_temp, hwmon_temp_max, 0, &v) && v == 80000, "PoE-04 max %ld", v);
	CHECK(!bcm_read(&cl[11].dev, hwmon_temp, hwmon_temp_max, 0, &v) && v == 65000, "PoE-12 max %ld", v);
	CHECK(!bcm_read(&cl[3].dev, hwmon_temp, hwmon_temp_max_alarm, 0, &v) && v == 0, "PoE-04 alarm");
	CHECK(!bcm_read(&cl[11].dev, hwmon_temp, hwmon_temp_max_alarm, 0, &v) && v == 1, "PoE-12 alarm (67 >= 65)");
	chip_set_temp_raw(3, 0x53);
	CHECK(bcm_read(&cl[3].dev, hwmon_temp, hwmon_temp_input, 0, &v) == -ENODATA, "raw <= 0x53 invalid");
	chip_set_temp_raw(3, 0x54);
	CHECK(!bcm_read(&cl[3].dev, hwmon_temp, hwmon_temp_input, 0, &v) && v == (367 - 2 * 0x54) * 1000L, "raw 0x54 -> %ld", v);
	CHECK(bcm_is_visible(b4, hwmon_temp, hwmon_temp_input, 0) == 0444 && bcm_is_visible(b4, hwmon_temp, hwmon_temp_max, 0) == 0444, "visibility");
	(void)b12;
}

static void over_temperature(void)
{
	struct bcm59111 *b;

	setup(true);
	temp_shed_c = 60;
	enable_ports = 0xf;
	b = probe(0);
	chip_set_pd(0, 0, 2, 5000);
	chip_set_pd(0, 1, 2, 5000);
	run_work(&watch_work.work);	/* 67 degC >= 60 */
	CHECK(op12(0) == 0, "ports not shut at temp_shed_c (0x%02x)", op12(0));
	CHECK(b->blocked[0] && b->blocked[3] && log_has("temp_shed_c"), "blocked/log");
	CHECK(strstr(status(0, 0), "blocked_over_budget"), "status: %s", sbuf);
	chip_set_temp_raw(0, 0x70);	/* 367 - 224 = 143?? no: raw 0xc0 = 31 degC */
	chip_set_temp_raw(0, 0xc0);
	run_work(&watch_work.work);
	CHECK(op12(0) == 0, "stays shut after cooling: no automatic retry");
	CHECK(!sysfs_enable(0, 0, "1") && op12(0) & 3 && !b->blocked[0], "enable by hand clears the block");
}

static void temp_limit_log(void)
{
	setup(true);
	probe(11);
	run_work(&watch_work.work);
	CHECK(log_has("reached the stock limit of 65 C"), "log: %s", logbuf);
	log_clear();
	chip_set_temp_raw(11, 0xc0);
	run_work(&watch_work.work);
	CHECK(log_has("back under"), "log back under");
}

/* ---- measured-power watcher ---- */

static void over_budget_watcher(void)
{
	struct bcm59111 *b0, *b1;

	setup(true);
	power_limit_mw = 50000;
	b0 = probe(0);
	b1 = probe(1);
	chip_set_pd(0, 0, 4, 20000);
	chip_set_pd(0, 1, 4, 20000);
	chip_set_pd(1, 0, 4, 20000);
	en(b0, 0);
	en(b0, 1);
	en(b1, 0);
	run_work(&watch_work.work);
	CHECK(near(total_mw, 40000, 300) || total_mw == 0 || b1->blocked[0], "after first scan total %u", total_mw);
	CHECK(b1->blocked[0] && !b0->blocked[0] && !b0->blocked[1], "tie in one scan: highest front port (chip 2 port 1) is blocked");
	CHECK(op12(1) == 0 && op12(0) == 0x0f, "reg 0x12 chip 2: 0x%02x chip 1: 0x%02x", op12(1), op12(0));
	CHECK(log_has("over budget") && log_has("port 1 (PoE-02)"), "log: %s", logbuf);
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(!b0->blocked[0] && !b0->blocked[1], "under budget: nothing more blocked");
	/* a port powered later is the newest */
	chip_set_pd(0, 2, 4, 20000);
	en(b0, 2);
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(b0->blocked[2] && !b0->blocked[0] && !b0->blocked[1], "later port is the one blocked");
	CHECK(watch_work.work.pending && watch_work.delay == 1000, "rescheduled with power_poll_ms");
	/* explicit enable clears the block and the scan blocks it again while still over */
	CHECK(!sysfs_enable(0, 2, "1"), "enable");
	CHECK(!b0->blocked[2], "block cleared");
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(b0->blocked[2], "blocked again");
}

static void scan_counters(void)
{
	setup(true);
	probe(0);
	mchip[0].answers = true;
	run_work(&watch_work.work);
	run_work(&watch_work.work);
	CHECK(scan_count == 2 && scan_errs == 0, "scans %u errs %u", scan_count, scan_errs);
	mchip[0].answers = false;
	run_work(&watch_work.work);
	CHECK(scan_count == 3 && scan_errs == 1, "a NACKed chip block is counted: errs %u", scan_errs);
}

static void watcher_off(void)
{
	struct bcm59111 *b;

	setup(true);
	power_limit_mw = 0;
	b = probe(0);
	CHECK(!watch_work.work.pending, "no watcher when limit 0");
	(void)b;
}

static void overload_and_counters(void)
{
	struct bcm59111 *b;

	setup(true);
	b = probe(0);
	chip_set_pd(0, 0, 4, 15000);
	en(b, 0);
	run_work(&watch_work.work);
	CHECK(trig_events[0][0][1] == 1, "LED on event");
	chip_overload(0, 0);
	chip_overload(0, 0);
	mchip[0].reg[0x60 + 2] |= 0x03;	/* short counter low nibble */
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(trig_events[0][0][0] == 1, "LED off event after overload");
	CHECK(strstr(status(0, 0), "searching"), "overloaded port is not delivering: %s", sbuf);
	CHECK(strstr(counters(0, 0), "overload 2") && strstr(sbuf, "short 3"), "counters: %s", sbuf);
	CHECK(strstr(counters(0, 0), "overload 2") && strstr(sbuf, "short 3"), "folded sums must not double count: %s", sbuf);
	mchip[0].reg[0x60 + 2] |= 0x10;
	CHECK(strstr(counters(0, 0), "overload 3"), "next event adds one: %s", sbuf);
	CHECK(mchip[0].reg[0x0c] == 0x44, "status reg model");
}

static void no_clear_on_read_in_normal_paths(void)
{
	struct bcm59111 *b;
	static const int cor[] = { 0x00, 0x03, 0x05, 0x07, 0x09, 0x0b };
	long v;

	setup(true);
	poll_ms = 300;
	enable_ports = 0xf;
	all_probe();
	b = cl[0].dev.drvdata;
	chip_set_pd(0, 0, 4, 10000);
	for (int n = 0; n < 5; n++) {
		stub_now_ms += 1000;
		run_work(&watch_work.work);
		run_work(&b->poll.work);
		for (int c = 0; c < NCHIPS; c++)
			for (int id = 0; id < 4; id++) {
				status(c, id);
				counters(c, id);
			}
		bcm_read(&cl[0].dev, hwmon_temp, hwmon_temp_input, 0, &v);
		bcm_read(&cl[0].dev, hwmon_temp, hwmon_temp_max_alarm, 0, &v);
	}
	for (int c = 0; c < NCHIPS; c++)
		for (unsigned int k = 0; k < ARRAY_SIZE(cor); k++)
			CHECK(mchip[c].reads[cor[k]] == 0, "chip %d read clear-on-read reg 0x%02x %u times", c, cor[k], mchip[c].reads[cor[k]]);
	CHECK(mchip[0].reads[0x10] > 0, "scan did read 0x10");
}

static void poll_logs_power_good(void)
{
	struct bcm59111 *b;

	setup(true);
	poll_ms = 300;
	b = probe(0);
	CHECK(b->poll.work.pending && b->poll.delay == 300, "poll scheduled with poll_ms");
	chip_set_pd(0, 1, 4, 10000);
	en(b, 1);
	run_work(&b->poll.work);
	CHECK(log_has("power good 0x0 -> 0x2"), "log: %s", logbuf);
	log_clear();
	run_work(&b->poll.work);
	CHECK(!log_has("power good"), "no log without a change");
	CHECK(b->poll.work.pending, "rescheduled");
}

/* ---- host watchdog (awto firmware) ---- */

static void hwd_stock(void)
{
	struct bcm59111 *b;

	setup(true);
	b = probe(0);
	CHECK(!b->hwd && !b->hwd_work.work.pending && wlog_count(0, 0x20) == 0 && wlog_count(0, 0x21) == 0, "stock firmware: no watchdog traffic");
	CHECK(log_has("no host watchdog"), "log");
}

static void hwd_awto(void)
{
	struct bcm59111 *b;

	setup(true);
	mchip[0].hwd_feature = true;
	b = probe(0);
	CHECK(b->hwd && mchip[0].hwd_armed && mchip[0].hwd_ticks == 20, "armed %d ticks %d", mchip[0].hwd_armed, mchip[0].hwd_ticks);
	CHECK(b->hwd_work.work.pending && b->hwd_work.delay == 100, "poke every half period");
	en(b, 1);
	chip_set_pd(0, 1, 4, 5000);
	run_work(&b->hwd_work.work);
	CHECK(wlog_count(0, 0x20) == 2, "poke written");
	chip_hwd_expire(0);
	CHECK(op12(0) == 0, "model: firmware dropped PoE");
	run_work(&b->hwd_work.work);
	CHECK(log_has("host watchdog expired") && op12(0) == 0xc, "ports re-enabled after expiry (0x%02x)", op12(0));
	CHECK(!mchip[0].hwd_expired && mchip[0].hwd_armed, "restarted and re-armed");
	nwlog = 0;
	unbind(0);
	CHECK(nwlog >= 2 && wlog[0].reg == 0x20 && wlog[0].val == 0 && wlog[1].reg == 0x12 && wlog[1].val == 0, "unbind order: disarm then ports off");
}

/* ---- passive 24 V ---- */

static void passive_guards(void)
{
	struct bcm59111 *b;

	setup(true);
	b = probe(0);
	CHECK(sysfs_mode(0, 0, "passive24") == -EPERM, "not in passive_ports");
	passive_ports = 1;
	CHECK(sysfs_mode(0, 0, "passive24") == -ENODEV, "no netdev");
	netdev_exists = true;
	stub_netdev.carrier = 1;
	CHECK(sysfs_mode(0, 0, "passive24") == -EBUSY, "carrier up");
	stub_netdev.carrier = 0;
	en(b, 0);
	CHECK(sysfs_mode(0, 0, "passive24") == -EBUSY, "802.3 channel on");
	dis(b, 0);
	CHECK(nboardio == 0, "guards must not touch the MSPI field (%d calls)", nboardio);
	CHECK(!sysfs_mode(0, 0, "passive24"), "accepted");
	CHECK(nboardio == 2 && boardio_calls[0][0] == 0 && boardio_calls[0][1] == 0 && boardio_calls[1][1] == 1, "order: field 0 then 1");
	CHECK(en(b, 0) == -EBUSY, "enable refused while passive");
	CHECK(!sysfs_mode(0, 0, "802.3") && boardio_calls[nboardio - 1][1] == 2, "back to 802.3 = field 2");
	sysfs_mode(0, 0, "passive24");
	nboardio = 0;
	unbind(0);
	CHECK(nboardio >= 2 && boardio_calls[nboardio - 1][1] == 2, "unbind returns the port to field 2");
}

static void passive_delay(void)
{
	s64 t;

	setup(true);
	probe(0);
	passive_ports = 1;
	netdev_exists = true;
	t = stub_now_ms;
	sysfs_mode(0, 0, "passive24");
	CHECK(stub_now_ms - t == 150, "100 ms + 50 ms settle, got %lld", (long long)(stub_now_ms - t));
}


/* ---- class budget (#154) ---- */

/* n ports (front order from port 1) with a PD of the given class nibble, all enabled; DT regulator budget off */
static void class_setup(int nports, int nib, int mw)
{
	setup(true);
	card_limit_mw = total_limit_mw = 0;
	class_budget = true;
	for (int i = 0; i < NCHIPS; i++)
		probe(i);
	for (int p = 0; p < nports; p++) {
		chip_set_pd(p / 4, p % 4, nib, mw);
		CHECK(!en(cl[p / 4].dev.drvdata, p % 4), "enable %d", p);
	}
}

static int class_blocked(void)
{
	int n = 0;

	for (int c = 0; c < NCHIPS; c++)
		for (int id = 0; id < 4; id++)
			n += ((struct bcm59111 *)cl[c].dev.drvdata)->blk_class[id];
	return n;
}

static void class_off_default(void)
{
	setup(true);
	card_limit_mw = total_limit_mw = 0;
	for (int i = 0; i < NCHIPS; i++)
		probe(i);
	for (int p = 0; p < 20; p++) {
		chip_set_pd(p / 4, p % 4, 4, 1000);
		en(cl[p / 4].dev.drvdata, p % 4);
	}
	run_work(&watch_work.work);
	CHECK(class_total_mw == 0 && class_blocked() == 0, "class budget active although off");
	CHECK(op12(0) == 0xff && op12(4) == 0xff, "20 class-4 ports stay on with the budget off");
}

static void class_48_fit(void)
{
	class_setup(48, 2, 3000);	/* class 2 = 7 W, 48 x 7 = 336 W */
	run_work(&watch_work.work);
	CHECK(class_total_mw == 48 * 7000, "class total %u", class_total_mw);
	CHECK(class_blocked() == 0 && op12(11) == 0xff, "all 48 stay on");
	CHECK(total_mw < 150000, "measured total %u", total_mw);
}

static void class_48_class1(void)
{
	class_setup(48, 1, 2000);
	run_work(&watch_work.work);
	CHECK(class_total_mw == 48 * 4000 && class_blocked() == 0, "total %u blocked %d", class_total_mw, class_blocked());
}

static void class_15th_class4(void)
{
	struct bcm59111 *b;

	class_setup(15, 4, 5000);	/* 15 x 30 W = 450 W > 436 W */
	run_work(&watch_work.work);
	b = cl[3].dev.drvdata;	/* front 13..16 */
	CHECK(class_blocked() == 1, "exactly one port refused, got %d", class_blocked());
	CHECK(((struct bcm59111 *)cl[3].dev.drvdata)->blk_class[2] && !((struct bcm59111 *)cl[3].dev.drvdata)->blk_class[1],
	      "lowest priority = highest port number (front 15) is shed");
	CHECK(class_total_mw == 14 * 30000, "class total %u", class_total_mw);
	CHECK(strstr(status(3, 2), "blocked_class_budget"), "status: %s", sbuf);
	CHECK(log_has("class budget (total 450000 mW > 436000 mW): port 3 (PoE-04)"), "log: %s", logbuf);
	CHECK(((op12(3) >> 4) & 3) == 0 && (op12(3) & 0xf) == 0xf, "chip reg 0x12 = 0x%02x", op12(3));
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(class_blocked() == 1 && class_total_mw == 14 * 30000, "stable on the next scan");
	(void)b;
}

static void class_mixed_values(void)
{
	setup(true);
	card_limit_mw = total_limit_mw = 0;
	class_budget = true;
	probe(0);
	chip_set_pd(0, 0, 1, 1000);
	chip_set_pd(0, 1, 2, 1000);
	chip_set_pd(0, 2, 3, 1000);
	chip_set_pd(0, 3, 6, 1000);	/* class 0 */
	for (int i = 0; i < 4; i++)
		en(cl[0].dev.drvdata, i);
	run_work(&watch_work.work);
	CHECK(class_total_mw == 4000 + 7000 + 15400 + 15400, "class total %u", class_total_mw);
	chip_set_pd(0, 3, 5, 1000);	/* class nibble 5: not defined, reserve class 4 */
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(class_total_mw == 4000 + 7000 + 15400 + 30000, "unknown class reserves 30 W: %u", class_total_mw);
}

static void class_dt_priority(void)
{
	static const unsigned int prio[4] = { 9, 1, 2, 3 };
	struct bcm59111 *b;

	setup(true);
	card_limit_mw = total_limit_mw = 0;
	class_budget = true;
	class_limit_mw = 40000;	/* one class-4 port fits */
	dt_prio = prio;
	b = probe(0);
	for (int i = 0; i < 3; i++) {
		chip_set_pd(0, i, 4, 1000);
		en(b, i);
	}
	run_work(&watch_work.work);
	CHECK(b->blk_class[0] && b->blk_class[2] && !b->blk_class[1], "DT order: p0 (9) then p2 (3) shed, p1 (1) kept: %d %d %d", b->blk_class[0], b->blk_class[1], b->blk_class[2]);
}

static void class_card_cap(void)
{
	setup(true);
	card_limit_mw = total_limit_mw = 0;
	class_budget = true;
	class_limit_mw = 0;
	class_card_mw = 60000;
	for (int i = 0; i < NCHIPS; i++)
		probe(i);
	for (int p = 0; p < 3; p++) {
		chip_set_pd(0, p, 4, 1000);
		en(cl[0].dev.drvdata, p);
	}
	chip_set_pd(6, 0, 4, 1000);
	en(cl[6].dev.drvdata, 0);
	run_work(&watch_work.work);
	CHECK(class_blocked() == 1 && ((struct bcm59111 *)cl[0].dev.drvdata)->blk_class[2], "card 0 over 60 W sheds its lowest priority port");
	CHECK(!((struct bcm59111 *)cl[6].dev.drvdata)->blk_class[0], "card 1 untouched");
	CHECK(log_has("card 90000 mW > 60000 mW"), "log: %s", logbuf);
}

static void class_enable_clears_block(void)
{
	class_setup(15, 4, 5000);
	run_work(&watch_work.work);
	CHECK(class_blocked() == 1, "blocked");
	CHECK(!sysfs_enable(3, 2, "1") && class_blocked() == 0, "enable by hand clears the class block");
	stub_now_ms += 1000;
	run_work(&watch_work.work);
	CHECK(class_blocked() == 1, "shed again while the budget is still exceeded");
}

/* ---- event path (#148) ---- */

static void event_setup(void)
{
	setup(true);
	int_poll_ms = 100;
	int_prop[0] = int_prop[6] = true;	/* first chip of each card carries int-gpios */
	allow_cor = BIT(0x03) | BIT(0x07);
}

static unsigned int rds(int chip, int reg) { return mchip[chip].reads[reg]; }

static void event_off_default(void)
{
	setup(true);
	int_prop[0] = true;
	all_probe();
	CHECK(!cards[0].gpio && !cards[0].work.work.pending, "no event worker with int_poll_ms = 0");
	CHECK(gpio_reads == 0 && rds(0, 0x00) == 0 && rds(0, 0x03) == 0 && rds(0, 0x07) == 0, "no event register read");
}

static void event_power_good(void)
{
	struct bcm59111 *b;

	event_setup();
	all_probe();
	b = cl[2].dev.drvdata;
	CHECK(cards[0].gpio && cards[1].gpio && cards[0].work.work.pending && cards[0].work.delay == 100, "workers armed");
	run_work(&cards[0].work.work);
	CHECK(rds(2, 0x00) == 0 && rds(2, 0x03) == 0, "idle INT: only the pin is read (no event storm)");
	chip_event(2, 0x02, 0x03, 1);
	run_work(&cards[0].work.work);
	CHECK(b->ev_pg[1] == 1 && b->ev_pg[0] == 0, "power-good event counted for port 2: %u %u", b->ev_pg[1], b->ev_pg[0]);
	CHECK(rds(2, 0x03) == 1 && rds(1, 0x03) == 0 && rds(2, 0x07) == 0, "only the chip with the event reads 0x03, 0x07 not at all");
	CHECK(rds(0, 0x00) == 1 && rds(5, 0x00) == 1 && rds(6, 0x00) == 0, "all 6 chips of card 0 read 0x00 once, card 1 untouched");
	CHECK(!(mchip[2].reg[0x00] & 2), "INT released after the read");
	run_work(&cards[0].work.work);
	CHECK(rds(2, 0x00) == 1, "INT high again: no further register read");
	CHECK(watch_work.work.pending && watch_work.delay == 0, "watcher kicked at once");
	CHECK(strstr((events_show(&cl[2].dev, &sensor_dev_attr_events.dev_attr, sbuf), sbuf), "pwr_good 0 1 0 0"), "sysfs: %s", sbuf);
}

static void event_disconnect_and_card1(void)
{
	struct bcm59111 *b;

	event_setup();
	all_probe();
	b = cl[8].dev.drvdata;
	chip_event(8, 0x04, 0x07, 3);
	run_work(&cards[0].work.work);
	CHECK(b->ev_disc[3] == 0, "card 1 event is not handled by card 0's worker");
	run_work(&cards[1].work.work);
	CHECK(b->ev_disc[3] == 1 && rds(8, 0x07) == 1 && rds(8, 0x03) == 0, "disconnect counted, 0x03 untouched");
	CHECK(rds(6, 0x00) == 1 && rds(11, 0x00) == 1 && rds(0, 0x00) == 0, "only card 1 polled");
}

static void event_20_cycles(void)
{
	struct bcm59111 *b;

	event_setup();
	all_probe();
	b = cl[4].dev.drvdata;
	for (int n = 0; n < 20; n++) {
		chip_event(4, 0x02, 0x03, 2);
		run_work(&cards[0].work.work);
		chip_event(4, 0x04, 0x07, 2);
		run_work(&cards[0].work.work);
	}
	CHECK(b->ev_pg[2] == 20 && b->ev_disc[2] == 20, "no event missed: %u / %u", b->ev_pg[2], b->ev_disc[2]);
	CHECK(rds(4, 0x03) == 20 && rds(4, 0x07) == 20, "one read per event");
}

static void event_unhandled_bit(void)
{
	event_setup();
	all_probe();
	chip_event(1, 0x20, 0, 0);	/* TCUT: its event register 0x09 is never read, INT stays low */
	unsigned long total_ms = 0;

	for (int n = 0; n < 40; n++) {
		run_work(&cards[0].work.work);
		total_ms += cards[0].work.delay;
	}
	CHECK(rds(1, 0x09) == 0 && rds(1, 0x05) == 0 && rds(1, 0x0b) == 0, "event registers other than 0x03/0x07 stay unread");
	CHECK(cards[0].ms == 1000, "poll backs off to %u ms while INT is held by an unhandled source", cards[0].ms);
	CHECK(total_ms > 20000, "40 polls spread over %lu ms (flat 100 ms would be 4000)", total_ms);
	CHECK(log_has("bits 0x20 are not handled"), "reported once: %s", logbuf);
	log_clear();
	for (int n = 0; n < 3; n++)
		run_work(&cards[0].work.work);
	CHECK(!log_has("not handled"), "not reported again");
	chip_event(1, 0x02, 0x03, 0);
	run_work(&cards[0].work.work);
	CHECK(cards[0].ms == 100, "a handled event resets the poll period");
}

static void event_unbind(void)
{
	event_setup();
	all_probe();
	unbind(0);
	CHECK(!cards[0].gpio && !cards[0].work.work.pending, "owner unbind stops the card worker");
	CHECK(cards[1].gpio && cards[1].work.work.pending, "card 1 untouched");
	unbind(3);
	CHECK(!evt_chips[3] && evt_chips[4], "unbound chip leaves the event list");
}

/* ---- negative control ---- */

static void neg_cor_read(void)
{
	struct bcm59111 *b;

	setup(true);
	b = probe(0);
	rd(b, 0x05);	/* a clear-on-read event register: the harness must flag it */
}


/* ---- us48_cmic PoE policy (#155): the cmic hooks (us48_pse_get/put) mirrored on a model of the pse core's admin state ---- */

#include "../../us48-cmic/us48_cmic_poe.h"

static bool core_adm[NCHIPS][4];	/* pcdev->pi[id].admin_state_enabled */
static struct us48_poe port_mem[NCHIPS][4];

static void core_en(struct bcm59111 *b, int c, int id) { if (!en(b, id)) core_adm[c][id] = true; }
static void core_dis(struct bcm59111 *b, int c, int id) { if (!dis(b, id)) core_adm[c][id] = false; }	/* ethtool/sysfs disable */

/* ndo_stop -> us48_pse_put: __pse_control_release disables the PI when the core thinks it is enabled */
static void port_stop(struct bcm59111 *b, int c, int id, bool removing, bool use_hold)
{
	bool hold = us48_poe_hold_on_put(removing) && use_hold;

	if (!removing)
		us48_poe_stop(&port_mem[c][id], core_adm[c][id]);
	if (hold)
		bcm59111_pse_hold(true);
	if (core_adm[c][id])
		core_dis(b, c, id);
	if (hold)
		bcm59111_pse_hold(false);
}

/* ndo_open -> us48_pse_get: the core re-reads the PI from hardware, then the saved admin state is restored */
static void port_open(struct bcm59111 *b, int c, int id)
{
	struct pse_admin_state as = {};

	mutex_lock(&b->pcdev.lock);
	bcm_pse_ops.pi_get_admin_state(&b->pcdev, id, &as);
	mutex_unlock(&b->pcdev.lock);
	core_adm[c][id] = as.c33_admin_state == ETHTOOL_C33_PSE_ADMIN_STATE_ENABLED;
	if (us48_poe_restore(&port_mem[c][id]))
		core_en(b, c, id);
}

static bool pi_on(int c, int id) { return (mchip[c].reg[0x12] >> (id * 2)) & 3; }

static struct bcm59111 *poe_all_on(void)
{
	struct bcm59111 *b = NULL;

	setup(true);
	budget_mw = 2000000;
	card_limit_mw = total_limit_mw = 2000000;	/* 48 x 30 W worst case: admin state, not budget, is under test */
	memset(core_adm, 0, sizeof(core_adm));
	memset(port_mem, 0, sizeof(port_mem));
	for (int c = 0; c < NCHIPS; c++) {
		b = probe(c);
		for (int id = 0; id < 4; id++)
			core_en(b, c, id);
	}
	return b;
}

static struct bcm59111 *chipb(int c) { return cl[c].dev.drvdata; }

static void poe_down_up(void)
{
	poe_all_on();
	CHECK(op12(0) == 0xff, "op-mode 0x%02x before", op12(0));
	port_stop(chipb(0), 0, 2, false, true);
	CHECK(!pi_on(0, 2), "admin-down must cut the port");
	CHECK(pi_on(0, 0) && pi_on(0, 1) && pi_on(0, 3) && pi_on(1, 2), "other ports touched");
	port_open(chipb(0), 0, 2);
	CHECK(op12(0) == 0xff, "admin-up must restore, op-mode 0x%02x", op12(0));
}

static void poe_ethtool_disabled_stays(void)
{
	poe_all_on();
	core_dis(chipb(0), 0, 1);	/* ethtool --set-pse disable (or us48-poe off) */
	port_stop(chipb(0), 0, 1, false, true);
	port_open(chipb(0), 0, 1);
	CHECK(!pi_on(0, 1), "ethtool-disabled port came back on a down/up");
	CHECK(pi_on(0, 0), "neighbour changed");
	port_stop(chipb(0), 0, 1, false, true);
	port_open(chipb(0), 0, 1);
	CHECK(!pi_on(0, 1), "second down/up");
}

static void poe_state_per_port(void)
{
	poe_all_on();
	core_dis(chipb(3), 3, 2);
	for (int id = 0; id < 4; id++)
		port_stop(chipb(3), 3, id, false, true);
	CHECK(op12(3) == 0, "all four closed: op-mode 0x%02x", op12(3));
	for (int id = 0; id < 4; id++)
		port_open(chipb(3), 3, id);
	CHECK(pi_on(3, 0) && pi_on(3, 1) && !pi_on(3, 2) && pi_on(3, 3), "restore op-mode 0x%02x", op12(3));
	CHECK(op12(2) == 0xff, "other chip changed");
}

static void poe_remove_keeps_all(void)
{
	poe_all_on();
	nwlog = 0;
	for (int c = 0; c < NCHIPS; c++)
		for (int id = 0; id < 4; id++)
			port_stop(chipb(c), c, id, true, true);
	for (int c = 0; c < NCHIPS; c++)
		CHECK(op12(c) == 0xff, "chip %d op-mode 0x%02x after cmic removal", c, op12(c));
	CHECK(nwlog == 0, "removal wrote %d registers", nwlog);
}

static void poe_remove_mixed_state(void)
{
	poe_all_on();
	core_dis(chipb(5), 5, 0);
	for (int c = 0; c < NCHIPS; c++)
		for (int id = 0; id < 4; id++)
			port_stop(chipb(c), c, id, true, true);
	CHECK(op12(5) == 0xfc, "chip 5 op-mode 0x%02x", op12(5));
	CHECK(op12(0) == 0xff && op12(11) == 0xff, "others changed");
}

static void poe_hold_released(void)
{
	poe_all_on();
	port_stop(chipb(0), 0, 0, true, true);
	CHECK(pi_on(0, 0), "held");
	core_en(chipb(0), 0, 0);
	port_stop(chipb(0), 0, 0, false, true);
	CHECK(!pi_on(0, 0), "a later admin-down must still cut (hold leaked)");
}

static void neg_poe_remove_unheld(void)
{
	poe_all_on();
	port_stop(chipb(0), 0, 0, true, false);
	CHECK(pi_on(0, 0), "removal without the hold cut the port");
}

static void poe_boot_up_no_memory(void)
{
	poe_all_on();
	port_stop(chipb(1), 1, 1, false, true);
	port_open(chipb(2), 2, 1);	/* never closed before: nothing to restore */
	CHECK(pi_on(2, 1) && !pi_on(1, 1), "state");
}

static const struct { const char *name; void (*fn)(void); } SC[] = {
	{ "probe_stock", probe_stock }, { "probe_wrong_id", probe_wrong_id }, { "probe_id_other_revision", probe_id_other_revision },
	{ "probe_no_answer", probe_no_answer }, { "probe_no_fw_load_off", probe_no_fw_load_off }, { "probe_readback_fail", probe_readback_fail },
	{ "probe_cold_config_unconfigured", probe_cold_config_unconfigured },
	{ "fw_load_single", fw_load_single }, { "fw_load_bad_size", fw_load_bad_size }, { "fw_load_broadcast", fw_load_broadcast },
	{ "enable_ports_mask", enable_ports_mask }, { "enable_stagger", enable_stagger }, { "stagger_over_budget", stagger_over_budget },
	{ "budget_module_cap", budget_module_cap }, { "budget_dt_chain", budget_dt_chain }, { "enable_fail_rollback", enable_fail_rollback },
	{ "unbind_ports_off", unbind_ports_off }, { "status_class_power", status_class_power }, { "detect_states", detect_states },
	{ "hwmon_values", hwmon_values }, { "over_temperature", over_temperature }, { "temp_limit_log", temp_limit_log },
	{ "over_budget_watcher", over_budget_watcher }, { "watcher_off", watcher_off }, { "scan_counters", scan_counters }, { "overload_and_counters", overload_and_counters },
	{ "no_clear_on_read_in_normal_paths", no_clear_on_read_in_normal_paths }, { "poll_logs_power_good", poll_logs_power_good },
	{ "hwd_stock", hwd_stock }, { "hwd_awto", hwd_awto }, { "passive_guards", passive_guards }, { "passive_delay", passive_delay },
	{ "class_off_default", class_off_default }, { "class_48_fit", class_48_fit }, { "class_48_class1", class_48_class1 },
	{ "class_15th_class4", class_15th_class4 }, { "class_mixed_values", class_mixed_values }, { "class_dt_priority", class_dt_priority },
	{ "class_card_cap", class_card_cap }, { "class_enable_clears_block", class_enable_clears_block },
	{ "event_off_default", event_off_default }, { "event_power_good", event_power_good },
	{ "event_disconnect_and_card1", event_disconnect_and_card1 }, { "event_20_cycles", event_20_cycles },
	{ "event_unhandled_bit", event_unhandled_bit }, { "event_unbind", event_unbind },
	{ "poe_down_up", poe_down_up }, { "poe_ethtool_disabled_stays", poe_ethtool_disabled_stays },
	{ "poe_state_per_port", poe_state_per_port }, { "poe_remove_keeps_all", poe_remove_keeps_all },
	{ "poe_remove_mixed_state", poe_remove_mixed_state }, { "poe_hold_released", poe_hold_released },
	{ "poe_boot_up_no_memory", poe_boot_up_no_memory },
	{ "neg_poe_remove_unheld", neg_poe_remove_unheld },
	{ "neg_cor_read", neg_cor_read },
};

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	for (unsigned int i = 0; i < ARRAY_SIZE(SC); i++) {
		if (!strcmp(argv[1], "list"))
			puts(SC[i].name);
		else if (!strcmp(argv[1], SC[i].name)) {
			cur = SC[i].name;
			SC[i].fn();
			CHECK(cor_reads == 0, "clear-on-read register 0x%02x read by the driver (%d reads)", last_cor_reg, cor_reads);
			if (getenv("HARNESS_LOG"))
				fputs(logbuf, stdout);
			printf("%s %s\n", fails ? "FAIL" : "PASS", cur);
			return fails ? 1 : 0;
		}
	}
	return !strcmp(argv[1], "list") ? 0 : 2;
}
