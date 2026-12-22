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

bool scope_acq_cancelled(atomic_val_t gen)
{
	return !atomic_get(&acq_running) || atomic_get(&acq_trig_gen) != gen;
}

int scope_acq_afe(unsigned int ch, struct fpga_afe *afe)
{
	/* volts need a known V/div: latching relays are unknown until first set (or after a failed write) */
	if (fpga_afe_get(ch, afe)) {
		scope_cfg_afe(ch, afe);
		int rc = fpga_afe_apply(ch, afe);

		if (rc) {
			LOG_WRN("scope_acq: CH%u front end not applied", ch + 1);
			return rc;   /* the V/div is unknown: no frame under it */
		}
	}
	return 0;
}

static int arm(const struct fpga_trigger *t)
{
	const uint8_t tcfg[] = { t->edge, t->level, t->hyst };
	const uint8_t go = 1;
	const uint8_t decim = fpga_decim_byte(t);
	int rc = fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));

	rc = rc ?: fpga_write(FPGA_REG_DECIM, &decim, 1);
	const uint8_t post[2] = { t->post, t->post >> 8 };

	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, post, fpga_ring_depth() > FPGA_CAPTURE_DEPTH ? 2 : 1);
	rc = rc ?: fpga_write_pre(t);
	return rc ?: fpga_write(FPGA_REG_CTRL, &go, 1);
}

/* Arm, then wait for the freeze. Returns 0 with *wp set (*forced: FORCE had to fire, no edge ended it), -EAGAIN if
 * cancelled (caller re-arms), or an SPI error. Waiting longer than one refresh shows the sweep's idle state. */
int acq_capture(const struct fpga_trigger *t, atomic_val_t gen, uint16_t *wp, bool *forced)
{
	uint8_t st = 0;
	const uint8_t off = 0, on = 1;
	const int64_t t0 = k_uptime_get();
	const int64_t t_force = t0 + t->auto_ms;
	const int64_t poll_ms = CLAMP(fpga_capture_window_ms(t) / 8, 1, WAIT_POLL_MS);   /* 1/8 of the expected fill, between one tick and one refresh */
	bool shown = false;
	int rc = fpga_write(FPGA_REG_FORCE, &off, 1);

	*forced = false;
	rc = rc ?: arm(t);
	while (rc == 0) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			uint8_t w[2] = { 0, 0 };

			rc = fpga_read(FPGA_REG_WPTRIG, w, fpga_ring_depth() > FPGA_CAPTURE_DEPTH ? 2 : 1);
			*wp = w[0] | w[1] << 8;
			break;
		}
		if (scope_acq_cancelled(gen)) {
			rc = -EAGAIN;
			break;
		}
		if (rc == 0 && t->auto_ms && !*forced && k_uptime_get() >= t_force) {
			rc = fpga_write(FPGA_REG_FORCE, &on, 1);   /* AUTO: fires once the ring has filled */
			*forced = true;
		}
		if (!shown && k_uptime_get() - t0 >= WAIT_POLL_MS) {
			atomic_set(&acq_state, atomic_get(&acq_idle_state));   /* no edge within a refresh: AUTO / WAIT */
			shown = true;
		}
		k_sleep(K_MSEC(poll_ms));
	}
	if (*forced) {
		(void)fpga_write(FPGA_REG_FORCE, &off, 1);
	}
	return rc;
}

/* Route channel ch (0/1) to both ADC halves (FAST pins), or neither (ch < 0: dual). */
int acq_fast_route(int ch)
{
	int rc = fpga_fast_set(ch == 0 ? FPGA_FAST_CH2 : FPGA_FAST_CH1, false);

	return rc ?: ch < 0 ? fpga_fast_set(FPGA_FAST_CH1 | FPGA_FAST_CH2, false) : fpga_fast_set(ch ? FPGA_FAST_CH2 : FPGA_FAST_CH1, true);
}

/* ---- calibration capture path (awto-2000#246) ---- */

