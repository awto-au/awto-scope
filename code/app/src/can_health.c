/* CAN bus health and auto-find (awto-2000#391): analysis of the snapshot RAM on top of the can_mode driver. */
#include "can_mode.h"
#include "can_priv.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "a2k_board/fpga.h"
#include "scope_cfg.h"

/* ---- bus health ---- */

#define s_dom  (cm_mem->dom)
#define s_snap (cm_mem->snap)

/* Arm the snapshot at 2^div bus clocks per sample; trigger on a dominant edge or at once; false on timeout. */
__noinline static bool snap_take(unsigned int div, bool force)
{
	uint8_t st = 0, wp[2];
	const int64_t t0 = k_uptime_get();

	cm_wr8(R_SNAPDIV, div);
	cm_wr8(R_CMD, CMD_ARM);
	k_msleep(2);   /* let the pre-trigger samples fill first */
	if (force) {
		cm_wr8(R_CMD, CMD_FORCE);
	}
	while (!(st & ST_SNAP_DONE)) {
		if (k_uptime_get() - t0 > SNAP_WAIT_MS || cm_rd(RD, &st, 1)) {
			return false;
		}
		k_msleep(1);
	}
	if (cm_rd(RD + 0x0C, wp, 2)) {
		return false;
	}
	const unsigned int start = (wp[0] | wp[1] << 8) & (SNAP_N - 1);

	for (unsigned int i = 0; i < SNAP_N * 2 / 256; i++) {   /* ring order -> time order, 256 B bursts */
		uint8_t b[256];

		if (cm_rd(SNAP_MEM + i * 256, b, sizeof(b))) {
			return false;
		}
		for (unsigned int j = 0; j < 128; j++) {
			const unsigned int t = (i * 128 + j + SNAP_N - start) & (SNAP_N - 1);

			s_snap[2 * t] = b[2 * j];
			s_snap[2 * t + 1] = b[2 * j + 1];
		}
	}
	return true;
}

static int sa(unsigned int i) { return cm_raw_to_mv(0, s_snap[2 * i + 1]); }   /* CAN-H / CH1 line */
static int sb(unsigned int i) { return cm_raw_to_mv(1, s_snap[2 * i]); }       /* CAN-L / CH2 line */
static int ss(unsigned int i) { return cm_sig_mv(s_snap[2 * i + 1], s_snap[2 * i]); }

static void classify(bool *dom)
{
	bool d = false;

	for (unsigned int i = 0; i < SNAP_N; i++) {
		const int v = ss(i);

		if (!cm_pol) {
			d = v > cm_hi_mv ? true : v < cm_lo_mv ? false : d;
		} else {
			d = v < cm_lo_mv ? true : v > cm_hi_mv ? false : d;
		}
		dom[i] = d;
	}
}

struct acc { int64_t sum; int32_t min, max; uint32_t n; };

static void acc_add(struct acc *a, int v)
{
	a->sum += v;
	a->min = a->n ? MIN(a->min, v) : v;
	a->max = a->n ? MAX(a->max, v) : v;
	a->n++;
}

static void acc_out(const struct acc *a, int32_t o[3])
{
	o[0] = a->min;
	o[1] = a->n ? (int32_t)(a->sum / a->n) : 0;
	o[2] = a->max;
}

/* First sample index in [from, to) where v crosses mv going the way of dir (+1 up, -1 down); -1 if none. */
static int cross(int (*f)(unsigned int), unsigned int from, unsigned int to, int mv, int dir)
{
	for (unsigned int i = from + 1; i < to; i++) {
		if (dir > 0 ? (f(i - 1) < mv && f(i) >= mv) : (f(i - 1) > mv && f(i) <= mv)) {
			return i;
		}
	}
	return -1;
}

static void add_chk(struct can_health *h, const char *n, int32_t v, int32_t lo, int32_t hi)
{
	if (h->nchk < CAN_NCHK) {
		h->chk[h->nchk++] = (struct can_check){ n, v, lo, hi, (v >= lo && v <= hi) ? 1 : 2 };
	}
}

/* Min pulse of the classified signal, in samples (edge-to-edge runs inside the window), 0 if fewer than two edges. */
static unsigned int min_run(const bool *dom)
{
	unsigned int best = 0, start = 0;
	bool first = true;

	for (unsigned int i = 1; i < SNAP_N; i++) {
		if (dom[i] != dom[i - 1]) {
			if (!first && (best == 0 || i - start < best)) {
				best = i - start;
			}
			first = false;
			start = i;
		}
	}
	return best;
}

