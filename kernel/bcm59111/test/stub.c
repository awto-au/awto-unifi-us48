/* Kernel-API stubs + BCM59111 register model for kernel/bcm59111 (scripts/poe_harness.py). Clear-on-read set = hwdb tsv (generated). */
#include "model.h"
#include "chip_regs.h"

struct chip mchip[NCHIPS];
int cor_reads, last_cor_reg = -1, bcast_loads, resets;
struct wlog wlog[8192];
int nwlog;
char logbuf[65536];
int boardio_calls[64][2], nboardio, boardio_rc;
int fw_size_override = -1;
int card_limit_mw = 436000, total_limit_mw = 436000;
struct net_device stub_netdev;
bool netdev_exists;
struct led_trigger *trig_last[NCHIPS][4];
int trig_events[NCHIPS][4][2];
s64 stub_now_ms = 1000;
struct net init_net;
int system_wq_obj;
unsigned int allow_cor;
int gpio_reads;

static int mux_sel;
static struct device *devs[16];
static struct regulator total_reg, card_reg[2];
static bool reg_init;
static unsigned char fw_image[FW_IMG];

void mutex_lock(struct mutex *m)
{
	if (m->held) {
		fprintf(stderr, "HARNESS: mutex locked twice (deadlock in the driver)\n");
		abort();
	}
	m->held = 1;
}

void msleep(unsigned int ms) { stub_now_ms += ms; }

bool sysfs_streq(const char *a, const char *b)
{
	size_t la = strcspn(a, "\n"), lb = strcspn(b, "\n");

	return la == lb && !strncmp(a, b, la);
}

int sysfs_emit(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, 4096, fmt, ap);
	va_end(ap);
	return n;
}

void logf_(char lvl, const char *fmt, ...)
{
	char tmp[512];
	va_list ap;
	size_t n = strlen(logbuf);

	va_start(ap, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n + strlen(tmp) + 4 < sizeof(logbuf))
		snprintf(logbuf + n, sizeof(logbuf) - n, "%c: %s%s", lvl, tmp, tmp[0] && tmp[strlen(tmp) - 1] == '\n' ? "" : "\n");
}

void log_clear(void) { logbuf[0] = 0; }
bool log_has(const char *s) { return strstr(logbuf, s) != NULL; }

void *devm_kzalloc(struct device *d, size_t n, int gfp) { return calloc(1, n); }

int devm_add_action_or_reset(struct device *d, void (*fn)(void *), void *data)
{
	d->act_fn[d->nact] = fn;
	d->act_data[d->nact++] = data;
	return 0;
}

int device_property_read_string(struct device *d, const char *k, const char **out)
{
	for (int i = 0; i < d->nprops; i++)
		if (!strcmp(d->props[i].key, k) && d->props[i].str) {
			*out = d->props[i].str;
			return 0;
		}
	return -EINVAL;
}

int device_property_read_u32(struct device *d, const char *k, unsigned int *out)
{
	for (int i = 0; i < d->nprops; i++)
		if (!strcmp(d->props[i].key, k) && !d->props[i].str) {
			*out = d->props[i].u32v;
			return 0;
		}
	return -EINVAL;
}

int device_property_read_u32_array(struct device *d, const char *k, unsigned int *out, size_t n)
{
	for (int i = 0; i < d->nprops; i++)
		if (!strcmp(d->props[i].key, k) && !d->props[i].str) {
			memcpy(out, d->props[i].arr, n * sizeof(*out));
			return 0;
		}
	return -EINVAL;
}

bool device_property_present(struct device *d, const char *k)
{
	for (int i = 0; i < d->nprops; i++)
		if (!strcmp(d->props[i].key, k))
			return true;
	return false;
}

int driver_for_each_device(struct device_driver *drv, struct device *start, void *data, int (*fn)(struct device *, void *))
{
	return 0;
}

struct device *devm_hwmon_device_register_with_info(struct device *d, const char *name, void *drvdata,
						    const struct hwmon_chip_info *chip, const void *groups)
{
	return d;
}

static struct regulator pi_reg[NCHIPS][4];
static struct regulator_dev pi_rdev[NCHIPS][4];

