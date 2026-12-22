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
#include "a2k/dsp/dig_decode.h"
#include "a2k/dsp/ring_reduce.h"

LOG_MODULE_DECLARE(scope_acq, LOG_LEVEL_INF);

/* Per-capture even/odd balance: the calibrated B trim (gain, offset) plus the offset that puts this record's means
 * together. A record is accepted when its offset is within IL_MAX_DIFF of the calibrated one. */
#define IL_FRAC_BITS A2K_ADC_FRAC
#define IL_MAX_DIFF  (16 << IL_FRAC_BITS)

static void il_take(struct il_state *st, const struct a2k_adc_b *cal, int32_t diff)
{
	if (diff > cal->add - IL_MAX_DIFF && diff < cal->add + IL_MAX_DIFF) {
		st->bal = diff;
		st->valid = true;
	}
}

void il_balance_apply(uint8_t *d, size_t n, uint16_t start, unsigned int corr, struct il_state *st, const struct a2k_adc_b *cal)
{
	int64_t sum[2] = { 0, 0 };
	uint32_t cnt[2] = { 0, 0 };
	bool clipped = false;

	for (size_t i = 0; i < n; i++) {
		const unsigned int par = (start + i) & 1;

		sum[par] += d[i];
		cnt[par]++;
		clipped |= d[i] == 0 || d[i] == 255;
	}
	if (!clipped && cnt[0] && cnt[1]) {
		il_take(st, cal, a2k_adc_b_balance(cal->g_q15, sum[corr ^ 1], cnt[corr ^ 1], sum[corr], cnt[corr]));
	}
	const struct a2k_adc_b t = { cal->g_q15, st->valid ? st->bal : cal->add };

	for (size_t i = 0; i < n; i++) {
		if (((start + i) & 1) == corr) {
			d[i] = a2k_adc_b_apply(&t, d[i]);
		}
	}
}

/* End of a streamed record: the balance of the parity sums, as il_balance_apply (corr = 1). */
void acq_il_acc_finish(const struct a2k_il_acc *a, struct il_state *st, const struct a2k_adc_b *cal)
{
	if (!a->clipped && a->cnt[0] && a->cnt[1]) {
		il_take(st, cal, a2k_adc_b_balance(cal->g_q15, a->sum[0], a->cnt[0], a->sum[1], a->cnt[1]));
	}
}

/* MINMAX ring: (min, max) per window. Order each pair so the line from the previous pair's last value is shortest. */
void acq_minmax_order(uint8_t *s, size_t n)
{
	int prev = (s[0] + s[1]) / 2;

	for (size_t i = 0; i + 1 < n; i += 2) {
		if (abs(prev - s[i]) > abs(prev - s[i + 1])) {
			uint8_t t = s[i];

			s[i] = s[i + 1];
			s[i + 1] = t;
		}
		prev = s[i + 1];
	}
}

void aw2_chunk(uint8_t *t, size_t n, void *ctx)
{
	struct aw2_stream *s = ctx;

	if (s->acc_on) {
		a2k_il_acc_add(&s->acc, t, n, s->idx);
	}
	for (size_t i = 0; i < n; i++) {
		if (s->odd_on && ((s->idx + i) & 1)) {
			t[i] = a2k_adc_b_apply(&s->odd, t[i]);
		} else if (s->mm_on) {
			/* the extreme comes from whichever ADC reads further out: the other ADC's equivalent is the true one */
			const uint8_t b = a2k_adc_b_apply(&s->odd, t[i]);

			t[i] = ((s->idx + i) & 1) ? MIN(t[i], b) : MAX(t[i], b);
		}
	}
	a2k_reduce_feed(&s->red, t, n);
	s->idx = (s->idx + n) % s->depth;
}

struct dig_streams {
	struct a2k_dig_stream ds[2];
	unsigned int n;
};

static void dig_feed(uint8_t *c, size_t n, void *ctx)
{
	struct dig_streams *d = ctx;

	for (unsigned int i = 0; i < d->n; i++) {
		a2k_dig_stream_feed(&d->ds[i], c, n);
	}
}

