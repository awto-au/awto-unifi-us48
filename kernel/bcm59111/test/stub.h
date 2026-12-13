/* Host shim of the kernel API used by bcm59111.c (scripts/poe_harness.py). Force-included; every <linux/...> header is empty. */
#ifndef BCM_STUB_H
#define READ_ONCE(x) (x)
#define BCM_STUB_H
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef unsigned short umode_t;
typedef int64_t ktime_t;

#define __init
#define __exit
#define THIS_MODULE NULL
#define EXPORT_SYMBOL_GPL(s)
#define module_param(n, t, p)
#define module_param_named(n, v, t, p)
#define module_param_cb(n, o, a, p)
#define MODULE_PARM_DESC(n, d)
#define MODULE_DESCRIPTION(d)
#define MODULE_LICENSE(l)
#define MODULE_DEVICE_TABLE(t, n)
#define module_init(f)
#define module_exit(f)
#define BIT(n) (1UL << (n))
#define BIT_ULL(n) (1ULL << (n))
#define GENMASK(h, l) ((~0UL >> (63 - (h))) & (~0UL << (l)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define GFP_KERNEL 0
#define __ffs(x) ((unsigned long)__builtin_ctzl(x))
static inline u64 div64_u64(u64 a, u64 b) { return a / b; }
static inline bool test_and_clear_bit(int nr, unsigned long *a) { bool r = *a & (1UL << nr); *a &= ~(1UL << nr); return r; }
static inline char *kstrndup(const char *s, size_t n, int g) { char *p = strndup(s, n); return p; }
static inline int kstrtouint(const char *s, unsigned int base, unsigned int *res)
{
	char *e;
	unsigned long v;

	if (!*s)
		return -EINVAL;
	v = strtoul(s, &e, base);
	if (*e && !(*e == '\n' && !e[1]))
		return -EINVAL;
	*res = v;
	return 0;
}
static inline int kstrtobool(const char *s, bool *res)
{
	if (!strcmp(s, "1") || !strcmp(s, "1\n") || !strcmp(s, "y") || !strcmp(s, "on")) { *res = true; return 0; }
	if (!strcmp(s, "0") || !strcmp(s, "0\n") || !strcmp(s, "n") || !strcmp(s, "off")) { *res = false; return 0; }
	return -EINVAL;
}
bool sysfs_streq(const char *a, const char *b);
int sysfs_emit(char *buf, const char *fmt, ...);

/* virtual time: msleep advances it, ktime_get reads it */
extern s64 stub_now_ms;
void msleep(unsigned int ms);
static inline ktime_t ktime_get(void) { return stub_now_ms; }
static inline s64 ktime_to_ms(ktime_t t) { return t; }
static inline u64 ktime_get_ns(void) { return (u64)stub_now_ms * 1000000ULL; }
static inline unsigned long msecs_to_jiffies(unsigned int m) { return m; }

struct mutex { int held; };
#define DEFINE_MUTEX(n) struct mutex n = { 0 }
static inline void mutex_init(struct mutex *m) { m->held = 0; }
void mutex_lock(struct mutex *m);
static inline void mutex_unlock(struct mutex *m) { m->held = 0; }

typedef struct { int v; } atomic_t;
#define ATOMIC_INIT(i) { (i) }
static inline int atomic_read(atomic_t *a) { return a->v; }
static inline void atomic_set(atomic_t *a, int i) { a->v = i; }
static inline void atomic_inc(atomic_t *a) { a->v++; }
static inline int atomic_dec_if_positive(atomic_t *a) { return a->v > 0 ? --a->v : a->v - 1; }
static inline int atomic_xchg(atomic_t *a, int n) { int o = a->v; a->v = n; return o; }

/* work: schedule only marks pending (and the requested delay); the test runs it with run_work() */
struct work_struct { void (*fn)(struct work_struct *); int pending; };
struct delayed_work { struct work_struct work; unsigned long delay; };
#define INIT_WORK(w, f) do { (w)->fn = (f); (w)->pending = 0; } while (0)
#define INIT_DELAYED_WORK(w, f) INIT_WORK(&(w)->work, f)
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
static inline bool schedule_delayed_work(struct delayed_work *w, unsigned long d) { w->work.pending = 1; w->delay = d; return true; }
static inline bool cancel_delayed_work_sync(struct delayed_work *w) { bool p = w->work.pending; w->work.pending = 0; return p; }
extern int system_wq_obj;
#define system_wq (&system_wq_obj)
static inline bool mod_delayed_work(void *wq, struct delayed_work *w, unsigned long d) { w->work.pending = 1; w->delay = d; return true; }
static inline bool schedule_work(struct work_struct *w) { w->pending = 1; return true; }
static inline bool cancel_work_sync(struct work_struct *w) { bool p = w->pending; w->pending = 0; return p; }
static inline unsigned int work_busy(struct work_struct *w) { return 0; }