/* Forced trigger once the ring is full, decim 0: no AUTO floor, no trigger wait. post only has to be > 0. */
#define CAL_POST 16u
#define CAL_HW_WAIT_MS 250   /* acq thread's in-flight capture ends within WAIT_POLL_MS once stopped; + one ring read, x1.25 */

static bool s_cal_dual;   /* cal captures run in dual mode (each ADC half its own channel) */

int scope_acq_cal_begin(void)
{
	scope_acq_stop();
	if (k_mutex_lock(&acq_hw, K_MSEC(CAL_HW_WAIT_MS)) != 0) {
		LOG_WRN("scope_acq: cal: capture hardware busy for %d ms", CAL_HW_WAIT_MS);
		return -EBUSY;
	}
	s_cal_dual = false;
	return acq_fast_route(0);
}

void scope_acq_cal_mode(bool dual)
{
	s_cal_dual = dual && fpga_has_dual();
}

bool scope_acq_cal_dual(void)
{
	return s_cal_dual;
}

void scope_acq_cal_end(void)
{
	k_mutex_unlock(&acq_hw);
}

struct cal_acc {
	uint32_t sum[2];
	uint32_t pos;       /* ring index of the next byte */
	uint8_t lo, hi;
	unsigned int par;
	bool dual;
};

static void cal_chunk(uint8_t *t, size_t n, void *ctx)
{
	struct cal_acc *a = ctx;

	for (size_t i = 0; i < n; i++) {   /* the chunk starts at ring index pos: t[i] has the parity of pos + i */
		a->sum[(a->pos + i) & 1u] += t[i];
		if (!a->dual || ((a->pos + i) & 1u) == a->par) {   /* dual: the other half carries the other channel */
			a->lo = MIN(a->lo, t[i]);
			a->hi = MAX(a->hi, t[i]);
		}
	}
	a->pos += n;
}

/* Streams the ring in bursts through acq_chunk (the acq thread is parked under acq_hw). */
int scope_acq_cal_capture(unsigned int ch, unsigned int n, float *mean_a, float *mean_b)
{
	struct fpga_trigger t = { .edge = FPGA_EDGE_RISING, .level = A2K_ZERO_CODE, .hyst = SCOPE_ACQ_HYST,
				  .post = CAL_POST, .force = true };
	const uint16_t depth = fpga_ring_depth();
	uint16_t wp;
	bool clip = false;

	if (ch > 1) {
		return -EINVAL;
	}
	t.dual = s_cal_dual;
	n = MIN(n, (unsigned int)(FPGA_CAPTURE_DEPTH * 4)) & ~1u;
	if (n == 0) {
		return -EINVAL;
	}
	acq_afe_sync();   /* scope_cfg changes reach the relays here, the acq thread is parked */
	int rc = acq_fast_route(s_cal_dual ? -1 : (int)ch);
	const unsigned int par = ch == 0 ? AW2_DUAL_CH1_PAR : AW2_DUAL_CH1_PAR ^ 1u;

	if (s_cal_dual) {
		t.tsel_b = par == 1u;
	}
	rc = rc ?: fpga_capture(&t, &wp);
	const uint16_t first = (uint16_t)((wp + t.post + 2u + depth - n) % depth);   /* the ring's newest byte is at wp + post + 1 */

	struct cal_acc acc = { .pos = first, .lo = 255, .par = par, .dual = s_cal_dual };

	rc = rc ?: fpga_ring_stream(first, n, acq_chunk, cal_chunk, &acc);   /* n and depth are even */
	if (rc) {
		return rc;
	}
	clip = acc.lo == 0 || acc.hi == 255;
	if (clip) {
		LOG_WRN("scope_acq: cal capture clipped, bytes %u..%u", acc.lo, acc.hi);
	}
	*mean_a = (float)acc.sum[0] / ((float)n / 2.0f);   /* even ring bytes: slice A, the reference of the interleave balance */
	*mean_b = (float)acc.sum[1] / ((float)n / 2.0f);
	if (s_cal_dual) {   /* the channel's own ADC half: both means are its bytes */
		*mean_a = *mean_b = (par ? *mean_b : *mean_a);
	}
	return clip ? -ERANGE : 0;
}