/* Limits: TI SN65HVD230 datasheet SLOS346O, listed in docs/hantek/fpga-can.md. */
static void health_checks(struct can_health *h, bool dif, bool lline)
{
	if (!lline) {
		add_chk(h, "CANH rec 2.0..3.0V", h->h_rec[1], 2000, 3000);
		add_chk(h, "CANH dom >=2.45V", h->h_dom[1], 2450, INT32_MAX);
	}
	if (dif || lline) {
		add_chk(h, "CANL rec 2.0..3.0V", (dif ? h->l_rec : h->h_rec)[1], 2000, 3000);
		add_chk(h, "CANL dom 0.5..1.25V", (dif ? h->l_dom : h->h_dom)[1], 500, 1250);
	}
	if (dif) {
		add_chk(h, "Vdiff rec <=0.5V", h->vd_rec, INT32_MIN, 500);
		add_chk(h, "Vdiff dom 1.5..3.0V", h->vd_dom, 1500, 3000);
		const int32_t cmn = MIN(MIN(h->h_rec[0], h->l_rec[0]), MIN(h->h_dom[0], h->l_dom[0]));
		const int32_t cmx = MAX(MAX(h->h_rec[2], h->l_rec[2]), MAX(h->h_dom[2], h->l_dom[2]));

		add_chk(h, "CM -2..7V", cmn < -2000 ? cmn : cmx, -2000, 7000);   /* worse end of the lines' range */
	}
}

static void health_edges(struct can_health *h, const bool *dom, unsigned int e, bool dif)
{
	/* Edges: rise at the trigger, the first fall after it, skew H vs L, overshoot / undershoot past the settled dominant level. */
	const int hi = dif ? h->vd_dom : h->h_dom[1], lo = dif ? h->vd_rec : h->h_rec[1], sw = hi - lo, dir = sw > 0 ? 1 : -1;
	const int l10 = lo + sw / 10, l90 = lo + sw * 9 / 10;
	int t10 = cross(ss, e - 8, e + 120, l10, dir), t90 = cross(ss, e - 8, e + 120, l90, dir);

	h->rise_ns = t10 >= 0 && t90 >= 0 ? (t90 - t10) * 16 : -1;
	for (unsigned int i = e + 4; i < SNAP_N; i++) {
		if (!dom[i] && dom[i - 1]) {
			t90 = cross(ss, i - 12, i + 40, l90, -dir);
			t10 = cross(ss, i - 12, i + 40, l10, -dir);
			h->fall_ns = t10 >= 0 && t90 >= 0 ? (t10 - t90) * 16 : -1;
			break;
		}
	}
	int pk = h->h_dom[1], tr = h->l_dom[1];

	for (unsigned int i = e; i < MIN(e + 120, SNAP_N); i++) {
		pk = h->h_dom[1] > h->h_rec[1] ? MAX(pk, sa(i)) : MIN(pk, sa(i));
		tr = h->l_dom[1] < h->l_rec[1] ? MIN(tr, sb(i)) : MAX(tr, sb(i));
	}
	h->over_h_mv = abs(pk - h->h_dom[1]);
	if (dif) {   /* CAN-H rising vs CAN-L falling through their own midpoints */
		const int th = cross(sa, e - 8, e + 120, (h->h_rec[1] + h->h_dom[1]) / 2, h->h_dom[1] > h->h_rec[1] ? 1 : -1);
		const int tl = cross(sb, e - 8, e + 120, (h->l_rec[1] + h->l_dom[1]) / 2, h->l_dom[1] > h->l_rec[1] ? 1 : -1);

		h->skew_ns = th >= 0 && tl >= 0 ? (tl - th) * 16 : -1;
		h->under_l_mv = abs(tr - h->l_dom[1]);
	}
}

