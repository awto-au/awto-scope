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
/* REG 06 pre-trigger fill / REG 08 post count, in pairs (ring advances 2 B per unit, awto-2000#290);
 * one channel counts samples, one ring byte each (#312 gap 4).
 * Re-arm restarts the ring at 0 and REG 06 is all V07 enforces before a trigger: it must cover idx.
 * +8 pairs covers the end-pointer jitter; the shortfall check in stock_capture guards the post side. */
#define PRE_FOR(idx)  ((idx) + 8)
#define POST_FOR(idx) ((PAIRS - (idx)) + 8)
#define POST_MAX      POST_FOR(SCOPE_ACQ_TRIG_MIN)
#define TRIG_MIN 10      /* band is level -10 .. +10, 8-bit: clamp so it never wraps */
#define TRIG_MAX 245

struct rate {
	uint8_t  arm;
	uint32_t div;
	uint64_t ns;   /* sample period */
};

/* il = samples per word period (2 = ADC interleave). Fastest stock rate whose PAIRS samples cover the screen's A2K_HDIV divisions.
 * 500 MHz / (arm + 1) / (div + 1); the first four are stock's 125 / 100 / 50 / 20 MS/s steps,
 * then 10 MS/s / (1-2-5 x decade) as the stock divisor table (g_timebase_div_table). */
static struct rate rate_for(uint8_t tb, unsigned int il)
{
	static const struct rate fast[] = { { 3, 0, 8 }, { 4, 0, 10 }, { 4, 1, 20 }, { 4, 4, 50 } };
	static const uint8_t mant[] = { 1, 2, 5 };
	const uint64_t need = (uint64_t)A2K_HDIV * a2k_tb_ns[tb];
	struct rate r = fast[ARRAY_SIZE(fast) - 1];

	for (size_t i = 0; i < ARRAY_SIZE(fast); i++) {
		if (fast[i].ns / il * PAIRS >= need) {
			return fast[i];
		}
	}
	for (uint32_t dec = 1; dec <= 100000000; dec *= 10) {
		for (size_t k = 0; k < ARRAY_SIZE(mant); k++) {
			r = (struct rate){ 0x31, mant[k] * dec - 1, 100ull * mant[k] * dec };
			if (r.ns / il * PAIRS >= need) {
				return r;
			}
		}
	}
	return r;
}

/* Stock single-channel rules (TSV fw_fpga_timebase_mode, #312 gap 4): the on channel's ADC select 0x10 / 0x20 plus
 * its enable 0x04 / 0x08; b0 interleave below tb 7, b1 FAST_RATE below tb 6 (also dual). Both on (or both off) = 0x0c. */
#define IL_TB_LIMIT   7
#define FAST_TB_LIMIT 6

static int one_channel(bool on0, bool on1)
{
	return on0 == on1 ? -1 : (on0 ? 0 : 1);
}

static uint8_t reg0e_for(int one, uint8_t tb)
{
	if (one < 0) {   /* dual: FAST_RATE as stock, awto-2000#321 */
		return 0x0c | (tb < FAST_TB_LIMIT ? 0x02 : 0);
	}
	return (one ? 0x28 : 0x14) | (tb < IL_TB_LIMIT ? 0x01 : 0) | (tb < FAST_TB_LIMIT ? 0x02 : 0);
}

static unsigned int il_for(int one, uint8_t tb)
{
	return one >= 0 && tb < IL_TB_LIMIT ? 2 : 1;
}

static int one_channel_cfg(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	return one_channel(c.ch[0].on, c.ch[1].on);
}

/* Roll: one point per 1/PAIRS of the screen, taken one at a time at the fastest rate. */
static const struct rate roll_rate = { 3, 0, 8 };

static float roll_point_s(uint8_t tb)
{
	return (float)A2K_HDIV * (float)a2k_tb_ns[tb] * 1e-9f / PAIRS;
}