int acq_dig_thresholds(struct scope_frame *f, struct fpga_trigger *t, struct dig_th *th)
{
	struct scope_cfg cfg;
	int lo_mv, hi_mv;
	uint8_t lo, hi;

	scope_cfg_get(&cfg);
	scope_dig_mv(&cfg, &lo_mv, &hi_mv);
	if (scope_acq_level_from_volts((float)lo_mv / 1000.0f, &lo) || scope_acq_level_from_volts((float)hi_mv / 1000.0f, &hi) || hi <= lo) {
		return -ERANGE;
	}
	t->level = f->level = (uint8_t)((lo + hi) / 2u);
	t->hyst = (uint8_t)MAX((hi - lo) / 2u, 1u);
	*th = (struct dig_th){ .hi = hi, .lo = lo };
	return 0;
}

/* Digital words -> one level per column. dst2 set: dual words (one sample per clock, CH1 -> dst, CH2 -> dst2), else single (2 samples per clock). */
int aw2_capture_dig(struct scope_frame *f, uint8_t *dst, uint8_t *dst2, uint16_t oldest, unsigned tw, unsigned lw, uint16_t depth, uint8_t decim, uint8_t *chunk,
			   uint8_t hi, uint8_t lo)
{
	const uint64_t need = (uint64_t)SCOPE_ACQ_TRIG_INDEX << decim;   /* samples before the trigger the first column needs */
	const bool dual = dst2 != NULL;
	unsigned first = tw;
	uint64_t acc = 0;
	int rc = 0;

	a2k_dig_set_format(fpga_has_digcap());

	/* pass 1: backwards from the trigger word until the left edge of the screen is covered */
	while (rc == 0 && first > lw && acc < need) {
		const size_t end = 2u * first;
		size_t n = (size_t)(((oldest + end - 1) & (FPGA_MAX_BURST - 1)) + 1);   /* bytes back to the page start */

		n = MIN(n, end - 2u * lw);
		rc = fpga_ring_read((uint16_t)((oldest + end - n) % depth), chunk, n);
		for (size_t i = n; rc == 0 && i >= 2 && acc < need; i -= 2) {
			acc += a2k_dig_word_samples(&chunk[i - 2]) / (dual ? 2u : 1u);
			first--;
		}
	}
	struct dig_streams d = { .n = dual ? 2u : 1u };

	for (unsigned int i = 0; i < d.n; i++) {
		uint8_t *const out = i ? dst2 : dst;

		if (dual) {   /* CH1 / CH2: the symbol bit of the ring slice each is on */
			a2k_dig_stream_init_dual(&d.ds[i], out, FPGA_CAPTURE_DEPTH, SCOPE_ACQ_TRIG_INDEX, decim, hi, lo, A2K_ZERO_CODE, decim >= 1,
						 -(int64_t)acc, i ? AW2_DUAL_CH1_PAR ^ 1u : AW2_DUAL_CH1_PAR);
		} else {
			a2k_dig_stream_init(&d.ds[i], out, FPGA_CAPTURE_DEPTH, SCOPE_ACQ_TRIG_INDEX, decim, hi, lo, A2K_ZERO_CODE, decim >= 1, -(int64_t)acc);
		}
	}
	/* pass 2: forward from that word to the newest */
	rc = rc ?: fpga_ring_stream((uint16_t)((oldest + 2u * first) % depth), (size_t)depth - 2u * first, chunk, dig_feed, &d);
	for (unsigned int i = 0; i < d.n; i++) {
		a2k_dig_stream_end(&d.ds[i]);
		if (rc == 0 && decim >= 1) {
			acq_minmax_order(i ? dst2 : dst, FPGA_CAPTURE_DEPTH);
		}
	}
	return rc;
}

/* :WAV:MODE RAW hand-off: the acq thread streams one capture's ring, chunk by chunk, to the requester's thread. */
#define RING_CHUNK_MS 125   /* consumer emits one 256 B chunk: <= TX_STALL_MS (100) of scpi_port.c, x 1.25 */
static struct {
	atomic_t req;           /* 1: a capture started after .after is wanted */
	uint32_t after;
	const uint8_t *buf;
	size_t n;
	uint16_t depth;
	unsigned int first_par;   /* ring address parity of the first byte streamed: 0 = ADC A, 1 = ADC B */
	bool end, abort;
	bool dig;
	struct k_sem ready, done;
} s_ring;