/* devices, properties, devm actions */
struct device_driver { const char *name; const void *of_match_table; };
struct prop { const char *key; const char *str; unsigned int u32v; bool present; unsigned int arr[4]; };
struct device {
	void *drvdata;
	struct prop props[8];
	int nprops;
	int chip;			/* harness: 0..11 = PoE-(chip+1) */
	const struct device_driver *driver;
	void (*act_fn[24])(void *);
	void *act_data[24];
	int nact;
};
void logf_(char lvl, const char *fmt, ...);
#define dev_err(d, ...) logf_('E', __VA_ARGS__)
#define dev_warn(d, ...) logf_('W', __VA_ARGS__)
#define dev_info(d, ...) logf_('I', __VA_ARGS__)
#define pr_err(...) logf_('E', __VA_ARGS__)
#define pr_info(...) logf_('I', __VA_ARGS__)
#define dev_err_probe(d, e, ...) (logf_('E', __VA_ARGS__), (int)(e))
static inline void dev_set_drvdata(struct device *d, void *p) { d->drvdata = p; }
static inline void *dev_get_drvdata(struct device *d) { return d->drvdata; }
void *devm_kzalloc(struct device *d, size_t n, int gfp);
int devm_add_action_or_reset(struct device *d, void (*fn)(void *), void *data);
int device_property_read_string(struct device *d, const char *k, const char **out);
int device_property_read_u32(struct device *d, const char *k, unsigned int *out);
int device_property_read_u32_array(struct device *d, const char *k, unsigned int *out, size_t n);
bool device_property_present(struct device *d, const char *k);
static inline void device_lock(struct device *d) { }
static inline void device_unlock(struct device *d) { }
static inline struct device *get_device(struct device *d) { return d; }
static inline void put_device(struct device *d) { }
static inline void device_release_driver(struct device *d) { }
static inline int device_attach(struct device *d) { return 1; }
int driver_for_each_device(struct device_driver *drv, struct device *start, void *data, int (*fn)(struct device *, void *));

struct attribute { const char *name; };
struct attribute_group { struct attribute **attrs; };
struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device *, struct device_attribute *, char *);
	ssize_t (*store)(struct device *, struct device_attribute *, const char *, size_t);
};
struct sensor_device_attribute { struct device_attribute dev_attr; int index; };
#define to_sensor_dev_attr(a) container_of(a, struct sensor_device_attribute, dev_attr)
#define SENSOR_DEVICE_ATTR_RW(n, f, i) struct sensor_device_attribute sensor_dev_attr_##n = { { { #n }, f##_show, f##_store }, i }
#define SENSOR_DEVICE_ATTR_RO(n, f, i) struct sensor_device_attribute sensor_dev_attr_##n = { { { #n }, f##_show, NULL }, i }
static inline int devm_device_add_group(struct device *d, const struct attribute_group *g) { return 0; }

enum hwmon_sensor_types { hwmon_temp };
enum { hwmon_temp_input, hwmon_temp_max, hwmon_temp_max_alarm, hwmon_temp_label };
#define HWMON_T_INPUT 1
#define HWMON_T_MAX 2
#define HWMON_T_MAX_ALARM 4
#define HWMON_T_LABEL 8
struct hwmon_channel_info { int type; };
#define HWMON_CHANNEL_INFO(t, ...) (&(const struct hwmon_channel_info){ hwmon_##t })
struct hwmon_ops {
	umode_t (*is_visible)(const void *, enum hwmon_sensor_types, u32, int);
	int (*read)(struct device *, enum hwmon_sensor_types, u32, int, long *);
	int (*read_string)(struct device *, enum hwmon_sensor_types, u32, int, const char **);
};
struct hwmon_chip_info { const struct hwmon_ops *ops; const struct hwmon_channel_info * const *info; };
struct device *devm_hwmon_device_register_with_info(struct device *d, const char *name, void *drvdata,
						    const struct hwmon_chip_info *chip, const void *groups);

