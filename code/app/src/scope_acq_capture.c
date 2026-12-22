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
#include "a2k/dsp/dig_decode.h"
#include "a2k/dsp/ring_reduce.h"
#include "a2k/dsp/scale.h"

LOG_MODULE_DECLARE(scope_acq, LOG_LEVEL_INF);

uint8_t acq_chunk[FPGA_MAX_BURST];
struct acq_perf acq_perf;

static void perf_note(uint32_t t0, uint32_t t1, uint32_t t2, int rc)
{
	acq_perf.arm_us = k_cyc_to_us_floor32(t1 - t0);
	acq_perf.read_us = k_cyc_to_us_floor32(t2 - t1);
	acq_perf.proc_us = k_cyc_to_us_floor32(k_cycle_get_32() - t2);
	acq_perf.n += rc == 0;   /* completed captures */
}

/* Ring of one channel -> dst: MINMAX / k-reduced, ADC B trimmed onto A and the per-capture balance applied. */
static int single_read(uint8_t *dst, const struct fpga_trigger *trig, struct aw2_plan pl, unsigned int idx, uint16_t oldest, bool mean,
		       struct il_state *st, const struct a2k_adc_b *adc_cal)
{
	const uint16_t depth = fpga_ring_depth();
	/* the trigger sits depth / 2 ring bytes after the oldest, at frame byte idx: byte 0 is idx k before it */
	const uint16_t first = (uint16_t)((oldest + depth / 2 - idx * pl.k) % depth);
	const struct a2k_adc_b cur = { adc_cal->g_q15, st->valid ? st->bal : adc_cal->add };
	struct aw2_stream as = { .depth = depth, .idx = first, .odd = cur,
				 .acc_on = pl.decim == 0 && pl.k > 1 && fpga_il_enabled() };

	if (mean) {
		a2k_reduce_init_mean(&as.red, dst, FPGA_CAPTURE_DEPTH, pl.k);
	} else {
		a2k_reduce_init(&as.red, dst, FPGA_CAPTURE_DEPTH, pl.k);
	}
	as.mm_on = trig->minmax && fpga_il_enabled();   /* B's offset: the last decim 0 record of this range, else the cal */
	as.odd_on = as.acc_on;
	int rc = fpga_ring_stream(first, (size_t)FPGA_CAPTURE_DEPTH * pl.k, acq_chunk, aw2_chunk, &as);

	a2k_reduce_end(&as.red, A2K_ZERO_CODE);
	if (rc == 0 && !mean && (trig->minmax || pl.k > 1)) {
		acq_minmax_order(dst, FPGA_CAPTURE_DEPTH);
	}
	if (rc == 0 && as.acc_on) {
		acq_il_acc_finish(&as.acc, st, adc_cal);
	} else if (rc == 0 && pl.decim == 0 && fpga_il_enabled()) {   /* decim > 0 SAMPLE repeats slice A, the reference: nothing to correct */
		il_balance_apply(dst, FPGA_CAPTURE_DEPTH, first, 1, st, adc_cal);
	}
	return rc;
}

/* Channel ch's V/div, cal gain and presence into the frame header (CH1 off: no data, only its V/div for the display). */
static void single_header(struct scope_frame *f, unsigned int ch, const struct scope_cfg *cfg, const struct fpga_afe *afe)
{
	const uint16_t gain = scope_acq_cal_gain(0, ch, afe->mv_per_div);

	a2k_cal_apply(gain, ch ? f->s2 : f->s, FPGA_CAPTURE_DEPTH);
	if (ch == 0) {
		f->mv_per_div = afe->mv_per_div;
		f->mv_per_div2 = 0;
		f->gain = gain;
		f->have = cfg->ch[0].on ? 1u : 0u;   /* both off: the ring holds an unused input */
	} else {
		struct fpga_afe a0;

		scope_acq_afe(0, &a0);
		f->mv_per_div = a0.mv_per_div;
		f->mv_per_div2 = afe->mv_per_div;
		f->gain = A2K_CAL_UNITY;
		f->gain2 = gain;
		f->have = 2u;
	}
}