static void ring_chunk(uint8_t *t, size_t n, void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_ring.abort) {
		return;
	}
	s_ring.buf = t;
	s_ring.n = n;
	k_sem_give(&s_ring.ready);
	if (k_sem_take(&s_ring.done, K_MSEC(RING_CHUNK_MS)) != 0) {
		s_ring.abort = true;
		LOG_WRN("scope_acq: ring consumer stalled");
	}
}

void acq_ring_init(void)
{
	k_sem_init(&s_ring.ready, 0, 1);
	k_sem_init(&s_ring.done, 0, 1);
}

bool acq_ring_wanted(const struct scope_frame *f)
{
	return atomic_get(&s_ring.req) && f->start > s_ring.after;
}

bool acq_ring_pending(void)
{
	return atomic_get(&s_ring.req) != 0;
}

/* The ring goes out as the ADC wrote it (no cal gain, ADC B trim or invert), in time order from `oldest`. */
void acq_ring_serve(uint16_t oldest, uint16_t depth, bool dig, uint8_t *chunk)
{
	s_ring.depth = depth;
	s_ring.first_par = oldest & 1u;
	s_ring.dig = dig;
	s_ring.end = s_ring.abort = false;
	(void)fpga_ring_stream(oldest, depth, chunk, ring_chunk, NULL);
	s_ring.end = true;
	k_sem_give(&s_ring.ready);
	atomic_set(&s_ring.req, 0);
}

struct il_state acq_il[2][10];   /* slice B (odd ring bytes) follows slice A; the balance is MCU-only */

void acq_dual_chunk(uint8_t *t, size_t n, void *ctx)
{
	struct dual_stream *d = ctx;

	for (size_t i = 0; i + 1 < n; i += 2) {
		t[i + AW2_DUAL_CH1_PAR] = a2k_adc_b_apply(&d->b1, t[i + AW2_DUAL_CH1_PAR]);
	}
	a2k_reduce_feed_stride(&d->red[0], t, n / 2, 2);
	a2k_reduce_feed_stride(&d->red[1], t + 1, n / 2, 2);
}

unsigned int scope_acq_ring_first_par(void)
{
	return s_ring.first_par;
}

int scope_acq_ring(scope_ring_fn fn, void *ctx)
{
	if (!acq_be || acq_be != &acq_aw2 || fpga_ring_depth() <= FPGA_CAPTURE_DEPTH || scope_acq_get_timebase() >= A2K_TB_AW2_ROLL) {
		return -ENOTSUP;   /* roll points never fill the ring */
	}
	(void)acq_pos_wait(acq_be);   /* the capture below begins after a position settle */
	k_sem_reset(&s_ring.ready);
	k_sem_reset(&s_ring.done);
	/* a capture whose plan ran before req was set (small pre-trigger fill) must not be served: after stays out of reach until req is up */
	s_ring.after = UINT32_MAX;
	atomic_set(&s_ring.req, 1);
	s_ring.after = (uint32_t)atomic_get(&acq_started);

	const int64_t limit_ms = acq_fresh_limit_ms(acq_be);
	int64_t t_ms = limit_ms;
	int n_chunks = 0;

	while (true) {
		k_sem_give(&acq_go);
		if (k_sem_take(&s_ring.ready, K_MSEC(MIN(t_ms, (int64_t)WAIT_POLL_MS))) != 0) {
			t_ms -= WAIT_POLL_MS;
			if (t_ms <= 0 || !scope_acq_running()) {
				atomic_set(&s_ring.req, 0);
				LOG_WRN("scope_acq: no ring capture in %lld ms (limit %lld ms)", limit_ms - t_ms, limit_ms);
				return n_chunks ? -EIO : -ETIMEDOUT;
			}
			continue;
		}
		if (s_ring.end) {
			break;
		}
		fn(s_ring.buf, s_ring.n, ctx);
		n_chunks++;
		t_ms = RING_CHUNK_MS;
		k_sem_give(&s_ring.done);
	}
	return s_ring.abort ? -EIO : s_ring.depth;
}