static float stock_sample_s(uint8_t tb)
{
	const unsigned int il = il_for(one_channel_cfg(), tb);

	return tb >= A2K_TB_ROLL_FIRST ? roll_point_s(tb) : (float)rate_for(tb, il).ns / (float)il * 1e-9f;
}

/* Offset-DAC refs from the stock UFM scope-cal block, int32 at kind * 0xa0 + mode * 0x50 + ch * 0x28 + step * 4:
 * kind 0 = code for ADC 128, 1 = +100 counts, 2 = -100 counts. Mode 0 = one channel on, 1 = both.
 * Valid flag at +0x2f5. Else 0x8000 mid with stock's fallback slope. */
#define ZERO_MID   0x8000
#define FALLBACK_SPAN 32767   /* stock fallback slope 0xffff / 200 per count, x 100 */
#define REF_PAGES  30         /* 0x1e0 / 16 */
#define FLAG_PAGE  47         /* +0x2f0 */
#define KIND_ZERO 0
#define KIND_POS  1
#define KIND_NEG  2
static int32_t s_ref[3][2][2][10];   /* [kind][mode][ch][step] */
static bool s_zero_loaded;
/* Interleave balance (UFM 0x1e8 phase flag per channel, int32 delta at 0x1ec): stock adds the delta to the
 * samples on ring bytes of one parity (flag 0 odd, flag 1 even) when interleaved. */
#define IL_PAGE 30
static uint8_t s_il_flag[2];
static int32_t s_il_delta[2];

static void load_zero(void)
{
	for (unsigned int m = 0; m < 2; m++) {
		for (unsigned int i = 0; i < 20; i++) {
			s_ref[KIND_ZERO][m][i / 10][i % 10] = ZERO_MID;
			s_ref[KIND_POS][m][i / 10][i % 10] = ZERO_MID + FALLBACK_SPAN;
			s_ref[KIND_NEG][m][i / 10][i % 10] = ZERO_MID - FALLBACK_SPAN;
		}
	}
	s_zero_loaded = true;
#if defined(CONFIG_AW2_UFM)
	uint8_t pg[UFM_PAGE_BYTES];

	if (ufm_read(FLAG_PAGE, 1, pg) || pg[0x2f5 - FLAG_PAGE * UFM_PAGE_BYTES] != 1) {
		LOG_WRN("scope_acq: no stock offset cal, using mid-scale DAC");
		return;
	}
	for (unsigned int p = 0; p < REF_PAGES; p++) {
		if (ufm_read(p, 1, pg)) {
			return;
		}
		for (unsigned int j = 0; j < 4; j++) {
			unsigned int k = p * 4 + j;
			int32_t v = (int32_t)(pg[4 * j] | pg[4 * j + 1] << 8 | pg[4 * j + 2] << 16 | (uint32_t)pg[4 * j + 3] << 24);

			s_ref[k / 40][(k % 40) / 20][(k % 20) / 10][k % 10] = v;
		}
	}
	uint8_t il[2 * UFM_PAGE_BYTES];

	if (ufm_read(IL_PAGE, 2, il) == 0) {
		for (unsigned int ch = 0; ch < 2; ch++) {
			const uint8_t *d = &il[0x1ec - IL_PAGE * UFM_PAGE_BYTES + 4 * ch];

			s_il_flag[ch] = il[0x1e8 - IL_PAGE * UFM_PAGE_BYTES + ch];
			s_il_delta[ch] = (int32_t)(d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24);
		}
	}
#endif
}

/* Per-capture even/odd offset balance (awto-2000#318): whole-record mean difference in 1/IL_FRAC codes,
 * applied to the flagged parity. Clipped or implausible records keep the previous value (UFM delta until first). */
#define IL_FRAC_BITS 4
#define IL_MAX_DIFF  (16 << IL_FRAC_BITS)
static int32_t s_il_bal[2];
static bool s_il_bal_valid[2];