int devm_pse_controller_register(struct device *d, struct pse_controller_dev *p)
{
	if (!reg_init) {
		total_reg.limit_mw = total_limit_mw;
		card_reg[0].limit_mw = card_reg[1].limit_mw = card_limit_mw;
		card_reg[0].parent = card_reg[1].parent = &total_reg;
		reg_init = true;
	}
	mutex_init(&p->lock);
	p->pi = calloc(p->nr_lines, sizeof(*p->pi));
	for (int i = 0; i < p->nr_lines; i++) {
		pi_reg[d->chip][i].parent = &card_reg[d->chip / 6];
		pi_rdev[d->chip][i].supply = &pi_reg[d->chip][i];
		p->pi[i].rdev = &pi_rdev[d->chip][i];
	}
	return 0;
}

int regulator_request_power_budget(struct regulator *r, unsigned int mw)
{
	for (struct regulator *x = r; x; x = x->parent)
		if (x->limit_mw && x->used_mw + (int)mw > x->limit_mw)
			return -ERANGE;
	for (struct regulator *x = r; x; x = x->parent)
		x->used_mw += mw;
	return 0;
}

void regulator_free_power_budget(struct regulator *r, unsigned int mw)
{
	for (struct regulator *x = r; x; x = x->parent)
		x->used_mw -= mw;
}

int request_firmware(const struct firmware **fw, const char *name, struct device *d)
{
	static struct firmware f;

	for (int i = 0; i < FW_IMG; i++)
		fw_image[i] = (i * 7 + 3) & 0xff;
	f.size = fw_size_override >= 0 ? (size_t)fw_size_override : FW_IMG;
	f.data = fw_image;
	*fw = &f;
	return 0;
}
void release_firmware(const struct firmware *fw) { }
const unsigned char *harness_fw_image(void) { return fw_image; }

struct gpio_desc *gpiod_get(struct device *d, const char *con, enum gpiod_flags f)
{
	static struct gpio_desc rst = { -1 }, intg[2] = { { 0 }, { 1 } };

	return !strcmp(con, "int") ? &intg[d->chip / 6] : &rst;
}

/* INT is low (logical 1) while any chip of the card has an unmasked status bit set */
int gpiod_get_value_cansleep(const struct gpio_desc *g)
{
	gpio_reads++;
	for (int i = 6 * g->card; i < 6 * g->card + 6; i++)
		if (mchip[i].reg[0x00] & mchip[i].reg[0x01])
			return 1;
	return 0;
}

int gpiod_direction_output(struct gpio_desc *g, int v)
{
	if (v) {
		resets++;
		for (int i = 0; i < NCHIPS; i++)
			model_chip_fw(&mchip[i], false);
	}
	return 0;
}
int gpiod_direction_input(struct gpio_desc *g) { return 0; }
void gpiod_put(struct gpio_desc *g) { }

struct net_device *dev_get_by_name(struct net *n, const char *name) { return netdev_exists ? &stub_netdev : NULL; }

void led_trigger_register_simple(const char *name, struct led_trigger **t)
{
	static struct led_trigger pool[NCHIPS * 4];
	static int n;
	struct led_trigger *x = &pool[n++ % (NCHIPS * 4)];

	x->name = name;
	*t = x;
}
void led_trigger_unregister_simple(struct led_trigger *t) { }
void led_trigger_event(struct led_trigger *t, int b)
{
	int n = 0, id, p;

	if (sscanf(t->name, "ge%d-poe-good", &n) == 1 && n >= 1) {
		id = (n - 1) / 4;
		p = (n - 1) % 4;
		trig_events[id][p][b ? 1 : 0]++;
	}
}

int us48_boardio_poe_field(unsigned int port, unsigned int field)
{
	if (nboardio < 64) {
		boardio_calls[nboardio][0] = port;
		boardio_calls[nboardio++][1] = field;
	}
	return boardio_rc;
}

/* ---- chip model ---- */

void model_chip_fw(struct chip *c, bool running)
{
	bool hwd = c->hwd_feature;
	struct pd keep[4];
	int fail = c->fail_write_reg;

	memcpy(keep, c->pd, sizeof(keep));
	memset(c->reg, 0, sizeof(c->reg));
	c->fw_running = running;
	c->hwd_armed = c->hwd_expired = false;
	c->fw_got = 0;
	memcpy(c->pd, keep, sizeof(keep));
	c->hwd_feature = hwd;
	c->fail_write_reg = fail;
	c->reg[0x43] = 0xc0;
	if (running) {
		c->reg[0x75] = 0xaa;
		c->reg[0x41] = 21;
		c->reg[0x2c] = 150;	/* 67 degC */
	}
}

