/* CAN decoder mode (awto-2000#391): driver for fpga/hantek/rtl/can (docs/hantek/fpga-can.md). */
#include "can_mode.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#include "a2k_board/fpga.h"
#include "a2k_board/fpga_can.h"
#include "scope_acq.h"
#include "scope_cfg.h"

#define RD       0x1F00u
#define R_CMD    0x2000u
#define R_CFG    0x2001u
#define R_RATE   0x2002u
#define R_THI    0x2004u
#define R_TLO    0x2006u
#define R_SNAPDIV 0x2008u
#define R_AWGLAST 0x2010u
#define R_AWGDIV 0x2012u
#define AWG_MEM  0x6000u
#define SNAP_MEM 0x4000u
#define SNAP_N   512u
#define SNAP_PRE 128u
#define CMD_CLR  BIT(0)
#define CMD_TS   BIT(1)
#define CMD_ARM  BIT(2)
#define CMD_FORCE BIT(3)
#define CMD_AWG_GO BIT(4)
#define CMD_AWG_STOP BIT(5)
#define CFG_DIFF BIT(0)
#define CFG_CH2  BIT(1)
#define CFG_INV  BIT(2)
#define CFG_EN   BIT(3)
#define ST_NONEMPTY BIT(2)
#define ST_SNAP_DONE BIT(5)
#define BUS_HZ   62500000u
#define POLL_MS  2          /* FIFO holds 128 records; the shortest frame (47 bits at 1 Mbit/s) is 47 us, so 6 ms of back-to-back frames fill it: 2 ms poll */
#define RING_N   32
#define RATE_DWELL_MS 250   /* auto-rate: time per rate before trying the next; bus traffic period is unknown */
#define FIND_WAIT_MS  700   /* find: wait per attempt for a good frame */
#define SNAP_WAIT_MS  500   /* wait for a dominant edge to trigger a snapshot */
#define TS_SYNC_MS    1000  /* 24-bit us timestamp wraps every 16.7 s: sample it at least this often */
#define MV_CENTRE     2500  /* recessive level: ISO 11898-2 nominal, used as the display centre */

static K_MUTEX_DEFINE(s_io);
static K_MUTEX_DEFINE(s_rlock);
static K_THREAD_STACK_DEFINE(s_stack, 1536);
static struct k_thread s_thread;
static bool s_thread_up;

static bool s_open, s_hold, s_was_running, s_locked;
static uint8_t s_input = CAN_IN_CH1, s_rate_sel = CAN_RATE_AUTO, s_rate, s_pol;
static int s_hi_mv = 2950, s_lo_mv = 2750;   /* Schmitt thresholds in volts of the decoded signal (mV) */
static unsigned int s_mv_div = CAN_VDIV_MV;
static int s_vpos[2];
static float s_mv_code[2];
static uint16_t s_gain[2];

static struct a2k_can_frame s_ring[RING_N];
static uint32_t s_total, s_stream, s_ts_hi, s_ts_last, s_ok, s_err, s_fdrop, s_lost;
static int64_t s_rate_ms, s_good_ms, s_ts_ms;

static int rd(uint16_t a, void *b, size_t n) { return fpga_read(a, b, n); }

static int wr8(uint16_t a, uint8_t v) { return fpga_write(a, &v, 1); }

static int wr16(uint16_t a, uint16_t v)
{
	const uint8_t b[2] = { v, v >> 8 };

	return fpga_write(a, b, 2);
}

/* ---- volts <-> codes ---- */

__noinline static int raw_to_mv(unsigned int ch, int code)
{
	return (int)((a2k_cal_fwd(s_gain[ch], code) - A2K_ZERO_CODE - s_vpos[ch]) * s_mv_code[ch]);
}

__noinline static int mv_to_raw(unsigned int ch, int mv)
{
	return a2k_cal_inv(s_gain[ch], (int)(A2K_ZERO_CODE + s_vpos[ch] + mv / s_mv_code[ch]));
}

/* The decoded signal in mV from a raw (A, B) pair, per input. */
static int sig_mv(uint8_t a, uint8_t b)
{
	return s_input == CAN_IN_DIFF ? raw_to_mv(0, a) - raw_to_mv(1, b) : raw_to_mv(s_input == CAN_IN_CH2, s_input == CAN_IN_CH2 ? b : a);
}

