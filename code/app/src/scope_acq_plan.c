#include "scope_acq_priv.h"
#include "scope_cfg.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"

int acq_hpos_applied;

/* The trigger at the set horizontal position fits the ring: rb ring bytes per frame byte, slack bytes of window alignment. */
static bool plan_fits(uint64_t ns, uint8_t deff, unsigned int k, unsigned int rb, unsigned int slack)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const float spd = (float)ns * 1e-9f / (a2k_sample_s(deff) * (float)k);   /* frame bytes per division */
	const unsigned int shift = (unsigned int)lroundf(fabsf((float)c.hpos) / (float)SCOPE_HPOS_UNIT * spd);

	return (SCOPE_ACQ_TRIG_INDEX + shift) * k * rb + slack <= fpga_ring_depth() / 2u;
}

static struct aw2_plan aw2_plan_dual_d(uint64_t ns, uint8_t d256, uint8_t d)
{
	unsigned int k = 1;
	const bool mm = d >= SCOPE_ACQ_MINMAX_DECIM && fpga_has_minmax() && d256 >= SCOPE_ACQ_MINMAX_DECIM;

	if (!mm) {
		d = MAX(d, 1);   /* a SAMPLE channel byte is 2^(n+1) sample clocks: n = 0 is the fastest */
	}
	if (d256 >= SCOPE_ACQ_MINMAX_DECIM) {
		const uint64_t span = (uint64_t)A2K_HDIV * ns * 1000u / ((uint64_t)A2K_SAMPLE_PS << d);   /* channel bytes across the screen */

		k = (unsigned int)CLAMP((span + FPGA_CAPTURE_DEPTH - 1) / FPGA_CAPTURE_DEPTH, 1, AW2_DUAL_USABLE / FPGA_CAPTURE_DEPTH);
	}
	return (struct aw2_plan){ .decim = mm ? d : (uint8_t)(d - 1), .k = (uint8_t)k, .deff = d, .mm = mm };
}

/* Finest decimation whose depth-sample record spans the screen; the deepest when none does (-1 is not "fastest"). */
static uint8_t tb_decim_deepest(uint64_t ns, uint16_t depth)
{
	const int d = a2k_tb_decim(ns, depth);

	return d < 0 ? A2K_DECIM_MAX : (uint8_t)d;
}

/* The coarsest-free choice: the finest decimation whose ring covers the screen and holds the trigger at the set position. */
struct aw2_plan aw2_plan_dual(uint8_t tb)
{
	const uint64_t ns = a2k_tb_ns[tb];
	const uint8_t d256 = tb_decim_deepest(ns, FPGA_CAPTURE_DEPTH);
	uint8_t d = d256;

	if (d256 >= SCOPE_ACQ_MINMAX_DECIM && fpga_ring_depth() > FPGA_CAPTURE_DEPTH) {
		d = tb_decim_deepest(ns, AW2_DUAL_USABLE);
	}
	struct aw2_plan p = aw2_plan_dual_d(ns, d256, d);

	while (!plan_fits(ns, p.deff, p.k, 2u, 4u) && d < A2K_DECIM_MAX) {
		p = aw2_plan_dual_d(ns, d256, ++d);
	}
	return p;
}

/* Digital: log2 of base samples per column so 256 columns span the 12 divisions; no register field (the words are decoded on the MCU). */
static uint8_t dig_shift(uint8_t tb)
{
	const uint64_t need_ps = (uint64_t)A2K_HDIV * a2k_tb_ns[tb] * 1000u;
	uint8_t d = 0;

	while (d < DIG_SHIFT_MAX && ((uint64_t)FPGA_CAPTURE_DEPTH * A2K_SAMPLE_PS << d) < need_ps) {
		d++;
	}
	return d;
}

/* Longest digital word, exponent n (2048 << 3n clocks): the smallest that keeps a screen's flat stretches near 256 words. */
static uint8_t dig_cap(uint8_t shift)
{
	return fpga_has_digcap() ? (uint8_t)CLAMP((shift > 12 ? (shift - 12 + 2) / 3 : 1), 1, 4) : 1;
}

/* Edge words the left half screen needs: slow screens (> 15) hold few edges, and the fill must finish within the screen time. */
static unsigned int dig_pre_edges(uint8_t shift)
{
	return fpga_has_digcap() && shift > 15 ? SCOPE_ACQ_DIG_SLOW_PRE_WORDS : SCOPE_ACQ_DIG_PRE_WORDS;
}