void model_reset_all(bool fw_running_all)
{
	memset(mchip, 0, sizeof(mchip));
	for (int i = 0; i < NCHIPS; i++) {
		mchip[i].answers = true;
		mchip[i].fail_write_reg = -1;
		model_chip_fw(&mchip[i], fw_running_all);
		if (fw_running_all)
			mchip[i].reg[0x01] = 0x66;	/* configured marker */
	}
	cor_reads = 0;
	last_cor_reg = -1;
	nwlog = nboardio = 0;
	log_clear();
}

void chip_set_pd(int chip, int port, int class_nibble, int mw)
{
	mchip[chip].pd[port] = (struct pd){ .present = true, .class_nibble = class_nibble, .mw = mw };
}
void chip_set_temp_raw(int chip, int raw) { mchip[chip].reg[0x2c] = raw; }
void chip_overload(int chip, int port)
{
	struct chip *c = &mchip[chip];

	c->pd[port].faulted = true;
	c->reg[0x60 + 4 * port + 2] += 0x10;	/* overload counter: high nibble */
}
void chip_event(int chip, int reg00_bit, int evt_reg, int port)
{
	mchip[chip].reg[0x00] |= reg00_bit;
	if (evt_reg)
		mchip[chip].reg[evt_reg] |= 0x10 << port;
}

void chip_hwd_expire(int chip)
{
	struct chip *c = &mchip[chip];

	c->hwd_expired = true;
	c->hwd_armed = false;
	c->reg[0x12] = 0;	/* firmware drops all PoE */
}

/* Port state derived from the mode register: detect/class/power good/measurement, as the firmware would present them */
static void chip_update(struct chip *c)
{
	u8 pwr = 0;

	for (int p = 0; p < 4; p++) {
		int field = (c->reg[0x12] >> (2 * p)) & 3;
		struct pd *d = &c->pd[p];
		int st = 0, vm = 0, cm = 0;

		if (c->fw_running && field) {
			if (!d->present)
				st = 6;
			else if (d->detect)
				st = d->detect;
			else if (d->shorted)
				st = 1;
			else {
				st = 4 | (d->class_nibble << 4);
				if (!d->faulted) {
					pwr |= 0x10 << p;
					pwr |= 1 << p;
					vm = 8963;	/* 52.3 V */
					cm = (int)(d->mw / 1000.0 / 52.3 / 122.07e-6 + 0.5);
				}
			}
		}
		c->reg[0x0c + p] = st;
		c->reg[0x30 + 4 * p] = cm & 0xff;
		c->reg[0x31 + 4 * p] = cm >> 8;
		c->reg[0x32 + 4 * p] = vm & 0xff;
		c->reg[0x33 + 4 * p] = vm >> 8;
	}
	c->reg[0x10] = pwr;
}

int model_read(struct chip *c, int reg)
{
	int v;

	if (!c->answers)
		return -ENXIO;
	chip_update(c);
	c->reads[reg]++;
	v = c->reg[reg];
	if (reg == 0x21 && c->hwd_feature)
		v = 0x80 | (c->hwd_armed << 1) | c->hwd_expired;
	else if (reg == 0x21 || reg == 0x20)
		v = c->reg[reg];
	if (reg == 0x00)
		return v;	/* INT status follows the event registers, a read does not clear it */
	if (REG_COR[reg]) {
		if ((reg < 0x60 || reg > 0x6f) && !(allow_cor & BIT(reg))) {
			cor_reads++;
			last_cor_reg = reg;
		}
		c->reg[reg] = 0;
		if (reg == 0x03)
			c->reg[0x00] &= ~0x02;
		if (reg == 0x07)
			c->reg[0x00] &= ~0x04;
	}
	return v;
}

