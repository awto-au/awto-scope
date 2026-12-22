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

LOG_MODULE_DECLARE(scope_acq, LOG_LEVEL_INF);

/* Roll (aw2_gateware, steps >= A2K_TB_AW2_ROLL): one point per screen / 256, the mean of a forced decim-15 capture
 * that fills the point's time (bounded by the ring), appended to the history in f->s. */
#define ROLL_DECIM    15
#define ROLL_POST     2

static int64_t s_roll_next;   /* uptime of the next point */
static int64_t s_roll_last;   /* uptime the previous point began */
static float s_roll_ts;       /* measured seconds per history point */
static uint16_t s_roll_n;     /* real points in the history */
static uint8_t s_roll_tb;     /* settings the history was taken under */
static uint16_t s_roll_mv[2];
static int s_roll_mode = -1;  /* 0 CH1, 1 CH2, 2 both */

struct roll_sum {
	uint32_t sum[2];   /* by channel */
	struct a2k_adc_b b1;   /* dual: CH1's ADC B trim */
	bool dual;
};

static void roll_feed(uint8_t *c, size_t n, void *ctx)
{
	struct roll_sum *r = ctx;

	if (!r->dual) {
		for (size_t i = 0; i < n; i++) {
			r->sum[0] += c[i];
		}
		return;
	}
	const unsigned int even = AW2_DUAL_CH1_PAR == 0u ? 0u : 1u;   /* channel of the even ring bytes (chunks start even) */

	for (size_t i = 0; i + 1 < n; i += 2) {
		r->sum[even] += even == 0u ? a2k_adc_b_apply(&r->b1, c[i]) : c[i];
		r->sum[even ^ 1u] += even == 0u ? c[i + 1] : a2k_adc_b_apply(&r->b1, c[i + 1]);
	}
}

float roll_point_s(uint8_t tb)
{
	return (float)A2K_HDIV * (float)a2k_tb_ns[tb] * 1e-9f / FPGA_CAPTURE_DEPTH;
}

/* Channel bytes one roll point averages: its time less the bus overhead, at least 8, at most what the ring holds
 * (dual: the ring bytes alternate channels). */
uint16_t roll_points(uint8_t tb, bool dual)
{
	const uint32_t us = (uint32_t)MIN(roll_point_s(tb) * 1e6f, 1e9f);
	const uint16_t room = (uint16_t)((fpga_ring_depth() - ROLL_POST - 2) / (dual ? 2 : 1));

	return (uint16_t)CLAMP((us > ROLL_OVERHEAD_US ? us - ROLL_OVERHEAD_US : 0) / ROLL_SAMPLE_US, 8, room);
}

/* The history starts over: settings changed, or the scope stopped for a while (the gap isn't history). */
static bool roll_restart(const struct scope_frame *f, int mode, const struct fpga_afe *afe, int64_t pt_ms)
{
	return !f->roll_primed || s_roll_tb != f->tb || s_roll_mode != mode ||
	       (mode != 1 && s_roll_mv[0] != afe[0].mv_per_div) || (mode != 0 && s_roll_mv[1] != afe[1].mv_per_div) ||
	       k_uptime_get() - s_roll_last > 4 * pt_ms + 2 * (int64_t)WAIT_POLL_MS;
}

/* Append this point's mean per channel (cal gain applied) to the history, newest last. */
static void roll_push(struct scope_frame *f, const struct roll_sum *rs, bool dual, unsigned int ch, const struct fpga_afe *afe, uint16_t per)
{
	for (unsigned int c = 0; c < 2; c++) {
		if (!dual && c != ch) {
			continue;
		}
		uint8_t a = (uint8_t)((rs->sum[dual ? c : 0] + per / 2) / per);
		uint8_t *const dst = c ? f->s2 : f->s;

		a2k_cal_apply(scope_acq_cal_gain(0, c, afe[c].mv_per_div), &a, 1);
		memmove(dst, dst + 1, FPGA_CAPTURE_DEPTH - 1);
		dst[FPGA_CAPTURE_DEPTH - 1] = a;
	}
}

/* Frame header of a roll frame; mode 0 CH1, 1 CH2, 2 both. */
static void roll_header(struct scope_frame *f, int mode, const struct fpga_afe *afe, const struct scope_cfg *cfg)
{
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = mode == 0 ? 0 : afe[1].mv_per_div;
	f->gain = mode == 1 ? A2K_CAL_UNITY : scope_acq_cal_gain(0, 0, afe[0].mv_per_div);
	f->gain2 = mode == 0 ? A2K_CAL_UNITY : scope_acq_cal_gain(0, 1, afe[1].mv_per_div);
	f->have = mode == 2 ? 3u : mode == 1 ? 2u : (cfg->ch[0].on ? 1u : 0u);
	f->ts = s_roll_ts;
	f->ring_ts = 0;
	f->ring_stride = 1;
	f->decim = 0;
	f->pairs = false;
	f->trig_idx = SCOPE_ACQ_TRIG_INDEX;
	f->triggered = false;
}