/* One channel through both ADC halves (interleaved, 250 MSa/s), into f->s (ch 0) or f->s2 (ch 1). */
static int aw2_capture_single(struct scope_frame *f, atomic_val_t gen, unsigned int ch)
{
	uint8_t *const dst = ch ? f->s2 : f->s;
	const uint16_t depth = fpga_ring_depth();
	const bool dig = aw2_dig();
	const struct aw2_plan pl = aw2_plan_for(f->tb, dig);
	struct fpga_trigger trig = { .edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST };
	struct scope_cfg cfg;

	if (f->roll && !dig) {
		return aw2_roll(f, gen, false, ch);
	}
	struct dig_th dth = { 0 };

	if (dig && (!acq_dig_fits(pl.deff) || acq_dig_thresholds(f, &trig, &dth))) {
		return -ERANGE;
	}
	f->roll_primed = false;
	scope_cfg_get(&cfg);
	const float ts = a2k_sample_s(pl.deff) * pl.k;
	const unsigned int idx = dig ? SCOPE_ACQ_TRIG_INDEX : acq_place_trigger(cfg.hpos, f->tb, ts, pl.k, 0);

	if (dig) {
		acq_hpos_applied = 0;
	}
	aw2_trig_plan(&trig, pl, dig, idx);
	acq_sweep_apply(&trig, f);
	const bool mean = atomic_get(&acq_mean) && !dig && (pl.decim >= 1 || pl.k > 1);   /* decim 0 is already point samples */

	if (mean) {
		trig.minmax = false;   /* subsampled A: point samples, so their mean is the signal's */
	}
	struct fpga_afe afe;
	uint16_t wp;
	bool forced;

	const int afe_rc = scope_acq_afe(ch, &afe);   /* unapplied front end: no frame */
	struct il_state *st = &acq_il[ch][CLAMP(a2k_cal_step(afe.mv_per_div), 0, 9)];
	struct a2k_adc_b adc_cal;

	scope_acq_adc_b(0, ch, afe.mv_per_div, &adc_cal);
	const uint32_t t0 = k_cycle_get_32();
	int rc = afe_rc ?: acq_fast_route((int)ch);   /* both ADCs on the channel: aw2 pairs are one channel */

	rc = rc ?: acq_capture(&trig, gen, &wp, &forced);
	const uint32_t t1 = k_cycle_get_32();

	if (rc == 0) {
		const uint16_t oldest = a2k_ring_oldest(wp, trig.post, depth);

		if (acq_ring_wanted(f)) {
			acq_ring_serve(oldest, depth, dig, acq_chunk);
		}
		if (dig) {   /* edge words -> one level per column, trigger word at the trigger column */
			const unsigned tw = (depth - trig.post - 2) / 2;   /* trigger word, counted from the oldest */

			rc = aw2_capture_dig(f, dst, NULL, oldest, tw, trig.pre ? tw - trig.pre / 2 : 0, depth, pl.decim, acq_chunk, dth.hi, dth.lo);
		} else {
			rc = single_read(dst, &trig, pl, idx, oldest, mean, st, &adc_cal);
		}
	}
	const uint32_t t2 = k_cycle_get_32();

	f->decim = pl.decim;
	f->trig_idx = (uint8_t)idx;
	f->triggered = rc == 0 && !forced && !f->src_off;
	f->valid_from = 0;
	f->pairs = !mean && (trig.minmax || pl.k > 1 || (dig && pl.decim >= 1));
	single_header(f, ch, &cfg, &afe);
	f->ts = a2k_sample_s(pl.decim) * pl.k;
	f->ring_ts = a2k_sample_s(pl.decim);
	f->ring_stride = 1;
	perf_note(t0, t1, t2, rc);
	return rc;
}