/* Flat stretches are cut into cap-length words (2 samples per clock): the words the ring needs for cols columns. */
static unsigned int dig_flat_words(unsigned int cols, uint8_t shift)
{
	const uint64_t cap_samples = 2ull * (2048ull << (3u * dig_cap(shift)));

	return (unsigned int)((((uint64_t)cols << shift) + cap_samples - 1u) / cap_samples);
}

bool acq_dig_fits(uint8_t shift)
{
	const unsigned int words = 2u * (dig_pre_edges(shift) + SCOPE_ACQ_DIG_POST_WORDS + dig_flat_words(FPGA_CAPTURE_DEPTH, shift) + 2u);

	return words <= fpga_ring_depth();
}

/* Dual digital: one sample per clock, so column n is one clock << (deff - 1). */
struct aw2_plan aw2_plan_dual_dig(uint8_t tb)
{
	const uint8_t d = MAX(dig_shift(tb), 1);

	return (struct aw2_plan){ .decim = (uint8_t)(d - 1), .k = 1, .deff = d };
}

struct aw2_plan aw2_plan_for(uint8_t tb, bool dig)
{
	const uint64_t ns = a2k_tb_ns[tb];
	const int d256 = a2k_tb_decim(ns, FPGA_CAPTURE_DEPTH);   /* -1: longer than 256 samples at decim 15 */
	const uint16_t depth = fpga_ring_depth();

	if (dig) {
		return (struct aw2_plan){ .decim = dig_shift(tb), .k = 1, .deff = dig_shift(tb) };
	}
	if (depth == FPGA_CAPTURE_DEPTH || (d256 >= 0 && d256 < SCOPE_ACQ_MINMAX_DECIM)) {
		return (struct aw2_plan){ .decim = (uint8_t)MAX(d256, 0), .k = 1, .deff = (uint8_t)MAX(d256, 0) };
	}
	uint8_t d = (uint8_t)MAX(a2k_tb_decim(ns, depth), 0);
	unsigned int k;

	/* finest decimation whose ring covers the screen; a trigger moved off centre needs more ring either side: coarser */
	while (true) {
		const uint64_t span = (uint64_t)A2K_HDIV * ns * 1000u / ((uint64_t)A2K_SAMPLE_PS << d);   /* ring bytes across the screen */

		k = (unsigned int)CLAMP((span + FPGA_CAPTURE_DEPTH - 1) / FPGA_CAPTURE_DEPTH, 1, depth / FPGA_CAPTURE_DEPTH);
		if (plan_fits(ns, d, k, 1u, 0u) || d >= A2K_DECIM_MAX) {
			break;
		}
		d++;
	}
	return (struct aw2_plan){ .decim = d, .k = (uint8_t)k, .deff = d };
}

struct acq_mode acq_mode_of(const struct scope_cfg *c)
{
	return (struct acq_mode){ .dual = fpga_has_dual() && c->ch[0].on && c->ch[1].on, .ch = (!c->ch[0].on && c->ch[1].on) ? 1u : 0u };
}

struct acq_mode acq_mode_now(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	return acq_mode_of(&c);
}

unsigned int scope_acq_trig_src(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const struct acq_mode md = acq_mode_of(&c);

	return md.dual ? c.trig_src : md.ch;
}

/* Plan of the current mode (dual or single) for tb. */
struct aw2_plan aw2_plan_cur(uint8_t tb, bool dig)
{
	if (acq_mode_now().dual) {
		return dig ? aw2_plan_dual_dig(tb) : aw2_plan_dual(tb);
	}
	return aw2_plan_for(tb, dig);
}

bool aw2_dig(void)
{
	return fpga_digital_wanted() && fpga_has_digital();
}

/* NORMAL / SINGLE wait for an edge (no AUTO force); FORCE fires at once; a source with no channel on free-runs in AUTO. */
void acq_sweep_apply(struct fpga_trigger *t, const struct scope_frame *f)
{
	if (f->force || (f->src_off && f->sweep == SCOPE_SWEEP_AUTO)) {
		t->auto_ms = 1;
	} else if (f->sweep != SCOPE_SWEEP_AUTO) {
		t->auto_ms = 0;
	}
}

/* The ring freezes centred (post = depth / 2 - 2): depth / 2 ring bytes before the trigger and as many from it on.
 * Trigger indices the frame can take: rb ring bytes per frame byte, slack ring bytes of window alignment. */