/* One real point per capture, appended to the history (one channel, or both on the dual ring); the thread runs the
 * next point at once, so no point is a copy. f->ts is the measured spacing, which is longer than one screen / 256
 * where a point (capture + bus time) can't be had in that time. */
int aw2_roll(struct scope_frame *f, atomic_val_t gen, bool dual, unsigned int ch)
{
	const float pt = roll_point_s(f->tb);
	const int64_t pt_ms = MAX((int64_t)(pt * 1000.0f), 1);
	const int mode = dual ? 2 : (int)ch;
	const uint16_t n = roll_points(f->tb, dual);
	const uint16_t depth = fpga_ring_depth();
	struct fpga_trigger trig = {
		.edge = FPGA_EDGE_ANY, .level = 128, .hyst = SCOPE_ACQ_HYST, .post = ROLL_POST,
		.decim = dual ? ROLL_DECIM - 1 : ROLL_DECIM, .dual = dual,
		.pre = fpga_has_pre() ? (uint16_t)(dual ? 2u * n : n) : 0, .auto_ms = 1,
	};
	struct roll_sum rs = { .dual = dual };
	struct scope_cfg cfg;
	struct fpga_afe afe[2];
	uint16_t wp;
	bool forced;

	scope_cfg_get(&cfg);
	const int afe_rc = scope_acq_afe(0, &afe[0]) ?: scope_acq_afe(1, &afe[1]);
	const bool reset = roll_restart(f, mode, afe, pt_ms);

	while (!reset && k_uptime_get() < s_roll_next) {
		if (scope_acq_cancelled(gen)) {
			return -EAGAIN;
		}
		k_sleep(K_MSEC(MIN(s_roll_next - k_uptime_get(), WAIT_POLL_MS)));
	}
	const int64_t t0 = k_uptime_get();
	const uint32_t c0 = k_cycle_get_32();
	int rc = afe_rc ?: acq_fast_route(dual ? -1 : (int)ch);

	rc = rc ?: acq_capture(&trig, gen, &wp, &forced);
	const uint32_t c1 = k_cycle_get_32();
	const uint16_t cnt = trig.pre ? (uint16_t)(dual ? 2u * n : n) : depth;   /* no pre register: the whole ring */

	if (dual) {
		scope_acq_adc_b(0, 0, afe[0].mv_per_div, &rs.b1);
	}
	/* the newest cnt ring bytes ending with the trigger's (dual: its pair, so CH1 stays on its parity) */
	rc = rc ?: fpga_ring_stream((uint16_t)(((dual ? wp & ~1u : wp) + depth - (cnt - (dual ? 2u : 1u))) % depth), cnt, acq_chunk, roll_feed, &rs);
	if (rc) {
		return rc;
	}
	const uint16_t per = dual ? cnt / 2 : cnt;   /* channel bytes summed */

	if (reset) {
		memset(f->s, A2K_ZERO_CODE, sizeof(f->s));
		memset(f->s2, A2K_ZERO_CODE, sizeof(f->s2));
		s_roll_n = 0;
		s_roll_ts = pt;
	} else {
		s_roll_ts = 0.75f * s_roll_ts + 0.25f * (float)(t0 - s_roll_last) / 1000.0f;
	}
	roll_push(f, &rs, dual, ch, afe, per);
	s_roll_n = (uint16_t)MIN(s_roll_n + 1, FPGA_CAPTURE_DEPTH);
	f->valid_from = (uint8_t)(FPGA_CAPTURE_DEPTH - s_roll_n);
	f->roll_primed = true;
	s_roll_tb = f->tb;
	s_roll_mode = mode;
	s_roll_mv[0] = afe[0].mv_per_div;
	s_roll_mv[1] = afe[1].mv_per_div;
	s_roll_last = t0;
	s_roll_next = MAX(reset ? t0 + pt_ms : s_roll_next + pt_ms, k_uptime_get());   /* late: the next point starts now */
	roll_header(f, mode, afe, &cfg);
	acq_hpos_applied = 0;
	acq_perf.arm_us = k_cyc_to_us_floor32(c1 - c0);
	acq_perf.read_us = k_cyc_to_us_floor32(k_cycle_get_32() - c1);
	acq_perf.proc_us = 0;
	acq_perf.n++;
	return 0;
}