static void il_balance(uint8_t *d, size_t n, unsigned int ch, uint16_t start)
{
	const unsigned int corr = s_il_flag[ch] ? 0u : 1u;   /* parity receiving the correction */
	int32_t sum[2] = { 0, 0 };
	size_t cnt[2] = { 0, 0 };
	bool clipped = false;

	for (size_t i = 0; i < n; i++) {
		const unsigned int par = (start + i) & 1;

		sum[par] += d[i];
		cnt[par]++;
		clipped |= d[i] == 0 || d[i] == 255;
	}
	if (!clipped && cnt[0] && cnt[1]) {
		const int64_t diff = ((int64_t)sum[corr ^ 1] * cnt[corr] - (int64_t)sum[corr] * cnt[corr ^ 1]) *
				     (1 << IL_FRAC_BITS) / ((int64_t)cnt[0] * cnt[1]);

		if (diff > -IL_MAX_DIFF && diff < IL_MAX_DIFF) {
			s_il_bal[ch] = (int32_t)diff;
			s_il_bal_valid[ch] = true;
		}
	}
	const int32_t c = s_il_bal_valid[ch] ? s_il_bal[ch] : s_il_delta[ch] * (1 << IL_FRAC_BITS);

	for (size_t i = 0; i < n; i++) {
		if (((start + i) & 1) == corr) {
			d[i] = (uint8_t)CLAMP(((int32_t)d[i] * (1 << IL_FRAC_BITS) + c + (1 << (IL_FRAC_BITS - 1))) >> IL_FRAC_BITS,
					      0, 255);
		}
	}
}

static unsigned int vdiv_step(uint16_t mv);

/* Stock zero + pos x slope: slope from the +100 ref above the zero, from the -100 ref below. */
static uint16_t dac_code(unsigned int mode, unsigned int ch, unsigned int step, int pos)
{
	const int32_t z = s_ref[KIND_ZERO][mode][ch][step];
	const float slope = pos < 0 ? (float)(z - s_ref[KIND_NEG][mode][ch][step]) / 100.0f
				    : (float)(s_ref[KIND_POS][mode][ch][step] - z) / 100.0f;

	return (uint16_t)CLAMP((int)((float)z + (float)pos * slope), 0, 0xffff);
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
		      const struct fpga_afe afe[2], int one)
{
	const unsigned int cal = one < 0 ? 1 : 0;   /* UFM cal mode: 1 both channels, 0 one */
	int l = CLAMP(f->level, TRIG_MIN, TRIG_MAX);

	*c = (struct stock_cap){
		.arm = r->arm, .div = r->div, .pre = PRE_FOR(trig_idx), .post = POST_FOR(trig_idx),
		.mode = reg0e_for(one, f->tb),
		.band = { l - 10, l, l + 10 },
		.edge = f->edge <= FPGA_EDGE_ANY ? f->edge : FPGA_EDGE_RISING,
		.off = { dac_code(cal, 0, vdiv_step(afe[0].mv_per_div), f->vpos[0]),
			 dac_code(cal, 1, vdiv_step(afe[1].mv_per_div), f->vpos[1]) },
		.src = one < 0 ? f->src : one, .inhibit = one < 0 && f->src_off,
	};
}

