/* scope_acq backend for the stock Hantek V07 design: both channels, one burst per frame.
 * Registers and ring layout: awto-2000#237, #245. */
#include <errno.h>
#include <math.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/acq_limit.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/fpga.h"
#include "a2k_board/stock_fpga.h"
#if defined(CONFIG_AW2_UFM)
#include "a2k_board/ufm.h"
#endif
#include "scope_acq_priv.h"
#include "scope_cfg.h"

LOG_MODULE_DECLARE(scope_acq);

#define PAIRS    FPGA_CAPTURE_DEPTH   /* samples per channel in a frame */
#define BEFORE   (2 * SCOPE_ACQ_TRIG_INDEX)   /* ring bytes ahead of the trigger */
/* REG 06 pre-trigger fill / REG 08 post count, in pairs (ring advances 2 B per unit, awto-2000#290).
 * Re-arm restarts the ring at 0 and REG 06 is all V07 enforces before a trigger: it must cover idx.
 * +8 pairs covers the end-pointer jitter; the shortfall check in stock_capture guards the post side. */
#define PRE_FOR(idx)  ((idx) + 8)
#define POST_FOR(idx) ((PAIRS - (idx)) + 8)
#define POST_MAX      POST_FOR(SCOPE_ACQ_TRIG_MIN)
#define TRIG_MIN 10      /* band is level -10 .. +10 (rising) or +20 .. 0 (falling), 8-bit */
#define TRIG_MAX 235

struct rate {
	uint8_t  arm;
	uint32_t div;
	uint64_t ns;   /* sample period */
};

/* Fastest stock rate whose PAIRS samples cover the screen's A2K_HDIV divisions.
 * 500 MHz / (arm + 1) / (div + 1); the first four are stock's 125 / 100 / 50 / 20 MS/s steps,
 * then 10 MS/s / (1-2-5 x decade) as the stock divisor table (g_timebase_div_table). */
static struct rate rate_for(uint8_t tb)
{
	static const struct rate fast[] = { { 3, 0, 8 }, { 4, 0, 10 }, { 4, 1, 20 }, { 4, 4, 50 } };
	static const uint8_t mant[] = { 1, 2, 5 };
	const uint64_t need = (uint64_t)A2K_HDIV * a2k_tb_ns[tb];
	struct rate r = fast[ARRAY_SIZE(fast) - 1];

	for (size_t i = 0; i < ARRAY_SIZE(fast); i++) {
		if (fast[i].ns * PAIRS >= need) {
			return fast[i];
		}
	}
	for (uint32_t dec = 1; dec <= 100000000; dec *= 10) {
		for (size_t k = 0; k < ARRAY_SIZE(mant); k++) {
			r = (struct rate){ 0x31, mant[k] * dec - 1, 100ull * mant[k] * dec };
			if (r.ns * PAIRS >= need) {
				return r;
			}
		}
	}
	return r;
}

/* Roll: one point per 1/PAIRS of the screen, taken one at a time at the fastest rate. */
static const struct rate roll_rate = { 3, 0, 8 };

static float roll_point_s(uint8_t tb)
{
	return (float)A2K_HDIV * (float)a2k_tb_ns[tb] * 1e-9f / PAIRS;
}

static float stock_sample_s(uint8_t tb)
{
	return tb >= A2K_TB_ROLL_FIRST ? roll_point_s(tb) : (float)rate_for(tb).ns * 1e-9f;
}

/* Offset-DAC code that puts the trace at ADC 128: stock UFM scope-cal block, dual mode
 * (mode 1 = +0x50), int32 at ch * 0x28 + step * 4, valid flag at +0x2f5. Else 0x8000 (mid). */
#define ZERO_MID   0x8000
#define ZERO_PAGE0 5        /* UFM page of +0x50 */
#define ZERO_PAGES 5        /* 2 ch x 10 steps x 4 B = 80 B */
#define FLAG_PAGE  47       /* +0x2f0 */
static uint16_t s_zero[2][10];
static bool s_zero_loaded;

static void load_zero(void)
{
	memset(s_zero, 0, sizeof(s_zero));
	for (size_t i = 0; i < 2 * 10; i++) {
		s_zero[i / 10][i % 10] = ZERO_MID;
	}
	s_zero_loaded = true;
#if defined(CONFIG_AW2_UFM)
	uint8_t pg[UFM_PAGE_BYTES];

	if (ufm_read(FLAG_PAGE, 1, pg) || pg[0x2f5 - FLAG_PAGE * UFM_PAGE_BYTES] != 1) {
		LOG_WRN("scope_acq: no stock offset cal, using mid-scale DAC");
		return;
	}
	for (unsigned int p = 0; p < ZERO_PAGES; p++) {
		if (ufm_read(ZERO_PAGE0 + p, 1, pg)) {
			return;
		}
		for (unsigned int j = 0; j < 4; j++) {
			unsigned int k = p * 4 + j;

			s_zero[k / 10][k % 10] = pg[4 * j] | pg[4 * j + 1] << 8;
		}
	}
#endif
}