__noinline static int apply_cfg(void)
{
	uint8_t cfg = (s_input == CAN_IN_DIFF ? CFG_DIFF : 0) | (s_input == CAN_IN_CH2 ? CFG_CH2 : 0) | (s_pol ? CFG_INV : 0) | CFG_EN;
	/* dominant = signal above hi (pol 0) or below lo (pol 1) */
	int hi, lo;

	if (s_input == CAN_IN_DIFF) {
		const int k = (int)(s_mv_code[0] * s_gain[0] / 32768.0f);   /* mV per raw code, gain Q15 */

		hi = s_hi_mv / k;
		lo = s_lo_mv / k;
	} else {
		const unsigned int ch = s_input == CAN_IN_CH2;

		hi = mv_to_raw(ch, s_hi_mv);   /* single line: the gateware compares the raw code */
		lo = mv_to_raw(ch, s_lo_mv);
	}
	int rc = wr8(R_CFG, cfg & ~CFG_EN);

	rc = rc ?: wr16(R_THI, hi & 0x1FF);
	rc = rc ?: wr16(R_TLO, lo & 0x1FF);
	rc = rc ?: wr8(R_RATE, s_rate);
	rc = rc ?: wr8(R_CMD, CMD_CLR);
	return rc ?: wr8(R_CFG, cfg);
}

/* Default thresholds of the input and polarity: ISO 11898-2 receiver 0.5 / 0.9 V; single wire at 2.5 V +- half of those. */
__noinline static void default_thr(void)
{
	if (s_input == CAN_IN_DIFF) {
		s_hi_mv = s_pol ? -500 : 900;
		s_lo_mv = s_pol ? -900 : 500;
	} else if ((s_input == CAN_IN_CH1) != (s_pol != 0)) {   /* CAN-H like: dominant above */
		s_hi_mv = MV_CENTRE + 450;
		s_lo_mv = MV_CENTRE + 250;
	} else {
		s_hi_mv = MV_CENTRE - 250;
		s_lo_mv = MV_CENTRE - 450;
	}
}

__noinline static int afe_setup(void)
{
	const struct fpga_afe afe = { .mv_per_div = s_mv_div, .dc = true };
	int rc = 0;

	for (unsigned int ch = 0; ch < 2 && !rc; ch++) {
		rc = fpga_afe_apply(ch, &afe);
		s_mv_code[ch] = a2k_volts_per_code(s_mv_div) * 1000.0f;
		s_vpos[ch] = -(int)(MV_CENTRE / s_mv_code[ch] + 0.5f);
		uint16_t w;

		if (!rc && scope_acq_vpos_word(ch, s_vpos[ch], s_mv_div, false, &w)) {
			rc = fpga_offset_set(ch, w);
		} else {
			s_vpos[ch] = 0;   /* no offset cal word: the data stays about 0 V */
		}
		s_gain[ch] = scope_acq_gain_ch(ch);
	}
	k_msleep(FPGA_OFFSET_SETTLE_MS);
	return rc;
}

/* ---- frames ---- */

__noinline static void push(const uint8_t *rec)
{
	struct a2k_can_frame f;

	if (!a2k_can_parse(rec, &f)) {
		return;
	}
	if (f.ts_us < s_ts_last) {
		s_ts_hi += 1u << 24;   /* 24-bit wrap, seen at least every TS_SYNC_MS */
	}
	s_ts_last = f.ts_us;
	f.ts_us += s_ts_hi;
	s_ok += f.ok;
	s_err += !f.ok;
	if (f.ok) {
		s_locked = true;
		s_good_ms = k_uptime_get();
	}
	k_mutex_lock(&s_rlock, K_FOREVER);
	s_ring[(s_total + 1) % RING_N] = f;
	s_total++;
	k_mutex_unlock(&s_rlock);
}

__noinline static void ts_sync(int64_t now)
{
	uint8_t b[3];

	if (!wr8(R_CMD, CMD_TS) && !rd(RD + 0x0F, b, 3)) {
		const uint32_t t = b[0] | b[1] << 8 | b[2] << 16;

		if (t < s_ts_last) {
			s_ts_hi += 1u << 24;
		}
		s_ts_last = t;
	}
	s_ts_ms = now;
}

