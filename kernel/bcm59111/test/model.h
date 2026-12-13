/* Register model of 12 BCM59111 mchip + the harness hooks used by main.c (scripts/poe_harness.py). */
#ifndef BCM_MODEL_H
#define BCM_MODEL_H

#define NCHIPS 12
#define FW_IMG 0x4000

struct pd {
	bool present;
	int class_nibble;	/* reg 0x0c+c bits 6:4: 1..4 = class 1..4, 6 = class 0 */
	int mw;			/* load while powered */
	bool shorted;		/* detect nibble 1 */
	bool faulted;		/* overload latched: no power until re-enabled */
	int detect;		/* >0: detect nibble forced (2/3/5 invalid signature), no power */
};

struct chip {
	bool answers;		/* false: NAK everything (reset held) */
	bool fw_running;
	bool hwd_feature;	/* awto image: regs 0x20/0x21 */
	bool hwd_armed, hwd_expired;
	u8 hwd_ticks;
	bool stick12;		/* reg 0x12 reads back 0xff whatever is written */
	u8 reg[256];
	u8 fwimg[FW_IMG];
	unsigned int fw_got;
	struct pd pd[4];
	unsigned int reads[256], writes[256];
	int fail_write_reg;	/* -1 = none: writes to this register return -EIO */
};

extern struct chip mchip[NCHIPS];
extern int cor_reads;			/* reads of a clear-on-read event register (hwdb tsv), 0x60-0x6F excluded */
extern int last_cor_reg;
extern int bcast_loads, resets;

struct wlog { int chip, reg, val; };
extern struct wlog wlog[8192];
extern int nwlog;
extern char logbuf[65536];
extern int boardio_calls[64][2], nboardio, boardio_rc;
extern int fw_size_override;		/* >=0: request_firmware returns this size */
extern int card_limit_mw, total_limit_mw;
extern struct net_device stub_netdev;
extern bool netdev_exists;
extern struct led_trigger *trig_last[NCHIPS][4];
extern int trig_events[NCHIPS][4][2];

void model_reset_all(bool fw_running_all);
void model_chip_fw(struct chip *c, bool running);
void chip_set_pd(int chip, int port, int class_nibble, int mw);
void chip_set_temp_raw(int chip, int raw);
void chip_overload(int chip, int port);
void chip_hwd_expire(int chip);
void chip_event(int chip, int reg00_bit, int evt_reg, int port);
extern unsigned int allow_cor;	/* bit n: reads of event reg 0x00/0x03/0x07 are allowed (event path scenarios) */
extern int gpio_reads;
void log_clear(void);
bool log_has(const char *s);
void make_client(struct i2c_client *c, int chip);
void run_work(struct work_struct *w);
unsigned int wlog_count(int chip, int reg);
int model_read(struct chip *c, int reg);
int harness_total_used(void);
int harness_card_used(int card);
const unsigned char *harness_fw_image(void);
#endif
