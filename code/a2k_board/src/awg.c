#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_AWG)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/drv.h"
#include "a2k_board/awg.h"
#include "a2k_board/fpga.h"
#include "a2k_board/unit_id.h"
#if defined(CONFIG_AW2_STOCK_FPGA)
#include "a2k_board/stock_fpga.h"
#endif
#ifdef CONFIG_AW2_UFM
#include "a2k_board/persist.h"
#endif

LOG_MODULE_REGISTER(a2k_awg, LOG_LEVEL_INF);

static a2k_drv_t s_status = { .name = "awg" };
static atomic_t s_gen;   /* bumped by every output-affecting change */
K_MUTEX_DEFINE(s_lock);

static struct awg_cfg s_cfg = {
	.type = A2K_AWG_SINE, .freq_hz = 1000, .peak_mv = 1000,
	.sq_duty = 50, .ramp_sym = 50, .trap_rise = 25, .trap_high = 25, .trap_fall = 25,
};
static bool s_table_ok;   /* the FPGA holds the table for the current shape */

/* Arb slot = one 2 KB flash page: crc32, magic, then 512 int16 LE (written last-header-first-invalid). */
#define ARB_MAGIC   0x42524141u   /* "AARB" */
#define ARB_PAGE    0x800u
#define ARB_HDR     8u
#define ARB_BYTES   (A2K_AWG_PTS * 2u)
#define ARB_CHUNK   32u           /* samples per flash read while building a table */
#define ARB_NODE    DT_NODELABEL(arb_partition)
#define ARB_DEV     DEVICE_DT_GET(DT_MTD_FROM_FIXED_PARTITION(ARB_NODE))
#define ARB_BASE    DT_REG_ADDR(ARB_NODE)
BUILD_ASSERT(ARB_HDR + ARB_BYTES <= ARB_PAGE);

static int arb_read(unsigned slot, unsigned off, void *buf, size_t n)
{
	return flash_read(ARB_DEV, ARB_BASE + slot * ARB_PAGE + off, buf, n);
}

/* Uploads live in RAM and play from there; flash is written only by awg_arb_save() (awto-2000#307). */
static int16_t s_arb_ram[A2K_AWG_SLOTS][A2K_AWG_PTS];
static bool s_arb_ok[A2K_AWG_SLOTS];

/* Saved slot in flash: header {crc32, magic} then the samples. Read-only except awg_arb_save(). */
static bool flash_slot_load(unsigned slot, int16_t out[A2K_AWG_PTS])
{
	uint32_t h[2];

	return !arb_read(slot, 0, h, sizeof(h)) && h[1] == ARB_MAGIC &&
	       !arb_read(slot, ARB_HDR, out, ARB_BYTES) && crc32_ieee((const uint8_t *)out, ARB_BYTES) == h[0];
}

bool awg_arb_valid(unsigned slot)
{
	return slot < A2K_AWG_SLOTS && s_arb_ok[slot];
}

