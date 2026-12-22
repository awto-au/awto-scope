#include "scope_cfg.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include "scope_acq.h"
#include "a2k_board/persist.h"

static const uint16_t vdiv_mv[SCOPE_VDIV_STEPS] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };
static const uint16_t probe_x[SCOPE_PROBE_COUNT] = { 1, 10, 100, 1000 };

static K_MUTEX_DEFINE(s_lock);
static struct scope_cfg s_cfg = {
	.ch = { { .on = true, .vdiv = 6, .coupling = SCOPE_CPL_DC },
		{ .on = true, .vdiv = 6, .coupling = SCOPE_CPL_DC } },
};
static atomic_t s_gen;

uint16_t scope_vdiv_mv(unsigned int step)
{
	return vdiv_mv[MIN(step, SCOPE_VDIV_STEPS - 1)];
}

unsigned int scope_vdiv_step_ceil(uint32_t mv)
{
	for (unsigned int i = 0; i < SCOPE_VDIV_STEPS; i++) {
		if (vdiv_mv[i] >= mv) {
			return i;
		}
	}
	return SCOPE_VDIV_STEPS - 1;
}

unsigned int scope_probe_x(unsigned int probe)
{
	return probe_x[MIN(probe, SCOPE_PROBE_COUNT - 1)];
}

const char *scope_coupling_name(unsigned int c)
{
	static const char * const n[] = { "AC", "DC", "GND" };

	return n[MIN(c, SCOPE_CPL_COUNT - 1)];
}

const char *scope_sweep_name(unsigned int s)
{
	static const char * const n[] = { "Auto", "Normal", "Single" };

	return n[MIN(s, SCOPE_SWEEP_COUNT - 1)];
}

uint32_t scope_cfg_gen(void)
{
	return (uint32_t)atomic_get(&s_gen);
}

void scope_cfg_get(struct scope_cfg *out)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	*out = s_cfg;
	k_mutex_unlock(&s_lock);
	out->digital = fpga_digital_wanted();   /* the shell `fpga dig` sets the flag directly */
}

static bool s_restoring;

void scope_persist_touch(void)
{
	struct scope_setup s;

	if (s_restoring) {
		return;
	}
	struct persist_scope_settings p = { 0 };

	scope_setup_get(&s);
	p.tb = s.tb;
	p.trig_level = s.level;
	p.trig_edge = s.edge;
	p.trig_mode = s.cfg.sweep;
	p.trig_src = s.cfg.trig_src;
	p.hpos = s.cfg.hpos;
	p.dig_family = s.cfg.dig_family;
	p.dig_lo_mv = s.cfg.dig_lo_mv;
	p.dig_hi_mv = s.cfg.dig_hi_mv;
	for (unsigned int i = 0; i < SCOPE_CHANNELS; i++) {
		p.ch_flags[i] = (s.cfg.ch[i].on ? 1 : 0) | (s.cfg.ch[i].invert ? 2 : 0) | (i == 0 && s.cfg.digital ? 4 : 0);
		p.ch_probe[i] = s.cfg.ch[i].probe;
		p.ch_vpos[i] = s.cfg.ch[i].vpos;
	}
	persist_scope_set(&p);
}

void scope_persist_restore(void)
{
	struct persist_scope_settings p;
	struct scope_setup s;

	if (!persist_scope_get(&p)) {
		return;
	}
	scope_setup_get(&s);
	s.tb = p.tb;
	s.level = p.trig_level;
	s.edge = p.trig_edge <= FPGA_EDGE_ANY ? p.trig_edge : s.edge;
	s.cfg.sweep = p.trig_mode;
	s.cfg.trig_src = p.trig_src;
	s.cfg.hpos = p.hpos;
	s.cfg.dig_family = p.dig_family;
	s.cfg.dig_lo_mv = p.dig_lo_mv;
	s.cfg.dig_hi_mv = p.dig_hi_mv;
	for (unsigned int i = 0; i < SCOPE_CHANNELS; i++) {
		s.cfg.ch[i].on = p.ch_flags[i] & 1;
		s.cfg.ch[i].invert = p.ch_flags[i] & 2;
		s.cfg.digital = (p.ch_flags[0] & 4) != 0;
		s.cfg.ch[i].probe = p.ch_probe[i];
		s.cfg.ch[i].vpos = p.ch_vpos[i];
		/* V/div, coupling, BW limit were restored into the AFE by persist_apply_settings */
		struct fpga_afe a;

		if (fpga_afe_get(i, &a) == 0 && a.mv_per_div) {
			s.cfg.ch[i].vdiv = scope_vdiv_step_ceil(a.mv_per_div);
			s.cfg.ch[i].coupling = a.gnd ? SCOPE_CPL_GND : a.dc ? SCOPE_CPL_DC : SCOPE_CPL_AC;
			s.cfg.ch[i].bw_limit = a.bw_limit;
		}
	}
	s_restoring = true;
	scope_setup_apply(&s);   /* each setter clamps its own field */
	s_restoring = false;
}