static unsigned int vdiv_step(uint16_t mv)
{
	static const uint16_t mvs[] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };

	for (unsigned int i = 0; i < ARRAY_SIZE(mvs); i++) {
		if (mvs[i] == mv) {
			return i;
		}
	}
	return 5;
}

static void build_cfg(struct stock_cap *c, const struct rate *r, const struct scope_frame *f, unsigned int trig_idx,
		      const struct fpga_afe afe[2], bool fall)
{
	int l = CLAMP(f->level, TRIG_MIN, TRIG_MAX);

	*c = (struct stock_cap){
		.arm = r->arm, .div = r->div, .pre = PRE_FOR(trig_idx), .post = POST_FOR(trig_idx),
		.band = { fall ? l + 20 : l - 10, fall ? l + 10 : l, fall ? l : l + 10 },
		.off = { s_zero[0][vdiv_step(afe[0].mv_per_div)], s_zero[1][vdiv_step(afe[1].mv_per_div)] },
		.src = f->src, .inhibit = f->src_off,
	};
}

/* Wait for the armed capture; -EAGAIN on cancel. Normal / single wait for a real trigger. */
static int wait_done(uint16_t *trig, uint16_t *end, int64_t poll_ms, atomic_val_t gen)
{
	int rc;

	while ((rc = stock_fpga_cap_poll(trig, end)) == -EAGAIN) {
		if (scope_acq_cancelled(gen)) {
			return -EAGAIN;
		}
		k_sleep(K_MSEC(poll_ms));
	}
	return rc;
}

/* One roll point (both channels) at the fixed fast rate; AUTO sweep so it never waits for an edge. */
static int roll_point(const struct scope_frame *f, const struct fpga_afe afe[2], atomic_val_t gen,
		      uint8_t *a, uint8_t *b)
{
	struct stock_cap c;
	uint16_t trig, end;

	build_cfg(&c, &roll_rate, f, SCOPE_ACQ_TRIG_INDEX, afe, false);
	int rc = stock_fpga_cap_config(&c);

	rc = rc ?: stock_fpga_cap_arm(true);
	rc = rc ?: wait_done(&trig, &end, 1, gen);
	return rc ?: stock_fpga_cap_read(trig, a, b, 1);
}

static int64_t s_roll_next;   /* uptime of the next point */
static uint8_t s_roll_tb;     /* settings the history was taken under */
static uint16_t s_roll_mv[2];

/* Roll: shift the history left and append one point per point interval. */
static int stock_roll(struct scope_frame *f, const struct fpga_afe afe[2], atomic_val_t gen)
{
	const float pt = roll_point_s(f->tb);
	uint8_t a, b;
	bool fresh = !f->roll_primed || s_roll_tb != f->tb || s_roll_mv[0] != afe[0].mv_per_div ||
		     s_roll_mv[1] != afe[1].mv_per_div;

	while (k_uptime_get() < s_roll_next && !fresh) {
		if (scope_acq_cancelled(gen)) {
			return -EAGAIN;
		}
		k_sleep(K_MSEC(MIN(s_roll_next - k_uptime_get(), SCOPE_ACQ_POLL_MS)));
	}
	int rc = roll_point(f, afe, gen, &a, &b);

	if (rc) {
		return rc;
	}
	f->gain = scope_acq_cal_gain(1, 0, afe[0].mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, afe[1].mv_per_div);
	a2k_cal_apply(f->gain, &a, 1);
	a2k_cal_apply(f->gain2, &b, 1);
	if (fresh) {
		memset(f->s, a, sizeof(f->s));
		memset(f->s2, b, sizeof(f->s2));
	} else {
		memmove(f->s, f->s + 1, sizeof(f->s) - 1);
		memmove(f->s2, f->s2 + 1, sizeof(f->s2) - 1);
	}
	f->s[sizeof(f->s) - 1] = a;
	f->s2[sizeof(f->s2) - 1] = b;
	f->roll_primed = true;
	s_roll_tb = f->tb;
	s_roll_mv[0] = afe[0].mv_per_div;
	s_roll_mv[1] = afe[1].mv_per_div;
	s_roll_next = k_uptime_get() + (int32_t)(pt * 1000.0f);
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->ts = pt;
	f->decim = 0;
	return 0;
}