__noinline static void poll_once(void)
{
	uint8_t st[14], rec[A2K_CAN_REC_BYTES];
	const int64_t now = k_uptime_get();

	if (rd(RD, st, sizeof(st))) {
		return;
	}
	s_fdrop = st[0x0A] | st[0x0B] << 8;
	for (unsigned int n = st[1]; n && !rd(RD + 0x20, rec, sizeof(rec)); n--) {
		push(rec);
	}
	if (now - s_ts_ms >= TS_SYNC_MS) {
		ts_sync(now);
	}
	if (s_rate_sel == CAN_RATE_AUTO) {   /* scan until a good frame; rescan after a quiet spell */
		if (s_locked && now - s_good_ms > 4LL * RATE_DWELL_MS) {
			s_locked = false;
		}
		if (!s_locked && now - s_rate_ms >= RATE_DWELL_MS) {
			s_rate = (s_rate + 1) & 3;
			s_rate_ms = now;
			apply_cfg();
		}
	}
}

static void worker(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	for (;;) {
		k_msleep(POLL_MS);
		if (s_open && k_mutex_lock(&s_io, K_NO_WAIT) == 0) {
			poll_once();
			k_mutex_unlock(&s_io);
		}
	}
}

bool can_frame_at(unsigned int idx, struct a2k_can_frame *f)
{
	if (idx >= MIN(s_total, RING_N)) {
		return false;
	}
	k_mutex_lock(&s_rlock, K_FOREVER);
	*f = s_ring[(s_total - idx) % RING_N];
	k_mutex_unlock(&s_rlock);
	return true;
}

bool can_frame_next(struct a2k_can_frame *f)
{
	if (s_total - s_stream > RING_N) {
		s_lost += s_total - s_stream - RING_N;
		s_stream = s_total - RING_N;
	}
	if (s_stream == s_total) {
		return false;
	}
	k_mutex_lock(&s_rlock, K_FOREVER);
	*f = s_ring[(++s_stream) % RING_N];
	k_mutex_unlock(&s_rlock);
	return true;
}

size_t can_frame_line(char *buf, size_t n, const struct a2k_can_frame *f)
{
	static const char *const e[] = { "CRC", "FORM", "ACK", "STUF", "SHRT", "FD", "LONG" };
	const uint64_t t = f->ts_us;
	size_t o = snprintf(buf, n, "(%u.%06u) can0 ", (unsigned)(t / 1000000), (unsigned)(t % 1000000));

	o += snprintf(buf + o, n - o, f->ext ? "%08X#" : "%03X#", (unsigned)f->id);
	if (f->rtr) {
		o += snprintf(buf + o, n - o, "R%u", f->dlc);
	}
	for (unsigned int i = 0; !f->rtr && i < MIN(f->dlc, 8u); i++) {
		o += snprintf(buf + o, n - o, "%02X", f->data[i]);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(e); i++) {
		if (f->flags & BIT(i)) {
			o += snprintf(buf + o, n - o, " %s", e[i]);
		}
	}
	return o;
}

void can_stats(struct can_stats *s)
{
	s->frames = s_total; s->ok = s_ok; s->err = s_err; s->fpga_drop = s_fdrop; s->ring_lost = s_lost;
	s->rate = s_rate; s->locked = s_locked; s->open = s_open;
}

bool can_is_open(void) { return s_open; }
enum can_input can_input(void) { return s_input; }

int can_set_rate(unsigned int r)
{
	if (r > CAN_RATE_AUTO) {
		return -EINVAL;
	}
	s_rate_sel = r;
	s_rate = r == CAN_RATE_AUTO ? s_rate : r;
	s_locked = false;
	s_rate_ms = k_uptime_get();
	if (!s_open) {
		return 0;
	}
	k_mutex_lock(&s_io, K_FOREVER);
	int rc = apply_cfg();

	k_mutex_unlock(&s_io);
	return rc;
}

int can_set_input(enum can_input in)
{
	if (in >= CAN_IN_N) {
		return -EINVAL;
	}
	s_input = in;
	s_pol = 0;
	default_thr();
	s_locked = false;
	if (!s_open) {
		return 0;
	}
	k_mutex_lock(&s_io, K_FOREVER);
	int rc = apply_cfg();

	k_mutex_unlock(&s_io);
	return rc;
}