static void idx_limits(unsigned int rb, unsigned int slack, int *lo, int *hi)
{
	const int room = (int)(fpga_ring_depth() / 2u) - (int)slack;

	*hi = MIN(SCOPE_ACQ_TRIG_MAX, room / (int)rb);
	*lo = MAX(SCOPE_ACQ_TRIG_MIN, (int)FPGA_CAPTURE_DEPTH - room / (int)rb);
	if (*lo > *hi) {
		*lo = *hi = SCOPE_ACQ_TRIG_INDEX;
	}
}

/* Trigger index for hpos (+ = trigger left of centre), clamped to what the ring holds; records what was applied. */
uint8_t acq_place_trigger(int hpos, uint8_t tb, float ts, unsigned int rb, unsigned int slack)
{
	int lo, hi;

	idx_limits(rb, slack, &lo, &hi);
	const float spd = (float)a2k_tb_ns[tb] * 1e-9f / ts;   /* frame bytes per division */
	const int idx = CLAMP(SCOPE_ACQ_TRIG_INDEX - (int)lroundf((float)hpos / SCOPE_HPOS_UNIT * spd), lo, hi);

	acq_hpos_applied = (int)lroundf((float)(SCOPE_ACQ_TRIG_INDEX - idx) * (float)SCOPE_HPOS_UNIT / spd);
	return (uint8_t)idx;
}

int scope_acq_hpos_effective(void)
{
	struct scope_cfg c;
	int lo, hi;

	scope_cfg_get(&c);
	scope_acq_hpos_range(&lo, &hi);
	return CLAMP((int)c.hpos, lo, hi);
}

int scope_acq_hpos_applied(void)
{
	return acq_hpos_applied;
}

void scope_acq_hpos_range(int *lo, int *hi)
{
	*lo = *hi = 0;
	if (scope_acq_get_timebase() >= A2K_TB_AW2_ROLL || aw2_dig()) {
		return;   /* roll has no trigger, digital words stay centred */
	}
	*lo = -SCOPE_HPOS_MAX;   /* the plan takes a coarser decimation until the ring holds the position */
	*hi = SCOPE_HPOS_MAX;
}

/* Trigger set-up of a plan (post, pre for the trigger at frame byte idx, decim, mode, AUTO force delay); edge and level are the caller's. */
void aw2_trig_plan(struct fpga_trigger *trig, struct aw2_plan pl, bool dig, unsigned int idx)
{
	const uint16_t depth = fpga_ring_depth();

	trig->post = depth / 2 - 2;
	trig->decim = pl.decim;
	trig->minmax = pl.decim >= SCOPE_ACQ_MINMAX_DECIM && fpga_has_minmax();
	if (dig) {   /* run-length words: post counts ring bytes, 2 per word, even */
		trig->digital = true;
		trig->minmax = false;
		/* before the trigger: edge words plus the cap-length words a flat left half screen is cut into; after it the same for the right half */
		const uint32_t flat = dig_flat_words(SCOPE_ACQ_TRIG_INDEX, pl.decim);
		const uint32_t flat_r = dig_flat_words(FPGA_CAPTURE_DEPTH - SCOPE_ACQ_TRIG_INDEX, pl.decim);

		trig->post = 2 * (SCOPE_ACQ_DIG_POST_WORDS + flat_r);
		trig->dig_cap = dig_cap(pl.decim);
		trig->pre = fpga_has_pre() ? (uint16_t)MIN(2u * (dig_pre_edges(pl.decim) + flat), (unsigned)(depth - trig->post - 2)) : 0;
	} else if (fpga_has_pre()) {   /* the frame reads idx frame bytes = idx k ring bytes before the trigger */
		trig->pre = (uint16_t)MIN(acq_ring_pending() ? depth / 2u : idx * pl.k, depth / 2u);   /* RAW: the whole ring before the trigger is fresh */
	}
	/* AUTO: force once the pre-trigger fill is done (digital: 2 records), floor AUTO_MIN_MS */
	struct fpga_trigger fill = *trig;

	fill.post = 0;
	trig->auto_ms = (uint16_t)MIN(MAX(AUTO_MIN_MS, dig ? 2 * fpga_capture_window_ms(trig) : fpga_capture_window_ms(&fill)), UINT16_MAX);
}