static int stock_capture(struct scope_frame *f, atomic_val_t gen)
{
	struct fpga_afe afe[2];
	struct stock_cap c;
	uint16_t trig = 0, end = 0;
	static bool any_fall;   /* slope "both": alternate the REG 03 band polarity per capture */
	const struct rate r = rate_for(f->tb);
	/* poll at a quarter of the post-trigger fill, 1 ms .. one display refresh */
	const int64_t poll_ms = CLAMP((int64_t)(POST_FOR(f->trig_idx) * r.ns / 4000000), 1, SCOPE_ACQ_POLL_MS);

	scope_acq_afe(0, &afe[0]);
	scope_acq_afe(1, &afe[1]);
	if (!s_zero_loaded) {
		load_zero();
	}
	if (f->roll) {
		return stock_roll(f, afe, gen);
	}
	f->roll_primed = false;
	if (f->edge == FPGA_EDGE_ANY) {
		any_fall = !any_fall;
	}
	build_cfg(&c, &r, f, f->trig_idx, afe, f->edge == FPGA_EDGE_FALLING || (f->edge == FPGA_EDGE_ANY && any_fall));
	int rc = stock_fpga_cap_config(&c);

	rc = rc ?: stock_fpga_cap_arm(f->sweep == SCOPE_SWEEP_AUTO || f->force);
	rc = rc ?: wait_done(&trig, &end, poll_ms, gen);
	if (rc) {
		return rc;
	}
	if (end >= STOCK_RING || trig >= STOCK_RING ||
	    (end + STOCK_RING - trig) % STOCK_RING < 2 * (PAIRS - f->trig_idx)) {
		LOG_DBG("scope_acq: ring trig 0x%04x end 0x%04x leaves too little after the trigger", trig, end);
		return -EIO;
	}
	rc = stock_fpga_cap_read((trig + STOCK_RING - 2 * f->trig_idx) % STOCK_RING, f->s, f->s2, PAIRS);
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->gain = scope_acq_cal_gain(1, 0, f->mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, f->mv_per_div2);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	a2k_cal_apply(f->gain2, f->s2, sizeof(f->s2));
	f->ts = (float)r.ns * 1e-9f;
	f->decim = 0;
	return rc;
}

#define SPI_HZ   DT_PROP(DT_NODELABEL(fpga_spi), spi_max_frequency)
#define CFG_XACT 10   /* REG 0a 0c 02 03, arm, 0f 0e 06 08, and the re-arm 17 */
#define UFM_XACT (1 + ZERO_PAGES)

/* V07 AUTO with no trigger edge frees itself after a fixed ~2^28 cycles of 500 MHz (awto-2000#290) */
#define AUTO_MS 537

/* Ring + POST samples (upper bound: each post unit costs ~4 sample periods, cause open, awto-2000#290),
 * the AUTO timeout, plus the bus work: first-use relay defaults, zero-code load, config with its
 * settle, poll reads, burst (split at the ring end) with READ_TRIES (3) attempts. SPI: a2k_spi_ms. */
static uint32_t stock_worst_ms(uint8_t tb)
{
	struct fpga_afe a;
	uint32_t ms = tb >= A2K_TB_ROLL_FIRST ?
		      (uint32_t)ceilf(roll_point_s(tb) * 1000.0f) + SCOPE_ACQ_POLL_MS :
		      (uint32_t)ceilf(((float)STOCK_RING / 2.0f + POST_MAX) * (float)rate_for(tb).ns * 1e-6f) +
		      AUTO_MS + SCOPE_ACQ_POLL_MS;

	for (unsigned int ch = 0; ch < 2; ch++) {
		ms += fpga_afe_get(ch, &a) ? 2 * STOCK_FPGA_RELAY_MS : 0;
	}
	ms += s_zero_loaded ? 0 : UFM_XACT * a2k_spi_ms(4 + 16, SPI_HZ);
	ms += STOCK_FPGA_ARM_SETTLE_MS + CFG_XACT * a2k_spi_ms(8, SPI_HZ);
	ms += 3 * a2k_spi_ms(3 + 2, SPI_HZ);
	return ms + 2 * 3 * a2k_spi_ms(6 + 2 * PAIRS, SPI_HZ);
}

/* Offset DAC for the new range before the relays switch: its RC settles under the relay delays (stock order). */
static void stock_afe_pre(unsigned int ch, const struct fpga_afe *want)
{
	if (!s_zero_loaded) {
		load_zero();
	}
	if (stock_fpga_offset_set(ch, s_zero[ch][vdiv_step(want->mv_per_div)])) {
		LOG_WRN("scope_acq: CH%u offset DAC not written", ch + 1);
	}
}

const struct acq_backend acq_stock = {
	.capture = stock_capture, .sample_s = stock_sample_s, .worst_ms = stock_worst_ms,
	.afe_pre = stock_afe_pre, .afe_ms = 2 * STOCK_FPGA_RELAY_MS, .stale_start = true,
};