/* i2c: the model is in stub.c; chip = harness index of the client */
#define I2C_FUNC_I2C 1
#define I2C_FUNC_SMBUS_BYTE_DATA 2
#define I2C_M_RD 1
#define I2C_LOCK_ROOT_ADAPTER 1
struct i2c_adapter { struct i2c_adapter *parent; int chip; };
struct i2c_client { unsigned short addr; struct i2c_adapter *adapter; struct device dev; int chip; };
struct i2c_msg { unsigned short addr; unsigned short flags; unsigned short len; u8 *buf; };
struct i2c_device_id { const char *name; };
struct of_device_id { const char *compatible; };
struct i2c_driver {
	struct device_driver driver;
	int (*probe)(struct i2c_client *);
	const struct i2c_device_id *id_table;
};
#define i2c_add_driver(d) 0
#define i2c_del_driver(d) ((void)0)
int i2c_smbus_read_byte_data(const struct i2c_client *c, u8 reg);
int i2c_smbus_write_byte_data(const struct i2c_client *c, u8 reg, u8 val);
int i2c_transfer(struct i2c_adapter *a, struct i2c_msg *m, int n);
int __i2c_transfer(struct i2c_adapter *a, struct i2c_msg *m, int n);
int i2c_master_send(const struct i2c_client *c, const char *buf, int n);
static inline bool i2c_check_functionality(struct i2c_adapter *a, u32 f) { return true; }
static inline struct i2c_adapter *i2c_parent_is_i2c_adapter(struct i2c_adapter *a) { return a->parent; }
static inline void i2c_lock_bus(struct i2c_adapter *a, int f) { }
static inline void i2c_unlock_bus(struct i2c_adapter *a, int f) { }

struct firmware { size_t size; const u8 *data; };
int request_firmware(const struct firmware **fw, const char *name, struct device *d);
void release_firmware(const struct firmware *fw);

struct gpio_desc { int card; };	/* INT pin: card 0/1; -1 = reset line */
enum gpiod_flags { GPIOD_ASIS, GPIOD_IN };
int gpiod_get_value_cansleep(const struct gpio_desc *g);
struct gpio_desc *gpiod_get(struct device *d, const char *con, enum gpiod_flags f);
int gpiod_direction_output(struct gpio_desc *g, int v);
int gpiod_direction_input(struct gpio_desc *g);
void gpiod_put(struct gpio_desc *g);

struct net_device { int carrier; };
struct net { int dummy; };
extern struct net init_net;
struct net_device *dev_get_by_name(struct net *n, const char *name);
static inline bool netif_carrier_ok(const struct net_device *n) { return n->carrier; }
static inline void dev_put(struct net_device *n) { }

struct led_trigger { const char *name; };
enum { LED_OFF = 0, LED_FULL = 255 };
void led_trigger_register_simple(const char *name, struct led_trigger **t);
void led_trigger_unregister_simple(struct led_trigger *t);
void led_trigger_event(struct led_trigger *t, int b);

/* regulator budget chain: PI supply -> card -> total (limit 0 = unlimited) */
struct regulator { int limit_mw, used_mw; struct regulator *parent; };
struct regulator_dev { struct regulator *supply; };
int regulator_request_power_budget(struct regulator *r, unsigned int mw);
void regulator_free_power_budget(struct regulator *r, unsigned int mw);

/* pse-pd core (c33) */
enum ethtool_c33_pse_admin_state { ETHTOOL_C33_PSE_ADMIN_STATE_UNKNOWN = 1, ETHTOOL_C33_PSE_ADMIN_STATE_DISABLED, ETHTOOL_C33_PSE_ADMIN_STATE_ENABLED };
enum ethtool_c33_pse_pw_d_status { ETHTOOL_C33_PSE_PW_D_STATUS_UNKNOWN = 1, ETHTOOL_C33_PSE_PW_D_STATUS_DISABLED, ETHTOOL_C33_PSE_PW_D_STATUS_SEARCHING,
	ETHTOOL_C33_PSE_PW_D_STATUS_DELIVERING, ETHTOOL_C33_PSE_PW_D_STATUS_TEST, ETHTOOL_C33_PSE_PW_D_STATUS_FAULT, ETHTOOL_C33_PSE_PW_D_STATUS_OTHERFAULT };
#define ETHTOOL_PSE_C33 1
struct pse_admin_state { int c33_admin_state; };
struct pse_pw_status { int c33_pw_status; };
struct pse_controller_dev;
struct pse_controller_ops {
	int (*pi_get_admin_state)(struct pse_controller_dev *, int, struct pse_admin_state *);
	int (*pi_get_pw_status)(struct pse_controller_dev *, int, struct pse_pw_status *);
	int (*pi_get_pw_class)(struct pse_controller_dev *, int);
	int (*pi_get_actual_pw)(struct pse_controller_dev *, int);
	int (*pi_get_voltage)(struct pse_controller_dev *, int);
	int (*pi_enable)(struct pse_controller_dev *, int);
	int (*pi_disable)(struct pse_controller_dev *, int);
};
struct pse_pi { struct regulator_dev *rdev; };
struct pse_controller_dev {
	const struct pse_controller_ops *ops;
	void *owner;
	struct mutex lock;
	struct device *dev;
	int types, nr_lines;
	struct pse_pi *pi;
};
int devm_pse_controller_register(struct device *d, struct pse_controller_dev *p);

struct kernel_param;
struct kernel_param_ops { int (*set)(const char *, const struct kernel_param *); };

/* board-IO (us48_boardio): calls are recorded, return code settable */
int us48_boardio_poe_field(unsigned int port, unsigned int field);

#endif