/* cm_io held and the mode open: the snapshot lives in the arena only until close, which needs cm_io. */
static int health_locked(struct can_health *h)
{
	bool *const dom = cm_mem->dom;
	struct acc hr = { 0 }, hd = { 0 }, lr = { 0 }, ld = { 0 }, vr = { 0 }, vd = { 0 }, cr = { 0 }, cd = { 0 };
	const bool dif = cm_input == CAN_IN_DIFF, lline = cm_input == CAN_IN_CH2;
	unsigned int e = 0;

	/* One snapshot: 128 samples before the first dominant edge, 384 after. */
	const bool got = snap_take(0, false);

	if (!got) {
		return h->rc = -ENODATA;
	}
	classify(dom);
	h->bit_ns = cm_locked ? 1000 << cm_rate : -1;   /* the locked standard rate, not a measured edge spacing */
	for (unsigned int i = 2; i < SNAP_N - 2; i++) {
		if (dom[i - 2] != dom[i] || dom[i - 1] != dom[i] || dom[i + 1] != dom[i] || dom[i + 2] != dom[i]) {
			continue;   /* settled samples only: no edge within two samples */
		}
		const int a = sa(i), b = sb(i);

		acc_add(dom[i] ? &hd : &hr, lline ? b : a);
		if (dif) {
			acc_add(dom[i] ? &ld : &lr, b);
			acc_add(dom[i] ? &vd : &vr, a - b);
			acc_add(dom[i] ? &cd : &cr, (a + b) / 2);
		}
	}
	for (unsigned int i = SNAP_PRE - 8; i < SNAP_N && !e; i++) {
		e = dom[i] && !dom[i - 1] ? i : 0;
	}
	if (!hd.n || !hr.n || !e) {
		return h->rc = -ENODATA;
	}
	acc_out(&hr, h->h_rec); acc_out(&hd, h->h_dom);
	acc_out(&lr, h->l_rec); acc_out(&ld, h->l_dom);
	h->vd_rec = vr.n ? vr.sum / vr.n : 0; h->vd_dom = vd.n ? vd.sum / vd.n : 0;
	h->cm_rec = cr.n ? cr.sum / cr.n : 0; h->cm_dom = cd.n ? cd.sum / cd.n : 0;

	health_checks(h, dif, lline);
	health_edges(h, dom, e, dif);
	return 0;
}

int can_health(struct can_health *h)
{
	int rc;

	memset(h, 0, sizeof(*h));
	h->input = cm_input;
	h->rise_ns = h->fall_ns = h->skew_ns = h->over_h_mv = h->under_l_mv = h->bit_ns = -1;
	k_mutex_lock(&cm_io, K_FOREVER);
	rc = cm_open ? health_locked(h) : (h->rc = -ENODEV);
	k_mutex_unlock(&cm_io);
	return rc;
}

/* ---- auto-find ---- */

static int rate_from_ns(int bit_ns)
{
	return bit_ns < 1400 ? 0 : bit_ns < 2800 ? 1 : bit_ns < 5600 ? 2 : 3;   /* nearest standard bit time, geometric midpoints */
}

static bool wait_good(unsigned int ms)
{
	const int64_t t0 = k_uptime_get();
	const uint32_t ok0 = cm_ok;

	while (k_uptime_get() - t0 < ms) {
		cm_poll_once();   /* the worker cannot take cm_io while a search holds it */
		k_msleep(10);
		if (cm_ok != ok0) {
			return true;
		}
	}
	return false;
}

/* Codes seen by each ADC in one snapshot. */
struct span {
	int lo_a, hi_a, lo_b, hi_b;
};

/* Widen the range until nothing clips; the span stays empty (lo > hi) when no snapshot came. */
static void find_span(struct span *s)
{
	static const unsigned int vd[] = { 1000, 2000, 5000 };

	for (unsigned int k = 0; k < ARRAY_SIZE(vd); k++) {
		cm_mv_div = vd[k];
		cm_afe_setup();
		*s = (struct span){ 255, 0, 255, 0 };
		if (!snap_take(8, true)) {
			break;
		}
		for (unsigned int i = 0; i < SNAP_N; i++) {
			s->lo_a = MIN(s->lo_a, s_snap[2 * i + 1]); s->hi_a = MAX(s->hi_a, s_snap[2 * i + 1]);
			s->lo_b = MIN(s->lo_b, s_snap[2 * i]); s->hi_b = MAX(s->hi_b, s_snap[2 * i]);
		}
		if (!(s->lo_a == 0 || s->hi_a == 255 || s->lo_b == 0 || s->hi_b == 255)) {
			break;
		}
	}
}