int awg_arb_read(unsigned slot, int16_t samples[A2K_AWG_PTS])
{
	if (slot >= A2K_AWG_SLOTS) {
		return -EINVAL;
	}
	if (!s_arb_ok[slot]) {
		return -ENOENT;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	memcpy(samples, s_arb_ram[slot], ARB_BYTES);
	k_mutex_unlock(&s_lock);
	return 0;
}

static int awg_apply(bool table);

int awg_arb_store(unsigned slot, const int16_t samples[A2K_AWG_PTS])
{
	int rc = 0;

	if (slot >= A2K_AWG_SLOTS) {
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	memcpy(s_arb_ram[slot], samples, ARB_BYTES);
	s_arb_ok[slot] = true;
	if (A2K_AWG_IS_ARB(s_cfg.type) && s_cfg.type - A2K_AWG_ARB1 == slot) {
		s_table_ok = false;
		rc = s_cfg.on ? awg_apply(true) : 0;
	}
	atomic_inc(&s_gen);   /* after the hardware write: frames before it show the old output */
	k_mutex_unlock(&s_lock);
	return rc;
}

int awg_arb_save(unsigned slot)
{
	static int16_t buf[A2K_AWG_PTS];   /* off the caller's stack; s_save_lock serialises */
	static K_MUTEX_DEFINE(s_save_lock);
	int rc;

	if (slot >= A2K_AWG_SLOTS) {
		return -EINVAL;
	}
	k_mutex_lock(&s_save_lock, K_FOREVER);
	rc = awg_arb_read(slot, buf);
	if (rc) {
		k_mutex_unlock(&s_save_lock);
		return rc;
	}
	uint32_t h[2] = { crc32_ieee((const uint8_t *)buf, ARB_BYTES), ARB_MAGIC };
	const off_t base = ARB_BASE + slot * ARB_PAGE;

	rc = flash_erase(ARB_DEV, base, ARB_PAGE);
	rc = rc ?: flash_write(ARB_DEV, base + ARB_HDR, buf, ARB_BYTES);
	rc = rc ?: flash_write(ARB_DEV, base, h, sizeof(h));   /* header last: a torn save reads as empty */
	k_mutex_unlock(&s_save_lock);
	if (rc) {
		LOG_ERR("awg: arb%u save rc=%d", slot + 1, rc);
	} else {
		LOG_INF("awg: arb%u saved to flash", slot + 1);
	}
	return rc;
}

/* Caller holds s_lock. */
static int16_t arb_sample(unsigned slot, unsigned i)
{
	return s_arb_ok[slot] ? s_arb_ram[slot][i] : 0;
}

static struct a2k_awg_shape shape_of(const struct awg_cfg *c)
{
	struct a2k_awg_shape s = { .type = c->type };

	switch (c->type) {
	case A2K_AWG_SQUARE: s.duty[0] = c->sq_duty; break;
	case A2K_AWG_RAMP:   s.duty[0] = c->ramp_sym; break;
	case A2K_AWG_TRAP:   s.duty[0] = c->trap_rise; s.duty[1] = c->trap_high; s.duty[2] = c->trap_fall; break;
	default: break;
	}
	return s;
}

static int16_t cur_sample(void *ctx, unsigned i)
{
	ARG_UNUSED(ctx);
	if (A2K_AWG_IS_ARB(s_cfg.type)) {
		return arb_sample(s_cfg.type - A2K_AWG_ARB1, i);
	}
	const struct a2k_awg_shape s = shape_of(&s_cfg);

	return a2k_awg_sample(&s, i);
}

int16_t awg_sample(unsigned idx)
{
	int16_t v;

	k_mutex_lock(&s_lock, K_FOREVER);
	v = idx < A2K_AWG_PTS ? cur_sample(NULL, idx) : 0;
	k_mutex_unlock(&s_lock);
	return v;
}

#if defined(CONFIG_AW2_STOCK_FPGA)
static bool use_stock(void)
{
	return !fpga_status()->ok && stock_fpga_v07();
}
#endif

/* Caller holds s_lock. table = the shape changed; the table also loads on first use. */
static int awg_apply(bool table)
{
	uint16_t amp, off;
	bool cal_ok;

	if (unit_id_awg_present() == 0) {
		return -ENODEV;
	}
	fpga_awg_volts(s_cfg.peak_mv, s_cfg.off_mv, &amp, &off, &cal_ok);
#if defined(CONFIG_AW2_STOCK_FPGA)
	if (use_stock()) {
		const struct stock_awg a = {
			.amp = amp, .off = off, .hz = s_cfg.freq_hz, .on = s_cfg.on,
			.load_table = table || !s_table_ok, .sample = cur_sample,
		};
		int rc = stock_fpga_awg_set(&a);

		if (rc == 0 && s_cfg.on && a.load_table) {
			s_table_ok = true;
		}
		return rc;
	}
#endif
	unsigned wave;

	switch (s_cfg.type) {
	case A2K_AWG_SINE:   wave = 0; break;
	case A2K_AWG_SQUARE: wave = 1; break;   /* duty fixed at 50 % */
	case A2K_AWG_RAMP:   wave = s_cfg.ramp_sym == 50 ? 3 : 2; break;
	default:
		return s_cfg.on ? -ENOTSUP : 0;
	}
	return fpga_awg_set(wave, s_cfg.on ? s_cfg.freq_hz : 0, amp, off, true, 0);
}

static void touch(void)
{
#ifdef CONFIG_AW2_UFM
	persist_settings_touch();
#endif
}

/* Run after a state change: shape = table needs reload. Hardware is written only while on. */
static int commit(bool shape)
{
	int rc = 0;

	if (shape) {
		s_table_ok = false;
	}
	if (s_cfg.on) {
		rc = awg_apply(shape);
	}
	touch();
	return rc;
}

static int set_locked(int (*fn)(void *), void *arg)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = fn(arg);

	atomic_inc(&s_gen);   /* after the hardware write: frames before it show the old output */
	k_mutex_unlock(&s_lock);
	return rc;
}

static int do_type(void *a)
{
	const unsigned t = *(unsigned *)a;

	if (t >= A2K_AWG_TYPES) {
		return -ERANGE;
	}
	s_cfg.type = t;
	s_cfg.freq_hz = MIN(s_cfg.freq_hz, a2k_awg_freq_max(t));
	return commit(true);
}

int awg_set_type(unsigned type) { return set_locked(do_type, &type); }

static int do_freq(void *a)
{
	const uint32_t hz = *(uint32_t *)a;

	if (hz < A2K_AWG_FREQ_MIN || hz > a2k_awg_freq_max(s_cfg.type)) {
		return -ERANGE;
	}
	s_cfg.freq_hz = hz;
	return commit(false);
}

int awg_set_freq(uint32_t hz) { return set_locked(do_freq, &hz); }

static int do_peak(void *a)
{
	const int32_t mv = *(int32_t *)a;

	if (mv < 0 || mv + abs(s_cfg.off_mv) > A2K_AWG_PEAK_MAX_MV) {
		return -ERANGE;
	}
	s_cfg.peak_mv = mv;
	return commit(false);
}

int awg_set_peak_mv(int32_t mv) { return set_locked(do_peak, &mv); }

static int do_off(void *a)
{
	const int32_t mv = *(int32_t *)a;

	if (s_cfg.peak_mv + abs(mv) > A2K_AWG_PEAK_MAX_MV) {
		return -ERANGE;
	}
	s_cfg.off_mv = mv;
	return commit(false);
}

int awg_set_offset_mv(int32_t mv) { return set_locked(do_off, &mv); }

static int do_duty(uint8_t *field, unsigned pct, bool live)
{
	if (pct < 1 || pct > 99) {
		return -ERANGE;
	}
	*field = pct;
	return commit(live);
}

static int do_sq(void *a)   { return do_duty(&s_cfg.sq_duty, *(unsigned *)a, s_cfg.type == A2K_AWG_SQUARE); }
static int do_ramp(void *a) { return do_duty(&s_cfg.ramp_sym, *(unsigned *)a, s_cfg.type == A2K_AWG_RAMP); }

int awg_set_square_duty(unsigned pct) { return set_locked(do_sq, &pct); }
int awg_set_ramp_sym(unsigned pct) { return set_locked(do_ramp, &pct); }

static int do_trap(void *a)
{
	const unsigned *p = a;

	if (!p[0] || !p[1] || !p[2] || p[0] + p[1] + p[2] > 100) {
		return -ERANGE;
	}
	s_cfg.trap_rise = p[0];
	s_cfg.trap_high = p[1];
	s_cfg.trap_fall = p[2];
	return commit(s_cfg.type == A2K_AWG_TRAP);
}

int awg_set_trap(unsigned rise, unsigned high, unsigned fall)
{
	unsigned p[3] = { rise, high, fall };

	return set_locked(do_trap, p);
}

static int do_en(void *a)
{
	const bool on = *(bool *)a;
	const bool was = s_cfg.on;

	s_cfg.on = on;
	int rc = awg_apply(false);

	if (rc && on) {
		s_cfg.on = was;
	}
	touch();
	return rc;
}

int awg_enable(bool on) { return set_locked(do_en, &on); }

static int do_defaults(void *a)
{
	ARG_UNUSED(a);
	const bool on = s_cfg.on;

	s_cfg = (struct awg_cfg){
		.type = A2K_AWG_SINE, .on = on, .freq_hz = 1000, .peak_mv = 1000,
		.sq_duty = 50, .ramp_sym = 50, .trap_rise = 25, .trap_high = 25, .trap_fall = 25,
	};
	return commit(true);
}

int awg_defaults(void) { return set_locked(do_defaults, NULL); }

const struct awg_cfg *awg_cfg(void) { return &s_cfg; }

uint32_t awg_gen(void) { return (uint32_t)atomic_get(&s_gen); }

uint32_t awg_freq_word(uint32_t freq_hz) { return a2k_awg_dds_word(freq_hz); }

uint32_t awg_freq_get(void) { return s_cfg.on ? s_cfg.freq_hz : 0; }

const a2k_drv_t *awg_status(void) { return &s_status; }

int awg_init(void)
{
	unsigned saved = 0;

	for (unsigned i = 0; i < A2K_AWG_SLOTS; i++) {   /* saved slots -> RAM; flash is only read here */
		s_arb_ok[i] = flash_slot_load(i, s_arb_ram[i]);
		saved += s_arb_ok[i];
	}
	s_status.enabled = true;
	s_status.ok = true;
	LOG_INF("awg: V07 + aw2 backends, %u arb slots (%u saved)", A2K_AWG_SLOTS, saved);
	return 0;
}

/* Shell: awg show | type <0-7|sq|ramp|sine|trap|arb1-4> | freq <hz> | amp <peak mV> | offset <mV> |
 * duty sq|ramp <pct> | trap <rise> <high> <fall> | on | off | defaults */
#if defined(CONFIG_SHELL)
static const char *const k_names[A2K_AWG_TYPES] = { "sq", "ramp", "sine", "trap", "arb1", "arb2", "arb3", "arb4" };

static int cmd_awg(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t a = 0, b = 0, c = 0;
	int rc = 0;
	const char *op = argc > 1 ? argv[1] : "show";
	const bool neg = argc > 2 && argv[2][0] == '-';

	if (argc > 2 && !strcmp(op, "type")) {
		unsigned t = 0;

		while (t < A2K_AWG_TYPES && strcmp(argv[2], k_names[t])) {
			t++;
		}
		rc = t < A2K_AWG_TYPES ? awg_set_type(t) : -EINVAL;
	} else if (argc > 2 && !strcmp(op, "offset")) {
		rc = a2k_parse_num(argv[2] + neg, 10000, &a) ? awg_set_offset_mv(neg ? -(int32_t)a : (int32_t)a) : -EINVAL;
	} else if (argc > 2 && (!strcmp(op, "freq") || !strcmp(op, "amp"))) {
		rc = !a2k_parse_num(argv[2], 0xFFFFFFFF, &a) ? -EINVAL :
		     !strcmp(op, "freq") ? awg_set_freq(a) : awg_set_peak_mv(a);
	} else if (argc > 3 && !strcmp(op, "duty")) {
		rc = !a2k_parse_num(argv[3], 100, &a) ? -EINVAL :
		     !strcmp(argv[2], "sq") ? awg_set_square_duty(a) : awg_set_ramp_sym(a);
	} else if (argc > 4 && !strcmp(op, "trap")) {
		rc = (a2k_parse_num(argv[2], 100, &a) && a2k_parse_num(argv[3], 100, &b) &&
		      a2k_parse_num(argv[4], 100, &c)) ? awg_set_trap(a, b, c) : -EINVAL;
	} else if (!strcmp(op, "on") || !strcmp(op, "off")) {
		rc = awg_enable(op[1] == 'n');
	} else if (!strcmp(op, "defaults")) {
		rc = awg_defaults();
	} else if (strcmp(op, "show")) {
		shell_error(sh, "awg show|type|freq|amp|offset|duty|trap|on|off|defaults");
		return -EINVAL;
	}
	const struct awg_cfg *g = &s_cfg;

	shell_print(sh, "awg %s %s %u Hz peak %d mV off %d mV duty sq %u ramp %u trap %u/%u/%u rc=%d",
		    g->on ? "ON" : "off", k_names[g->type], g->freq_hz, g->peak_mv, g->off_mv, g->sq_duty,
		    g->ramp_sym, g->trap_rise, g->trap_high, g->trap_fall, rc);
	shell_print(sh, "arb slots valid: %d %d %d %d", awg_arb_valid(0), awg_arb_valid(1),
		    awg_arb_valid(2), awg_arb_valid(3));
	return rc;
}
SHELL_CMD_ARG_REGISTER(awg, NULL, "awg [show|type|freq|amp|offset|duty|trap|on|off|defaults] (awto-2000#280)",
		       cmd_awg, 1, 4);
#endif

#endif /* CONFIG_AW2_AWG */