static void clamp_cfg(struct scope_cfg *c)
{
	for (unsigned int i = 0; i < SCOPE_CHANNELS; i++) {
		struct scope_ch_cfg *h = &c->ch[i];

		h->vdiv = MIN(h->vdiv, SCOPE_VDIV_STEPS - 1);
		h->coupling = MIN(h->coupling, SCOPE_CPL_COUNT - 1);
		h->probe = MIN(h->probe, SCOPE_PROBE_COUNT - 1);
		h->vpos = CLAMP(h->vpos, -SCOPE_VPOS_MAX, SCOPE_VPOS_MAX);
	}
	c->trig_src = MIN(c->trig_src, SCOPE_CHANNELS - 1);
	c->sweep = MIN(c->sweep, SCOPE_SWEEP_COUNT - 1);
	c->disp = c->disp == SCOPE_DISP_XY ? SCOPE_DISP_XY : SCOPE_DISP_YT;
	c->hpos = CLAMP(c->hpos, -SCOPE_HPOS_MAX, SCOPE_HPOS_MAX);
	c->dig_family = MIN(c->dig_family, SCOPE_DIG_CUSTOM);
}

/* Apply a change under the lock, then wake the capture thread: it re-arms with the new setup. */
static void commit(const struct scope_cfg *c)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_cfg = *c;
	clamp_cfg(&s_cfg);
	fpga_set_digital(s_cfg.digital);
	k_mutex_unlock(&s_lock);
	atomic_inc(&s_gen);
	scope_acq_kick();
	scope_persist_touch();
}

void scope_cfg_touch(void)
{
	atomic_inc(&s_gen);
	scope_acq_kick();
}

void scope_cfg_set(const struct scope_cfg *in)
{
	commit(in);
}

/* Low / high input thresholds per family; vdd_mv sets the V/div. Sources: docs/hantek/scpi.md :ACQuire:DIGital:FAMily. */
static const struct { const char *name; int16_t lo_mv, hi_mv, vdd_mv; } dig_fam[SCOPE_DIG_CUSTOM] = {
	[SCOPE_DIG_1V8] = { "1.8V", 630, 1170, 1800 },
	[SCOPE_DIG_3V3] = { "3.3V", 800, 2000, 3300 },
	[SCOPE_DIG_5V]  = { "5V", 1500, 3500, 5000 },
	[SCOPE_DIG_12V] = { "12V", 3600, 8400, 12000 },
};

const char *scope_dig_family_name(unsigned int fam)
{
	return fam < SCOPE_DIG_CUSTOM ? dig_fam[fam].name : "Custom";
}

void scope_dig_mv(const struct scope_cfg *c, int *lo_mv, int *hi_mv)
{
	if (c->dig_family < SCOPE_DIG_CUSTOM) {
		*lo_mv = dig_fam[c->dig_family].lo_mv;
		*hi_mv = dig_fam[c->dig_family].hi_mv;
	} else {
		*lo_mv = c->dig_lo_mv;
		*hi_mv = c->dig_hi_mv;
	}
}