static int model_write(struct chip *c, int chip, int reg, int val)
{
	if (!c->answers)
		return -ENXIO;
	if (c->fail_write_reg == reg)
		return -EIO;
	c->writes[reg]++;
	if (nwlog < 8192)
		wlog[nwlog++] = (struct wlog){ chip, reg, val };
	if (reg == 0x70 && val == 0x40) {		/* force CRC: image complete -> running */
		if (c->fw_got == FW_IMG && !memcmp(c->fwimg, fw_image, FW_IMG)) {
			model_chip_fw(c, true);
			c->hwd_armed = false;
		}
		return 0;
	}
	if (reg == 0x12) {
		c->reg[reg] = c->stick12 ? 0xff : val;
		for (int p = 0; p < 4; p++)
			if (!((c->reg[0x12] >> (2 * p)) & 3))
				c->pd[p].faulted = false;
		return 0;
	}
	if (reg == 0x20 && c->hwd_feature) {
		c->hwd_ticks = val;
		c->hwd_armed = val != 0;
		return 0;
	}
	if (reg == 0x21 && c->hwd_feature) {
		if (val & 0x80)
			c->hwd_expired = false;
		return 0;
	}
	c->reg[reg] = val;
	return 0;
}

static struct chip *chip_of(const struct i2c_client *c) { return &mchip[c->chip]; }

int i2c_smbus_read_byte_data(const struct i2c_client *c, u8 reg) { return model_read(chip_of(c), reg); }
int i2c_smbus_write_byte_data(const struct i2c_client *c, u8 reg, u8 val) { return model_write(chip_of(c), c->chip, reg, val); }

static int raw_write(struct chip *c, int chip, const u8 *buf, int n)
{
	if (n > 2 && buf[0] == 0x70 && buf[1] == 0x80) {	/* firmware block: [0x70][0x80][off BE16][data] */
		unsigned int off = buf[2] << 8 | buf[3];

		if (!c->answers || off + n - 4 > FW_IMG)
			return -EIO;
		memcpy(c->fwimg + off, buf + 4, n - 4);
		c->fw_got = off + n - 4;
		return 0;
	}
	if (n == 2)
		return model_write(c, chip, buf[0], buf[1]);
	return -EIO;
}

int i2c_master_send(const struct i2c_client *c, const char *buf, int n)
{
	int r = raw_write(chip_of(c), c->chip, (const u8 *)buf, n);

	return r ? r : n;
}

int i2c_transfer(struct i2c_adapter *a, struct i2c_msg *m, int n)
{
	/* register pointer write + repeated-start read, pointer auto-increments (firmware behaviour) */
	struct chip *c = &mchip[a->chip];

	if (n != 2 || m[0].len != 1 || !(m[1].flags & I2C_M_RD))
		return -EIO;
	for (int i = 0; i < m[1].len; i++) {
		int v = model_read(c, m[0].buf[0] + i);

		if (v < 0)
			return v;
		m[1].buf[i] = v;
	}
	return 2;
}

int __i2c_transfer(struct i2c_adapter *a, struct i2c_msg *m, int n)
{
	if (m->addr == 0x70) {			/* mux select */
		mux_sel = m->buf[0];
		return 1;
	}
	if (m->addr == 0x30 && mux_sel == 0x30) {	/* broadcast to both cards */
		if (m->len > 2 && m->buf[0] == 0x70 && m->buf[1] == 0x80 && m->buf[2] == 0 && m->buf[3] == 0)
			bcast_loads++;
		for (int i = 0; i < NCHIPS; i++)
			if (mchip[i].answers && !mchip[i].fw_running && raw_write(&mchip[i], i, m->buf, m->len))
				return -EIO;
		return 1;
	}
	return -ENXIO;
}

unsigned int wlog_count(int chip, int reg)
{
	unsigned int n = 0;

	for (int i = 0; i < nwlog; i++)
		n += wlog[i].chip == chip && wlog[i].reg == reg;
	return n;
}

void make_client(struct i2c_client *c, int chip)
{
	static struct i2c_adapter root, leaf[NCHIPS];
	static char labels[NCHIPS][16];

	memset(c, 0, sizeof(*c));
	leaf[chip].parent = &root;
	leaf[chip].chip = chip;
	c->adapter = &leaf[chip];
	c->addr = 0x28 + chip % 6;
	c->chip = chip;
	c->dev.chip = chip;
	snprintf(labels[chip], sizeof(labels[chip]), "PoE-%02d", chip + 1);
	c->dev.props[c->dev.nprops++] = (struct prop){ "label", labels[chip], 0, true };
	c->dev.props[c->dev.nprops++] = (struct prop){ "reset-gpios", "x", 0, true };
	devs[chip] = &c->dev;
}

void run_work(struct work_struct *w)
{
	if (w->pending) {
		w->pending = 0;
		w->fn(w);
	}
}

int harness_total_used(void) { return total_reg.used_mw; }
int harness_card_used(int card) { return card_reg[card].used_mw; }
