#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_AWG)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/drv.h"
#include "a2k_board/awg.h"
#include "a2k_board/fpga.h"
#include "a2k_board/unit_id.h"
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

/* Arb data is never kept: an upload is scaled and streamed into the FPGA table (awto-2000#403). */
static int s_arb_slot = -1;   /* slot the FPGA table holds, -1 = none (a shape or nothing) */
static int32_t s_up_peak, s_up_off;   /* amplitude/offset the upload in flight was scaled with */

#define ARB_SLOT(t) ((int)(t) - A2K_AWG_ARB1)

bool awg_arb_valid(unsigned slot)
{
	return slot < A2K_AWG_SLOTS && s_arb_slot == (int)slot;
}

static int awg_apply(bool table);
static void touch(void);

int awg_arb_load(unsigned slot, unsigned first, unsigned count, int16_t (*get)(void *ctx, unsigned i), void *ctx)
{
	uint16_t amp, off;
	int rc;

	if (slot >= A2K_AWG_SLOTS || first + count > A2K_AWG_PTS) {
		return -EINVAL;
	}
	if (unit_id_awg_present() == 0) {
		return -ENODEV;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	if (first == 0) {
		s_arb_slot = -1;   /* the table is half-written until awg_arb_commit */
		s_table_ok = false;
		s_up_peak = s_cfg.peak_mv;
		s_up_off = s_cfg.off_mv;
	}
	fpga_awg_volts(s_up_peak, s_up_off, &amp, &off);
	rc = fpga_awg_table_part(first, count, get, ctx, amp, off);
	k_mutex_unlock(&s_lock);
	return rc;
}

int awg_arb_commit(unsigned slot)
{
	int rc = 0;

	if (slot >= A2K_AWG_SLOTS) {
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	if (s_cfg.peak_mv != s_up_peak || s_cfg.off_mv != s_up_off) {
		rc = -ENODATA;   /* amplitude changed mid-upload: the table is scaled wrongly */
	} else {
		s_arb_slot = slot;
		s_table_ok = true;
		s_cfg.type = A2K_AWG_ARB1 + slot;
		s_cfg.freq_hz = MIN(s_cfg.freq_hz, a2k_awg_freq_max(s_cfg.type));
		rc = s_cfg.on ? fpga_awg_set(s_cfg.freq_hz, true, 0) : 0;
		touch();
	}
	atomic_inc(&s_gen);   /* after the hardware write: frames before it show the old output */
	k_mutex_unlock(&s_lock);
	return rc;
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
		return 0;   /* no copy of arb data: previews skip arb types */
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

static bool s_fail_next;   /* test hook: the next hardware write fails (shell `awg failnext`) */

/* Caller holds s_lock. table = the shape changed; the table also loads on first use. */
static int awg_apply(bool table)
{
	uint16_t amp, off;

	if (unit_id_awg_present() == 0) {
		return -ENODEV;
	}
	if (s_fail_next) {
		s_fail_next = false;
		return -EIO;
	}
	fpga_awg_volts(s_cfg.peak_mv, s_cfg.off_mv, &amp, &off);
	if (!s_cfg.on) {
		return fpga_awg_set(0, true, 0);
	}
	if (A2K_AWG_IS_ARB(s_cfg.type)) {   /* only the PC can rebuild an arb table */
		if (s_arb_slot != ARB_SLOT(s_cfg.type) || !s_table_ok) {
			fpga_awg_set(0, true, 0);
			return -ENODATA;
		}
		return fpga_awg_set(s_cfg.freq_hz, true, 0);
	}
	s_arb_slot = -1;
	int rc = fpga_awg_table(cur_sample, NULL, amp, off, table || !s_table_ok);   /* shape changed while off */

	if (rc == 0) {
		s_table_ok = true;
	}
	return rc ?: fpga_awg_set(s_cfg.freq_hz, true, 0);
}

static void touch(void)
{
#ifdef CONFIG_AW2_UFM
	persist_settings_touch();
#endif
}

/* Run after a state change: shape = table needs reload. Hardware is written only while on. A failed write leaves
 * s_cfg as it was (set_locked restores it) and the next write reloads the table. */
static int commit(bool shape)
{
	int rc = 0;

	if (shape && !A2K_AWG_IS_ARB(s_cfg.type)) {   /* an arb table is already in the FPGA, or not selectable */
		s_table_ok = false;
		s_arb_slot = -1;
	}
	if (s_cfg.on) {
		rc = awg_apply(shape);
	}
	return rc;
}

static int set_locked(int (*fn)(void *), void *arg)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	const struct awg_cfg old = s_cfg;
	int rc = fn(arg);

	if (rc) {
		s_cfg = old;
		s_table_ok = s_table_ok && rc == -ENODATA;   /* a hardware write may have stopped half-way; a refusal wrote nothing */
	} else {
		touch();
	}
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
	if (A2K_AWG_IS_ARB(t) && ARB_SLOT(t) != s_arb_slot) {
		return -ENODATA;   /* not the table in the FPGA: upload from the PC */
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

/* The FPGA table holds the playing arb scaled for the current amplitude/offset; only a new upload rescales it. */
static bool arb_scaled(void)
{
	return A2K_AWG_IS_ARB(s_cfg.type) && s_arb_slot == ARB_SLOT(s_cfg.type);
}

static int do_peak(void *a)
{
	const int32_t mv = *(int32_t *)a;

	if (mv < 0 || mv > A2K_AWG_PEAK_MAX_MV - abs(s_cfg.off_mv)) {
		return -ERANGE;
	}
	if (arb_scaled() && mv != s_cfg.peak_mv) {
		return -ENODATA;
	}
	s_cfg.peak_mv = mv;
	return commit(false);
}

int awg_set_peak_mv(int32_t mv) { return set_locked(do_peak, &mv); }

static int do_off(void *a)
{
	const int32_t mv = *(int32_t *)a;

	if (abs(mv) > A2K_AWG_PEAK_MAX_MV - s_cfg.peak_mv) {
		return -ERANGE;
	}
	if (arb_scaled() && mv != s_cfg.off_mv) {
		return -ENODATA;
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
	s_cfg.on = *(bool *)a;
	return awg_apply(false);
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

int awg_resync(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_table_ok = false;   /* the FPGA was reloaded: table and DDS word are gone */
	s_arb_slot = -1;
	int rc = s_cfg.on ? awg_apply(true) : 0;

	atomic_inc(&s_gen);
	k_mutex_unlock(&s_lock);
	return rc;
}

const struct awg_cfg *awg_cfg(void) { return &s_cfg; }

uint32_t awg_gen(void) { return (uint32_t)atomic_get(&s_gen); }

uint32_t awg_freq_word(uint32_t freq_hz) { return a2k_awg_dds_word(freq_hz); }

uint32_t awg_freq_get(void) { return s_cfg.on ? s_cfg.freq_hz : 0; }

const a2k_drv_t *awg_status(void) { return &s_status; }

int awg_init(void)
{
	s_status.enabled = true;
	s_status.ok = true;
	LOG_INF("awg: V07 + aw2 backends, arb uploads stream to the FPGA table");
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
		rc = !a2k_parse_num(argv[2], !strcmp(op, "freq") ? 0xFFFFFFFF : A2K_AWG_PEAK_MAX_MV, &a) ? -EINVAL :
		     !strcmp(op, "freq") ? awg_set_freq(a) : awg_set_peak_mv(a);
	} else if (argc > 3 && !strcmp(op, "duty")) {
		rc = !a2k_parse_num(argv[3], 100, &a) ? -EINVAL :
		     !strcmp(argv[2], "sq") ? awg_set_square_duty(a) : awg_set_ramp_sym(a);
	} else if (argc > 4 && !strcmp(op, "trap")) {
		rc = (a2k_parse_num(argv[2], 100, &a) && a2k_parse_num(argv[3], 100, &b) &&
		      a2k_parse_num(argv[4], 100, &c)) ? awg_set_trap(a, b, c) : -EINVAL;
	} else if (!strcmp(op, "on") || !strcmp(op, "off")) {
		rc = awg_enable(op[1] == 'n');
	} else if (!strcmp(op, "failnext")) {
		s_fail_next = true;
	} else if (!strcmp(op, "defaults")) {
		rc = awg_defaults();
	} else if (strcmp(op, "show")) {
		shell_error(sh, "awg show|type|freq|amp|offset|duty|trap|on|off|defaults|failnext");
		return -EINVAL;
	}
	const struct awg_cfg *g = &s_cfg;

	shell_print(sh, "awg %s %s %u Hz peak %d mV off %d mV duty sq %u ramp %u trap %u/%u/%u rc=%d",
		    g->on ? "ON" : "off", k_names[g->type], g->freq_hz, g->peak_mv, g->off_mv, g->sq_duty,
		    g->ramp_sym, g->trap_rise, g->trap_high, g->trap_fall, rc);
	shell_print(sh, "arb in FPGA table: %d", s_arb_slot + 1);
	return rc;
}
SHELL_CMD_ARG_REGISTER(awg, NULL, "awg [show|type|freq|amp|offset|duty|trap|on|off|defaults] (awto-2000#280)",
		       cmd_awg, 1, 4);
#endif

#endif /* CONFIG_AW2_AWG */