void scope_cfg_defaults(struct scope_cfg *out)
{
	memset(out, 0, sizeof(*out));
	out->dig_family = SCOPE_DIG_3V3;
	out->dig_lo_mv = dig_fam[SCOPE_DIG_3V3].lo_mv;
	out->dig_hi_mv = dig_fam[SCOPE_DIG_3V3].hi_mv;
	for (unsigned int i = 0; i < SCOPE_CHANNELS; i++) {
		out->ch[i] = (struct scope_ch_cfg){ .on = true, .vdiv = 6, .coupling = SCOPE_CPL_DC };
	}
}

#define SETTER(name, type, field)                                              \
	void name(unsigned int ch, type v)                                     \
	{                                                                      \
		struct scope_cfg c;                                            \
		if (ch >= SCOPE_CHANNELS) {                                    \
			return;                                                \
		}                                                              \
		scope_cfg_get(&c);                                             \
		c.ch[ch].field = v;                                            \
		commit(&c);                                                    \
	}

SETTER(scope_ch_set_on, bool, on)
SETTER(scope_ch_set_vdiv, unsigned int, vdiv)
SETTER(scope_ch_set_coupling, unsigned int, coupling)
SETTER(scope_ch_set_bw_limit, bool, bw_limit)
SETTER(scope_ch_set_probe, unsigned int, probe)
SETTER(scope_ch_set_invert, bool, invert)
SETTER(scope_ch_set_vpos, int, vpos)

void scope_cfg_afe(unsigned int ch, struct fpga_afe *afe)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const struct scope_ch_cfg *h = &c.ch[MIN(ch, SCOPE_CHANNELS - 1)];

	*afe = (struct fpga_afe){
		.mv_per_div = vdiv_mv[h->vdiv], .dc = h->coupling != SCOPE_CPL_AC,
		.bw_limit = h->bw_limit, .gnd = h->coupling == SCOPE_CPL_GND, .off = !h->on,
	};
}

#define TOP_SETTER(name, type, field)                  \
	void name(type v)                              \
	{                                              \
		struct scope_cfg c;                    \
		scope_cfg_get(&c);                     \
		c.field = v;                           \
		commit(&c);                            \
	}

TOP_SETTER(scope_set_trig_src, unsigned int, trig_src)
TOP_SETTER(scope_set_sweep, unsigned int, sweep)
TOP_SETTER(scope_set_disp, unsigned int, disp)
TOP_SETTER(scope_set_hpos, int, hpos)
TOP_SETTER(scope_set_digital, bool, digital)

void scope_set_dig_family(unsigned int fam)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	c.dig_family = MIN(fam, SCOPE_DIG_CUSTOM);
	if (fam < SCOPE_DIG_CUSTOM) {
		unsigned int step = 0;

		while (step < SCOPE_VDIV_STEPS - 1 && 4u * scope_vdiv_mv(step) < (unsigned int)dig_fam[fam].vdd_mv) {
			step++;
		}
		for (unsigned int i = 0; i < SCOPE_CHANNELS; i++) {
			c.ch[i].vdiv = step;
		}
		c.dig_lo_mv = dig_fam[fam].lo_mv;   /* Custom starts from the last family */
		c.dig_hi_mv = dig_fam[fam].hi_mv;
	}
	commit(&c);
}

void scope_set_dig_custom(int lo_mv, int hi_mv)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	c.dig_family = SCOPE_DIG_CUSTOM;
	c.dig_lo_mv = (int16_t)CLAMP(lo_mv, -32000, 32000);
	c.dig_hi_mv = (int16_t)CLAMP(hi_mv, -32000, 32000);
	commit(&c);
}

void scope_setup_get(struct scope_setup *out)
{
	scope_cfg_get(&out->cfg);
	scope_acq_get_trigger(&out->level, &out->edge);
	out->tb = scope_acq_get_timebase();
}

void scope_setup_apply(const struct scope_setup *in)
{
	scope_cfg_set(&in->cfg);
	scope_acq_set_trigger(in->level, in->edge);
	scope_acq_set_timebase(in->tb);
}

void scope_setup_default(struct scope_setup *out)
{
	scope_cfg_defaults(&out->cfg);
	out->level = 128;
	out->edge = FPGA_EDGE_RISING;
	out->tb = SCOPE_ACQ_TB_DEFAULT;
}
