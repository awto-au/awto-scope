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

LOG_MODULE_DECLARE(scope_acq);

#define PAIRS    FPGA_CAPTURE_DEPTH   /* samples per channel in a frame */
#define BEFORE   (2 * SCOPE_ACQ_TRIG_INDEX)   /* ring bytes ahead of the trigger */
/* REG 06/08 post-trigger count: covers the 2 x (PAIRS - TRIG_INDEX) bytes read after the trigger
 * whether it counts bytes or pairs (open in dual mode, #245); checked on every capture. */
#define POST     0x120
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
	for (uint32_t dec = 1; dec <= 10000000; dec *= 10) {
		for (size_t k = 0; k < ARRAY_SIZE(mant); k++) {
			r = (struct rate){ 0x31, mant[k] * dec - 1, 100ull * mant[k] * dec };
			if (r.ns * PAIRS >= need) {
				return r;
			}
		}
	}
	return r;
}

static float stock_sample_s(uint8_t tb)
{
	return (float)rate_for(tb).ns * 1e-9f;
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

static void build_cfg(struct stock_cap *c, const struct rate *r, const struct scope_frame *f,
		      const struct fpga_afe afe[2])
{
	int l = CLAMP(f->level, TRIG_MIN, TRIG_MAX);
	bool fall = f->edge == FPGA_EDGE_FALLING;   /* ANY: rising */

	*c = (struct stock_cap){
		.arm = r->arm, .div = r->div, .post = POST,
		.band = { fall ? l + 20 : l - 10, fall ? l + 10 : l, fall ? l : l + 10 },
		.off = { s_zero[0][vdiv_step(afe[0].mv_per_div)], s_zero[1][vdiv_step(afe[1].mv_per_div)] },
	};
}

static int stock_capture(struct scope_frame *f, atomic_val_t gen)
{
	struct fpga_afe afe[2];
	struct stock_cap c;
	uint16_t trig = 0, end = 0;
	const struct rate r = rate_for(f->tb);
	/* poll at a quarter of the post-trigger fill, 1 ms .. one display refresh */
	const int64_t poll_ms = CLAMP((int64_t)(POST * r.ns / 4000000), 1, SCOPE_ACQ_POLL_MS);

	scope_acq_afe(0, &afe[0]);
	scope_acq_afe(1, &afe[1]);
	if (!s_zero_loaded) {
		load_zero();
	}
	build_cfg(&c, &r, f, afe);
	int rc = stock_fpga_cap_is(&c) ? 0 : stock_fpga_cap_config(&c);

	rc = rc ?: stock_fpga_cap_arm();
	while (rc == 0 && (rc = stock_fpga_cap_poll(&trig, &end)) == -EAGAIN) {
		if (scope_acq_cancelled(gen)) {
			return -EAGAIN;
		}
		rc = 0;
		k_sleep(K_MSEC(poll_ms));
	}
	if (rc) {
		return rc;
	}
	if (end >= STOCK_RING || trig >= STOCK_RING ||
	    (end + STOCK_RING - trig) % STOCK_RING < 2 * (PAIRS - SCOPE_ACQ_TRIG_INDEX)) {
		LOG_DBG("scope_acq: ring trig 0x%04x end 0x%04x leaves too little after the trigger", trig, end);
		return -EIO;
	}
	rc = stock_fpga_cap_read((trig + STOCK_RING - BEFORE) % STOCK_RING, f->s, f->s2, PAIRS);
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

/* Trigger wait <= one record, then POST samples; plus what one capture does on the bus:
 * first-use relay defaults, zero-code load, config with its settle, poll reads, burst
 * (split at the ring end) with READ_TRIES (3) attempts each. SPI time from a2k_spi_ms. */
static uint32_t stock_worst_ms(uint8_t tb)
{
	struct fpga_afe a;
	uint32_t ms = (uint32_t)ceilf((PAIRS + POST) * (float)rate_for(tb).ns * 1e-6f) + SCOPE_ACQ_POLL_MS;

	for (unsigned int ch = 0; ch < 2; ch++) {
		ms += fpga_afe_get(ch, &a) ? 2 * STOCK_FPGA_RELAY_MS : 0;
	}
	ms += s_zero_loaded ? 0 : UFM_XACT * a2k_spi_ms(4 + 16, SPI_HZ);
	ms += STOCK_FPGA_ARM_SETTLE_MS + CFG_XACT * a2k_spi_ms(8, SPI_HZ);
	ms += 3 * a2k_spi_ms(3 + 2, SPI_HZ);
	return ms + 2 * 3 * a2k_spi_ms(6 + 2 * PAIRS, SPI_HZ);
}

const struct acq_backend acq_stock = {
	.capture = stock_capture, .sample_s = stock_sample_s, .worst_ms = stock_worst_ms,
};