int can_open(void)
{
#ifdef CONFIG_AW2_CAN_MODE
	if (s_open) {
		return 0;
	}
	if (!s_thread_up) {
		k_thread_create(&s_thread, s_stack, K_THREAD_STACK_SIZEOF(s_stack), worker, NULL, NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
		k_thread_name_set(&s_thread, "can");
		s_thread_up = true;
	}
	s_was_running = scope_acq_running();
	if (scope_acq_cal_begin()) {
		return -EBUSY;
	}
	s_hold = true;
	k_mutex_lock(&s_io, K_FOREVER);
	uint8_t id[9];
	int rc = fpga_can_enter(NULL);

	rc = rc ?: rd(RD, id, sizeof(id));
	if (!rc && memcmp(&id[5], "CAN1", 4)) {
		rc = -ENODEV;
	}
	rc = rc ?: afe_setup();
	if (!rc) {
		fpga_fast_set(FPGA_FAST_CH1 | FPGA_FAST_CH2, false);   /* A = CH1, B = CH2 */
		s_total = s_stream = s_ok = s_err = s_lost = s_ts_hi = s_ts_last = 0;
		s_locked = false;
		s_rate = s_rate_sel == CAN_RATE_AUTO ? 0 : s_rate_sel;
		s_rate_ms = s_ts_ms = k_uptime_get();
		default_thr();
		rc = apply_cfg();
		}
	s_open = rc == 0;
	k_mutex_unlock(&s_io);
	if (rc) {
		if (fpga_can_active()) {
			fpga_can_exit(NULL);
		}
		scope_cfg_touch();
		scope_acq_cal_end();
		s_hold = false;
	}
	return rc;
#else
	return -ENOTSUP;
#endif
}

void can_close(void)
{
#ifdef CONFIG_AW2_CAN_MODE
	if (!s_hold) {
		return;
	}
	k_mutex_lock(&s_io, K_FOREVER);
	s_open = false;
	if (fpga_can_exit(NULL) == 0) {
		(void)awg_resync();
		scope_cfg_touch();
	}
	k_mutex_unlock(&s_io);
	scope_acq_cal_end();
	if (s_was_running) {
		scope_acq_start();
	}
	s_hold = false;
#endif
}

/* ---- bus health ---- */

static bool s_dom[SNAP_N];
static uint8_t s_snap[SNAP_N * 2];   /* time order: [2i] = B, [2i + 1] = A */

/* Arm the snapshot at 2^div bus clocks per sample; trigger on a dominant edge or at once; false on timeout. */
__noinline static bool snap_take(unsigned int div, bool force)
{
	uint8_t st = 0, wp[2];
	const int64_t t0 = k_uptime_get();

	wr8(R_SNAPDIV, div);
	wr8(R_CMD, CMD_ARM);
	k_msleep(2);   /* fills the 128 pre-trigger samples first: 128 x 2^7 x 16 ns at most */
	if (force) {
		wr8(R_CMD, CMD_FORCE);
	}
	while (!(st & ST_SNAP_DONE)) {
		if (k_uptime_get() - t0 > SNAP_WAIT_MS || rd(RD, &st, 1)) {
			return false;
		}
		k_msleep(1);
	}
	if (rd(RD + 0x0C, wp, 2)) {
		return false;
	}
	const unsigned int start = (wp[0] | wp[1] << 8) & (SNAP_N - 1);

	for (unsigned int i = 0; i < SNAP_N * 2 / 256; i++) {   /* ring order -> time order, 256 B bursts */
		uint8_t b[256];

		if (rd(SNAP_MEM + i * 256, b, sizeof(b))) {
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

static int sa(unsigned int i) { return raw_to_mv(0, s_snap[2 * i + 1]); }   /* CAN-H / CH1 line */
static int sb(unsigned int i) { return raw_to_mv(1, s_snap[2 * i]); }       /* CAN-L / CH2 line */
static int ss(unsigned int i) { return sig_mv(s_snap[2 * i + 1], s_snap[2 * i]); }

static void classify(bool *dom)
{
	bool d = false;

	for (unsigned int i = 0; i < SNAP_N; i++) {
		const int v = ss(i);

		if (!s_pol) {
			d = v > s_hi_mv ? true : v < s_lo_mv ? false : d;
		} else {
			d = v < s_lo_mv ? true : v > s_hi_mv ? false : d;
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

int can_health(struct can_health *h)
{
	bool *const dom = s_dom;
	struct acc hr = { 0 }, hd = { 0 }, lr = { 0 }, ld = { 0 }, vr = { 0 }, vd = { 0 }, cr = { 0 }, cd = { 0 };
	const bool dif = s_input == CAN_IN_DIFF, lline = s_input == CAN_IN_CH2;
	unsigned int e = 0;

	memset(h, 0, sizeof(*h));
	h->input = s_input;
	h->rise_ns = h->fall_ns = h->skew_ns = h->over_h_mv = h->under_l_mv = h->bit_ns = -1;
	if (!s_open) {
		return h->rc = -ENODEV;
	}
	k_mutex_lock(&s_io, K_FOREVER);
	/* One snapshot at 16 ns/sample: 128 samples before the first dominant edge, 384 after. */
	const bool got = snap_take(0, false);

	k_mutex_unlock(&s_io);
	if (!got) {
		return h->rc = -ENODATA;
	}
	classify(dom);
	h->bit_ns = s_locked ? 1000 << s_rate : -1;   /* the locked standard rate, not a measured edge spacing */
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

	/* Limits: TI SN65HVD230 datasheet SLOS346O, listed in docs/hantek/fpga-can.md. */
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
	return 0;
}

/* ---- auto-find ---- */

static int rate_from_ns(int bit_ns)
{
	return bit_ns < 1400 ? 0 : bit_ns < 2800 ? 1 : bit_ns < 5600 ? 2 : 3;   /* nearest standard bit time, geometric midpoints */
}

static bool wait_good(unsigned int ms)
{
	const int64_t t0 = k_uptime_get();
	const uint32_t ok0 = s_ok;

	while (k_uptime_get() - t0 < ms) {
		poll_once();   /* the worker cannot take s_io while a search holds it */
		k_msleep(10);
		if (s_ok != ok0) {
			return true;
		}
	}
	return false;
}

int can_find(char *msg, size_t n)
{
	int lo_a = 255, hi_a = 0, lo_b = 255, hi_b = 0, rate = -1, rc = -ENODATA;
	bool act_a, act_b, clip = false;
	static const unsigned int vd[] = { 1000, 2000, 5000 };

	if (!s_open) {
		snprintf(msg, n, "not open");
		return -ENODEV;
	}
	const uint8_t sel = s_rate_sel;

	s_rate_sel = 0;   /* stop the background rate scan while searching */
	k_mutex_lock(&s_io, K_FOREVER);
	for (unsigned int k = 0; k < ARRAY_SIZE(vd); k++) {   /* widen the range until nothing clips */
		s_mv_div = vd[k];
		afe_setup();
		lo_a = lo_b = 255; hi_a = hi_b = 0; clip = false;
		if (!snap_take(8, true)) {
			break;
		}
		for (unsigned int i = 0; i < SNAP_N; i++) {
			lo_a = MIN(lo_a, s_snap[2 * i + 1]); hi_a = MAX(hi_a, s_snap[2 * i + 1]);
			lo_b = MIN(lo_b, s_snap[2 * i]); hi_b = MAX(hi_b, s_snap[2 * i]);
		}
		clip = lo_a == 0 || hi_a == 255 || lo_b == 0 || hi_b == 255;
		if (!clip) {
			break;
		}
	}
	/* activity = a swing of at least 3 codes (about 120 mV at 1 V/div) */
	act_a = hi_a - lo_a >= 3;
	act_b = hi_b - lo_b >= 3;
	if (!act_a && !act_b) {
		snprintf(msg, n, "no CAN-like signal: idle %d / %d mV", raw_to_mv(0, (lo_a + hi_a) / 2),
			 raw_to_mv(1, (lo_b + hi_b) / 2));
		goto done;
	}
	rc = -ENOMSG;
	static const uint8_t cand[][2] = { { CAN_IN_DIFF, 0 }, { CAN_IN_DIFF, 1 }, { CAN_IN_CH1, 0 }, { CAN_IN_CH1, 1 },
					   { CAN_IN_CH2, 0 }, { CAN_IN_CH2, 1 } };

	for (unsigned int c = 0; c < ARRAY_SIZE(cand) && rc; c++) {
		if ((cand[c][0] == CAN_IN_DIFF && !(act_a && act_b)) || (cand[c][0] == CAN_IN_CH1 && !act_a) ||
		    (cand[c][0] == CAN_IN_CH2 && !act_b)) {
			continue;
		}
		s_input = cand[c][0];
		s_pol = cand[c][1];
		const int lo = s_input == CAN_IN_DIFF ? raw_to_mv(0, lo_a) - raw_to_mv(1, hi_b) : s_input == CAN_IN_CH1 ? raw_to_mv(0, lo_a) : raw_to_mv(1, lo_b);
		const int hi = s_input == CAN_IN_DIFF ? raw_to_mv(0, hi_a) - raw_to_mv(1, lo_b) : s_input == CAN_IN_CH1 ? raw_to_mv(0, hi_a) : raw_to_mv(1, hi_b);
		const int mid = (lo + hi) / 2, dl = MAX((hi - lo) / 10, 40);

		s_hi_mv = mid + dl;   /* midway between the two levels seen, +-10 % of the swing */
		s_lo_mv = mid - dl;
		rate = -1;
		s_rate = 0;
		apply_cfg();
		for (unsigned int div = 2; div < 8 && rate < 0; div++) {
			if (snap_take(div, false)) {
				classify(s_dom);
				const unsigned int r = min_run(s_dom);

				if (r >= 4 && r <= 40) {
					rate = rate_from_ns(r * (16 << div));
				}
			}
		}
		for (unsigned int r = 0; r < 4 && rc; r++) {   /* estimated rate first, else every rate */
			s_rate = rate >= 0 ? rate : r;
			apply_cfg();
			if (wait_good(FIND_WAIT_MS)) {
				rc = 0;
			}
			if (rate >= 0) {
				break;
			}
		}
	}
	if (rc) {
		snprintf(msg, n, "no frames: CH1 %d..%d CH2 %d..%d mV, rate %d",
			 raw_to_mv(0, lo_a), raw_to_mv(0, hi_a), raw_to_mv(1, lo_b), raw_to_mv(1, hi_b), rate);
		s_input = CAN_IN_CH1; s_pol = 0; s_mv_div = CAN_VDIV_MV; afe_setup(); default_thr(); apply_cfg();
	} else {
		static const char *const in[] = { "diff CH1-CH2", "CH1", "CH2" };
		static const char *const rt[] = { "1M", "500k", "250k", "125k" };

		snprintf(msg, n, "found %s%s %s %u mV/div thr %d/%d", in[s_input], s_pol ? " inverted" : "", rt[s_rate],
			 s_mv_div, s_lo_mv, s_hi_mv);
	}
done:
	k_mutex_unlock(&s_io);
	s_rate_sel = sel;
	return rc;
}

#ifdef CONFIG_AW2_CAN_TEST
/* ---- bench source: the FPGA test AWG plays a CAN frame ---- */

int can_test_play(const uint8_t *bits, unsigned int nbits, unsigned int rate, int rec_mv, int dom_mv)
{
	static const uint16_t div[4] = { 15, 31, 62, 125 };   /* 4 samples per bit: 62.5 MHz / (div + 1) = 4 x bit rate */
	uint16_t amp, off;
	uint8_t page[256];

	if (!s_open || rate > 3 || nbits * 4 > 512) {
		return -EINVAL;
	}
	const bool low_dom = dom_mv < rec_mv;   /* dominant below recessive: swap the levels, flip the bits */

	fpga_awg_volts(abs(dom_mv - rec_mv), MIN(rec_mv, dom_mv), &amp, &off);
	k_mutex_lock(&s_io, K_FOREVER);
	int rc = wr8(R_CMD, CMD_AWG_STOP);

	for (unsigned int p = 0; p < 4 && !rc; p++) {
		for (unsigned int i = 0; i < 128; i++) {
			const unsigned int s = p * 128 + i, bi = s / 4;
			const bool rec = bi >= nbits || bits[bi];   /* recessive past the frame */
			const int smp = rec == low_dom ? 32767 : 0;
			const int32_t d = smp * (int32_t)amp / 32767;
			const int32_t c = ((int32_t)off - d + 8) >> 4;
			const uint16_t code = c < 0 ? 0 : c > 4095 ? 4095 : c;

			page[2 * i] = code;
			page[2 * i + 1] = code >> 8;
		}
		rc = fpga_write(AWG_MEM + p * 256, page, 256);
	}
	rc = rc ?: wr16(R_AWGLAST, 511);
	rc = rc ?: wr16(R_AWGDIV, div[rate]);
	rc = rc ?: wr8(R_CMD, CMD_AWG_GO);
	k_mutex_unlock(&s_io);
	return rc;
}

int can_test_thr(int hi_mv, int lo_mv)
{
	s_hi_mv = hi_mv;
	s_lo_mv = lo_mv;
	k_mutex_lock(&s_io, K_FOREVER);
	int rc = apply_cfg();

	k_mutex_unlock(&s_io);
	return rc;
}

int can_test_stop(void)
{
	k_mutex_lock(&s_io, K_FOREVER);
	int rc = wr8(R_CMD, CMD_AWG_STOP);

	k_mutex_unlock(&s_io);
	return rc;
}
#endif