/* One input / polarity: thresholds from the span, the rate from the shortest pulse (*rate, -1 if none), then wait for a good frame. */
static int find_try(const struct span *s, unsigned int in, unsigned int pol, int *rate)
{
	int rc = -ENOMSG;

	cm_input = in;
	cm_pol = pol;
	const int lo = in == CAN_IN_DIFF ? cm_raw_to_mv(0, s->lo_a) - cm_raw_to_mv(1, s->hi_b) : in == CAN_IN_CH1 ? cm_raw_to_mv(0, s->lo_a) : cm_raw_to_mv(1, s->lo_b);
	const int hi = in == CAN_IN_DIFF ? cm_raw_to_mv(0, s->hi_a) - cm_raw_to_mv(1, s->lo_b) : in == CAN_IN_CH1 ? cm_raw_to_mv(0, s->hi_a) : cm_raw_to_mv(1, s->hi_b);
	const int mid = (lo + hi) / 2, dl = MAX((hi - lo) / 10, 40);

	cm_hi_mv = mid + dl;   /* midway between the two levels seen, a tenth of the swing either side */
	cm_lo_mv = mid - dl;
	*rate = -1;
	cm_rate = 0;
	cm_apply_cfg();
	for (unsigned int div = 2; div < 8 && *rate < 0; div++) {
		if (snap_take(div, false)) {
			classify(s_dom);
			const unsigned int r = min_run(s_dom);

			if (r >= 4 && r <= 40) {
				*rate = rate_from_ns(r * (16 << div));
			}
		}
	}
	for (unsigned int r = 0; r < 4 && rc; r++) {   /* estimated rate first, else every rate */
		cm_rate = *rate >= 0 ? *rate : r;
		cm_apply_cfg();
		if (wait_good(FIND_WAIT_MS)) {
			rc = 0;
		}
		if (*rate >= 0) {
			break;
		}
	}
	return rc;
}

int can_find(char *msg, size_t n)
{
	struct span s;
	int rate = -1, rc = -ENODATA;
	static const uint8_t cand[][2] = { { CAN_IN_DIFF, 0 }, { CAN_IN_DIFF, 1 }, { CAN_IN_CH1, 0 }, { CAN_IN_CH1, 1 },
					   { CAN_IN_CH2, 0 }, { CAN_IN_CH2, 1 } };

	k_mutex_lock(&cm_io, K_FOREVER);
	if (!cm_open) {
		k_mutex_unlock(&cm_io);
		snprintf(msg, n, "not open");
		return -ENODEV;
	}
	const uint8_t sel = cm_rate_sel;

	cm_rate_sel = 0;   /* stop the background rate scan while searching */
	find_span(&s);
	/* activity = a swing of at least 3 codes (about 120 mV at 1 V/div) */
	const bool act_a = s.hi_a - s.lo_a >= 3, act_b = s.hi_b - s.lo_b >= 3;

	if (!act_a && !act_b) {
		snprintf(msg, n, "no CAN-like signal: idle %d / %d mV", cm_raw_to_mv(0, (s.lo_a + s.hi_a) / 2),
			 cm_raw_to_mv(1, (s.lo_b + s.hi_b) / 2));
		goto done;
	}
	rc = -ENOMSG;
	for (unsigned int c = 0; c < ARRAY_SIZE(cand) && rc; c++) {
		if ((cand[c][0] == CAN_IN_DIFF && !(act_a && act_b)) || (cand[c][0] == CAN_IN_CH1 && !act_a) ||
		    (cand[c][0] == CAN_IN_CH2 && !act_b)) {
			continue;
		}
		rc = find_try(&s, cand[c][0], cand[c][1], &rate);
	}
	if (rc) {
		snprintf(msg, n, "no frames: CH1 %d..%d CH2 %d..%d mV, rate %d",
			 cm_raw_to_mv(0, s.lo_a), cm_raw_to_mv(0, s.hi_a), cm_raw_to_mv(1, s.lo_b), cm_raw_to_mv(1, s.hi_b), rate);
		cm_input = CAN_IN_CH1; cm_pol = 0; cm_mv_div = CAN_VDIV_MV; cm_afe_setup(); cm_default_thr(); cm_apply_cfg();
	} else {
		static const char *const in[] = { "diff CH1-CH2", "CH1", "CH2" };
		static const char *const rt[] = { "1M", "500k", "250k", "125k" };

		snprintf(msg, n, "found %s%s %s %u mV/div thr %d/%d", in[cm_input], cm_pol ? " inverted" : "", rt[cm_rate],
			 cm_mv_div, cm_lo_mv, cm_hi_mv);
	}
done:
	k_mutex_unlock(&cm_io);
	cm_rate_sel = sel;
	return rc;
}