static int aw2_capture_dual(struct scope_frame *f, atomic_val_t gen, const struct scope_cfg *cfg)
{
	const uint16_t depth = fpga_ring_depth();
	const struct aw2_plan pl = aw2_plan_dual(f->tb);
	const unsigned int c1p = AW2_DUAL_CH1_PAR, c2p = c1p ^ 1u;
	struct fpga_trigger trig = {
		.edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST,
		.post = depth / 2 - 2, .decim = pl.decim, .minmax = pl.mm, .dual = true,
		.tsel_b = (cfg->trig_src ? c2p : c1p) == 1u,
	};
	uint8_t *const chunk = acq_chunk;
	struct fpga_afe afe[2];
	uint16_t wp;
	bool forced;

	f->roll_primed = false;
	const unsigned int idx = acq_place_trigger(cfg->hpos, f->tb, a2k_sample_s(pl.deff) * pl.k, 2u * pl.k, 4u);

	/* the frame reads 256 k channel bytes = 512 k ring bytes, 2 idx k of them before the trigger (+ 4 of window slack) */
	trig.pre = fpga_has_pre() ? (uint16_t)(acq_ring_pending() ? depth / 2u : 2u * idx * pl.k + 4u) : 0;
	struct fpga_trigger fill = trig;

	fill.post = 0;
	trig.auto_ms = MAX(AUTO_MIN_MS, fpga_capture_window_ms(&fill));
	acq_sweep_apply(&trig, f);
	const int afe_rc = scope_acq_afe(0, &afe[0]) ?: scope_acq_afe(1, &afe[1]);
	const uint32_t t0 = k_cycle_get_32();
	int rc = afe_rc ?: acq_fast_route(-1);

	rc = rc ?: acq_capture(&trig, gen, &wp, &forced);
	const uint32_t t1 = k_cycle_get_32();

	if (rc == 0) {
		const uint16_t adj = pl.mm ? (wp & 2u) : 0u;   /* MINMAX windows start on a multiple of 4 ring bytes */
		const uint16_t first = (uint16_t)((wp + depth - (uint16_t)(2u * idx * pl.k) - adj) % depth);
		struct dual_stream ds;

		scope_acq_adc_b(0, 0, afe[0].mv_per_div, &ds.b1);
		if (acq_ring_wanted(f)) {
			f->mv_per_div = afe[0].mv_per_div;
			f->mv_per_div2 = afe[1].mv_per_div;
			acq_ring_serve(a2k_ring_oldest(wp, trig.post, depth), depth, false, chunk);
		}
		a2k_reduce_init(&ds.red[c1p], f->s, FPGA_CAPTURE_DEPTH, pl.k);
		a2k_reduce_init(&ds.red[c2p], f->s2, FPGA_CAPTURE_DEPTH, pl.k);
		rc = fpga_ring_stream(first, 2u * FPGA_CAPTURE_DEPTH * pl.k, chunk, acq_dual_chunk, &ds);
		a2k_reduce_end(&ds.red[0], A2K_ZERO_CODE);
		a2k_reduce_end(&ds.red[1], A2K_ZERO_CODE);
		if (rc == 0 && (pl.mm || pl.k > 1)) {
			acq_minmax_order(f->s, FPGA_CAPTURE_DEPTH);
			acq_minmax_order(f->s2, FPGA_CAPTURE_DEPTH);
		}
	}
	const uint32_t t2 = k_cycle_get_32();

	f->decim = pl.deff;
	f->trig_idx = (uint8_t)idx;
	f->triggered = rc == 0 && !forced && !f->src_off;
	f->valid_from = 0;
	f->have = 3u;
	f->pairs = pl.mm || pl.k > 1;
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->gain = scope_acq_cal_gain(1, 0, afe[0].mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, afe[1].mv_per_div);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	a2k_cal_apply(f->gain2, f->s2, sizeof(f->s2));
	f->ts = a2k_sample_s(pl.deff) * pl.k;
	f->ring_ts = pl.mm ? a2k_sample_s(pl.decim) / 2.0f : a2k_sample_s(pl.decim);
	f->ring_stride = 2;
	perf_note(t0, t1, t2, rc);
	return rc;
}

/* Dual digital: both channels' Schmitt bits as run-length words, one sample per clock; the trigger word is centred like single digital. */
static int aw2_capture_dual_dig(struct scope_frame *f, atomic_val_t gen, const struct scope_cfg *cfg)
{
	const uint16_t depth = fpga_ring_depth();
	const struct aw2_plan pl = aw2_plan_dual_dig(f->tb);

	if (!acq_dig_fits(pl.deff)) {
		return -ERANGE;   /* the ring can't hold the flat words of the screen: no frame rather than a wrong time scale */
	}
	const struct aw2_plan tp = { .decim = pl.deff, .k = 1, .deff = pl.deff };   /* trigger plan: pre words in base sample units */
	struct fpga_trigger trig = { .edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST, .dual = true,
				     .tsel_b = (cfg->trig_src ? (AW2_DUAL_CH1_PAR ^ 1u) : AW2_DUAL_CH1_PAR) == 1u };
	uint8_t *const chunk = acq_chunk;
	struct fpga_afe afe[2];
	struct dig_th dth;
	uint16_t wp;
	bool forced;

	if (acq_dig_thresholds(f, &trig, &dth)) {
		return -ERANGE;
	}
	f->roll_primed = false;
	acq_hpos_applied = 0;
	aw2_trig_plan(&trig, tp, true, SCOPE_ACQ_TRIG_INDEX);
	acq_sweep_apply(&trig, f);
	const int afe_rc = scope_acq_afe(0, &afe[0]) ?: scope_acq_afe(1, &afe[1]);
	const uint32_t t0 = k_cycle_get_32();
	int rc = afe_rc ?: acq_fast_route(-1);

	rc = rc ?: acq_capture(&trig, gen, &wp, &forced);
	const uint32_t t1 = k_cycle_get_32();

	if (rc == 0) {
		const uint16_t oldest = (wp + trig.post + 2) % depth;
		const unsigned tw = (depth - trig.post - 2) / 2;   /* trigger word, counted from the oldest */

		if (acq_ring_wanted(f)) {
			f->mv_per_div = afe[0].mv_per_div;
			f->mv_per_div2 = afe[1].mv_per_div;
			acq_ring_serve(oldest, depth, true, chunk);
		}
		rc = aw2_capture_dig(f, f->s, f->s2, oldest, tw, trig.pre ? tw - trig.pre / 2 : 0, depth, pl.decim, chunk, dth.hi, dth.lo);
	}
	const uint32_t t2 = k_cycle_get_32();

	f->decim = pl.deff;
	f->trig_idx = SCOPE_ACQ_TRIG_INDEX;
	f->triggered = rc == 0 && !forced && !f->src_off;
	f->valid_from = 0;
	f->have = 3u;
	f->pairs = pl.decim >= 1;
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->gain = scope_acq_cal_gain(1, 0, afe[0].mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, afe[1].mv_per_div);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	a2k_cal_apply(f->gain2, f->s2, sizeof(f->s2));
	f->ts = a2k_sample_s(pl.deff);
	f->ring_ts = a2k_sample_s(pl.deff);
	f->ring_stride = 1;
	perf_note(t0, t1, t2, rc);
	return rc;
}