/* Wait for the armed capture; -EAGAIN on cancel. Normal / single wait for a real trigger. */
static int wait_done(uint16_t *trig, uint16_t *end, bool *trigd, int64_t poll_ms, atomic_val_t gen)
{
	int rc;

	while ((rc = stock_fpga_cap_poll(trig, end, trigd)) == -EAGAIN) {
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
	bool trigd;

	build_cfg(&c, &roll_rate, f, SCOPE_ACQ_TRIG_INDEX, afe, -1);
	int rc = stock_fpga_cap_config(&c);

	rc = rc ?: stock_fpga_cap_arm(true);
	rc = rc ?: wait_done(&trig, &end, &trigd, 1, gen);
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
	bool trigd = false;

	scope_acq_afe(0, &afe[0]);
	scope_acq_afe(1, &afe[1]);
	const int one = one_channel(!afe[0].off, !afe[1].off);
	const unsigned int il = il_for(one, f->tb);
	const struct rate r = rate_for(f->tb, il);
	/* poll at a quarter of the post-trigger fill, 1 ms .. one display refresh */
	const int64_t poll_ms = CLAMP((int64_t)(POST_FOR(f->trig_idx) * r.ns / 4000000), 1, SCOPE_ACQ_POLL_MS);

	if (!s_zero_loaded) {
		load_zero();
	}
	if (f->roll) {
		return stock_roll(f, afe, gen);
	}
	f->roll_primed = false;
	if (one >= 0) {   /* stock: the trigger source follows the running channel */
		f->src = one;
		f->src_off = false;
	}
	build_cfg(&c, &r, f, f->trig_idx, afe, one);
	int rc = stock_fpga_cap_config(&c);

	rc = rc ?: stock_fpga_cap_arm(f->sweep == SCOPE_SWEEP_AUTO || f->force);
	rc = rc ?: wait_done(&trig, &end, &trigd, poll_ms, gen);
	if (rc) {
		return rc;
	}
	f->triggered = trigd;
	stock_fpga_caplog_mark('r', trig, end);
	if (end >= STOCK_RING || trig >= STOCK_RING ||
	    (end + STOCK_RING - trig) % STOCK_RING < (one < 0 ? 2 : 1) * (PAIRS - f->trig_idx)) {
		LOG_DBG("scope_acq: ring trig 0x%04x end 0x%04x leaves too little after the trigger", trig, end);
		return -EIO;
	}
	if (one < 0) {
		rc = stock_fpga_cap_read((trig + STOCK_RING - 2 * f->trig_idx) % STOCK_RING, f->s, f->s2, PAIRS);
	} else {   /* one sample per ring byte */
		uint8_t *on = one ? f->s2 : f->s;

		const uint16_t start = (trig + STOCK_RING - f->trig_idx) % STOCK_RING;

		rc = stock_fpga_cap_read_one(start, on, PAIRS);
		if (rc == 0 && il > 1) {
			il_balance(on, PAIRS, one, start);
		}
		memset(one ? f->s : f->s2, A2K_ZERO_CODE, PAIRS);
	}
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->gain = scope_acq_cal_gain(1, 0, f->mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, f->mv_per_div2);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	a2k_cal_apply(f->gain2, f->s2, sizeof(f->s2));
	f->ts = (float)r.ns / (float)il * 1e-9f;
	f->decim = 0;
	return rc;
}

#define SPI_HZ   DT_PROP(DT_NODELABEL(fpga_spi), spi_max_frequency)
#define CFG_XACT 10   /* REG 0a 0c 02 03, arm, 0f 0e 06 08, and the re-arm 17 */
#define UFM_XACT (2 + REF_PAGES)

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
		      (uint32_t)ceilf(((float)STOCK_RING / 2.0f + POST_MAX) * (float)rate_for(tb, 1).ns * 1e-6f) +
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
	struct scope_cfg cfg;

	scope_cfg_get(&cfg);
	const int pos = cfg.ch[ch].vpos;

	if (stock_fpga_offset_set(ch, dac_code(one_channel(cfg.ch[0].on, cfg.ch[1].on) < 0, ch, vdiv_step(want->mv_per_div), pos))) {
		LOG_WRN("scope_acq: CH%u offset DAC not written", ch + 1);
	}
}

const struct acq_backend acq_stock = {
	.capture = stock_capture, .sample_s = stock_sample_s, .worst_ms = stock_worst_ms,
	.afe_pre = stock_afe_pre, .afe_ms = 2 * STOCK_FPGA_RELAY_MS, .stale_start = true,
};