static int aw2_capture(struct scope_frame *f, atomic_val_t gen)
{
	struct scope_cfg cfg;

	scope_cfg_get(&cfg);
	const struct acq_mode md = acq_mode_of(&cfg);

	if (md.dual && aw2_dig()) {
		return aw2_capture_dual_dig(f, gen, &cfg);
	}
	if (md.dual) {
		return f->roll ? aw2_roll(f, gen, true, 0) : aw2_capture_dual(f, gen, &cfg);
	}
	return aw2_capture_single(f, gen, md.ch);
}

static float aw2_sample_s(uint8_t tb)
{
	const struct aw2_plan pl = aw2_plan_cur(tb, aw2_dig());

	return a2k_sample_s(pl.deff) * pl.k;
}

/* One ring page read x 1.25 (`fpga ring`, docs/hantek/fpga-spi-v2.md step 4). Digital reads up to 3 passes. */
#define AW2_PAGE_US 360u
#define AW2_DIG_WORST_MS 1000u
#define AW2_ARM_MS 2u   /* arm writes + status poll over SPI */

/* AUTO: the force delay (>= fill), the post part after it, the frame's pages, the arm writes and one poll step.
 * Roll: the point interval plus the point capture. */
static uint32_t aw2_worst_ms(uint8_t tb)
{
	const bool dual = acq_mode_now().dual;
	const bool dig = aw2_dig();
	const struct aw2_plan pl = aw2_plan_cur(tb, dig);

	if (dig) {   /* the ring fills with edges, not samples: pre + post words need many periods, so slow signals need a long wait (docs/hantek/code-facts-app-lib.md) */
		struct fpga_trigger t = { 0 };

		aw2_trig_plan(&t, pl, true, SCOPE_ACQ_TRIG_INDEX);
		return MAX(AW2_DIG_WORST_MS, (uint32_t)t.auto_ms + (uint32_t)fpga_capture_window_ms(&t)) +
		       (fpga_ring_depth() / FPGA_MAX_BURST) * AW2_PAGE_US * 3u / 1000u;
	}
	if (tb >= A2K_TB_AW2_ROLL) {
		const uint32_t fill_us = roll_points(tb, dual) * ROLL_SAMPLE_US;

		return (uint32_t)ceilf(roll_point_s(tb) * 1000.0f) + (fill_us + ROLL_OVERHEAD_US) / 1000u + 1u + WAIT_POLL_MS;
	}
	struct fpga_trigger t = { 0 };

	aw2_trig_plan(&t, pl, false, SCOPE_ACQ_TRIG_MAX);
	if (dual) {
		t.minmax = pl.mm;
		t.dual = true;
		t.pre = fpga_has_pre() ? (uint16_t)(FPGA_CAPTURE_DEPTH * pl.k + 4u) : 0;
		t.auto_ms = MAX(AUTO_MIN_MS, fpga_capture_window_ms(&(struct fpga_trigger){ .pre = t.pre, .decim = t.decim, .minmax = t.minmax, .dual = true }));
	}
	const uint32_t post_ms = (uint32_t)ceilf((float)t.post * a2k_sample_s(pl.decim) * 1000.0f);
	const uint32_t read_ms = ((uint32_t)pl.k + 1u) * AW2_PAGE_US / 1000u + 1u;
	const uint32_t poll_ms = (uint32_t)CLAMP(fpga_capture_window_ms(&t) / 8, 1, WAIT_POLL_MS);

	return t.auto_ms + post_ms + read_ms + AW2_ARM_MS + poll_ms;
}

const struct acq_backend acq_aw2 = {
	.capture = aw2_capture, .sample_s = aw2_sample_s, .worst_ms = aw2_worst_ms,
	.afe_ms = FPGA_AFE_PULSE_MS + FPGA_AFE_SETTLE_MS,
};
