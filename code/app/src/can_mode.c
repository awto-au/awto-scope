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

#include "can_priv.h"

#define POLL_MS  2          /* Poll faster than the record FIFO fills at the shortest frame and top bit rate (docs/hantek/code-facts-app-lib.md) */
#define RING_N   CM_RING_N
#define RATE_DWELL_MS 250   /* auto-rate: time per rate before trying the next; bus traffic period is unknown */
#define TS_SYNC_MS    1000  /* 24-bit us timestamp wraps every 16.7 s: sample it at least this often */
#define MV_CENTRE     2500  /* recessive level: ISO 11898-2 nominal, used as the display centre */

K_MUTEX_DEFINE(cm_io);
static K_MUTEX_DEFINE(s_rlock);
static struct k_thread s_thread;
static volatile bool s_quit;   /* the worker leaves its loop (can_close) */
static K_SEM_DEFINE(s_wake, 0, 1);   /* can_close wakes the worker out of its poll sleep */
/* Worker exit after close: woken by can_close (no dependence on POLL_MS), 1.25 x worst, bench/results/waits_bench/20261223-023331.json.
 * Expiry: arena_end logs the limit and elapsed time, the next take joins it again. */
#define EXIT_WAIT_US 302

struct can_mem *cm_mem;   /* the arena block while open */
BUILD_ASSERT(sizeof(struct can_mem) <= ARENA_SIZE, "CAN mode memory exceeds the shared arena");

bool cm_open, cm_locked;
static bool s_hold, s_was_running;
uint8_t cm_input = CAN_IN_CH1, cm_rate_sel = CAN_RATE_AUTO, cm_rate, cm_pol;
int cm_hi_mv = 2950, cm_lo_mv = 2750;   /* Schmitt thresholds in volts of the decoded signal (mV) */
unsigned int cm_mv_div = CAN_VDIV_MV;
static int s_vpos[2];
static float s_mv_code[2];
static uint16_t s_gain[2];

uint32_t cm_ok;
static uint32_t s_total, s_stream, s_ts_hi, s_ts_last, s_err, s_fdrop, s_lost;
static int64_t s_rate_ms, s_good_ms, s_ts_ms;

int cm_rd(uint16_t a, void *b, size_t n) { return fpga_read(a, b, n); }

int cm_wr8(uint16_t a, uint8_t v) { return fpga_write(a, &v, 1); }

static int wr16(uint16_t a, uint16_t v)
{
	const uint8_t b[2] = { v, v >> 8 };

	return fpga_write(a, b, 2);
}

/* ---- volts <-> codes ---- */

__noinline int cm_raw_to_mv(unsigned int ch, int code)
{
	return (int)((a2k_cal_fwd(s_gain[ch], code) - A2K_ZERO_CODE - s_vpos[ch]) * s_mv_code[ch]);
}

__noinline static int mv_to_raw(unsigned int ch, int mv)
{
	return a2k_cal_inv(s_gain[ch], (int)(A2K_ZERO_CODE + s_vpos[ch] + mv / s_mv_code[ch]));
}

/* The decoded signal in mV from a raw (A, B) pair, per input. */
int cm_sig_mv(uint8_t a, uint8_t b)
{
	return cm_input == CAN_IN_DIFF ? cm_raw_to_mv(0, a) - cm_raw_to_mv(1, b) : cm_raw_to_mv(cm_input == CAN_IN_CH2, cm_input == CAN_IN_CH2 ? b : a);
}

__noinline int cm_apply_cfg(void)
{
	uint8_t cfg = (cm_input == CAN_IN_DIFF ? CFG_DIFF : 0) | (cm_input == CAN_IN_CH2 ? CFG_CH2 : 0) | (cm_pol ? CFG_INV : 0) | CFG_EN;
	/* dominant = signal above hi (pol 0) or below lo (pol 1) */
	int hi, lo;

	if (cm_input == CAN_IN_DIFF) {
		const int k = (int)(s_mv_code[0] * s_gain[0] / 32768.0f);   /* mV per raw code, gain Q15 */

		hi = cm_hi_mv / k;
		lo = cm_lo_mv / k;
	} else {
		const unsigned int ch = cm_input == CAN_IN_CH2;

		hi = mv_to_raw(ch, cm_hi_mv);   /* single line: the gateware compares the raw code */
		lo = mv_to_raw(ch, cm_lo_mv);
	}
	int rc = cm_wr8(R_CFG, cfg & ~CFG_EN);

	rc = rc ?: wr16(R_THI, hi & 0x1FF);
	rc = rc ?: wr16(R_TLO, lo & 0x1FF);
	rc = rc ?: cm_wr8(R_RATE, cm_rate);
	rc = rc ?: cm_wr8(R_CMD, CMD_CLR);
	return rc ?: cm_wr8(R_CFG, cfg);
}

/* Default thresholds of the input and polarity: ISO 11898-2 receiver 0.5 / 0.9 V; single wire at 2.5 V +- half of those. */
__noinline void cm_default_thr(void)
{
	if (cm_input == CAN_IN_DIFF) {
		cm_hi_mv = cm_pol ? -500 : 900;
		cm_lo_mv = cm_pol ? -900 : 500;
	} else if ((cm_input == CAN_IN_CH1) != (cm_pol != 0)) {   /* CAN-H like: dominant above */
		cm_hi_mv = MV_CENTRE + 450;
		cm_lo_mv = MV_CENTRE + 250;
	} else {
		cm_hi_mv = MV_CENTRE - 250;
		cm_lo_mv = MV_CENTRE - 450;
	}
}

__noinline int cm_afe_setup(void)
{
	const struct fpga_afe afe = { .mv_per_div = cm_mv_div, .dc = true };
	int rc = 0;

	for (unsigned int ch = 0; ch < 2 && !rc; ch++) {
		rc = fpga_afe_apply(ch, &afe);
		s_mv_code[ch] = a2k_volts_per_code(cm_mv_div) * 1000.0f;
		s_vpos[ch] = -(int)(MV_CENTRE / s_mv_code[ch] + 0.5f);
		uint16_t w;

		if (!rc && scope_acq_vpos_word(ch, s_vpos[ch], cm_mv_div, false, &w)) {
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
	cm_ok += f.ok;
	s_err += !f.ok;
	if (f.ok) {
		cm_locked = true;
		s_good_ms = k_uptime_get();
	}
	k_mutex_lock(&s_rlock, K_FOREVER);
	cm_mem->ring[(s_total + 1) % RING_N] = f;
	s_total++;
	k_mutex_unlock(&s_rlock);
}

__noinline static void ts_sync(int64_t now)
{
	uint8_t b[3];

	if (!cm_wr8(R_CMD, CMD_TS) && !cm_rd(RD + 0x0F, b, 3)) {
		const uint32_t t = b[0] | b[1] << 8 | b[2] << 16;

		if (t < s_ts_last) {
			s_ts_hi += 1u << 24;
		}
		s_ts_last = t;
	}
	s_ts_ms = now;
}

__noinline void cm_poll_once(void)
{
	uint8_t st[14], rec[A2K_CAN_REC_BYTES];
	const int64_t now = k_uptime_get();

	if (cm_rd(RD, st, sizeof(st))) {
		return;
	}
	s_fdrop = st[0x0A] | st[0x0B] << 8;
	for (unsigned int n = st[1]; n && !cm_rd(RD + 0x20, rec, sizeof(rec)); n--) {
		push(rec);
	}
	if (now - s_ts_ms >= TS_SYNC_MS) {
		ts_sync(now);
	}
	if (cm_rate_sel == CAN_RATE_AUTO) {   /* scan until a good frame; rescan after a quiet spell */
		if (cm_locked && now - s_good_ms > 4LL * RATE_DWELL_MS) {
			cm_locked = false;
		}
		if (!cm_locked && now - s_rate_ms >= RATE_DWELL_MS) {
			cm_rate = (cm_rate + 1) & 3;
			s_rate_ms = now;
			cm_apply_cfg();
		}
	}
}

static void worker(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	while (!s_quit) {
		(void)k_sem_take(&s_wake, K_MSEC(POLL_MS));   /* the poll period; a give ends it early */
		if (cm_open && k_mutex_lock(&cm_io, K_NO_WAIT) == 0) {
			cm_poll_once();
			k_mutex_unlock(&cm_io);
		}
	}
}

bool can_frame_at(unsigned int idx, struct a2k_can_frame *f)
{
	bool ok = false;

	k_mutex_lock(&s_rlock, K_FOREVER);
	if (cm_mem && idx < MIN(s_total, RING_N)) {
		*f = cm_mem->ring[(s_total - idx) % RING_N];
		ok = true;
	}
	k_mutex_unlock(&s_rlock);
	return ok;
}

bool can_frame_next(struct a2k_can_frame *f)
{
	bool ok = false;

	k_mutex_lock(&s_rlock, K_FOREVER);
	if (cm_mem && s_total - s_stream > RING_N) {
		s_lost += s_total - s_stream - RING_N;
		s_stream = s_total - RING_N;
	}
	if (cm_mem && s_stream != s_total) {
		*f = cm_mem->ring[(++s_stream) % RING_N];
		ok = true;
	}
	k_mutex_unlock(&s_rlock);
	return ok;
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
	s->frames = s_total; s->ok = cm_ok; s->err = s_err; s->fpga_drop = s_fdrop; s->ring_lost = s_lost;
	s->rate = cm_rate; s->locked = cm_locked; s->open = cm_open;
}

bool can_is_open(void) { return cm_open; }
enum can_input can_input(void) { return cm_input; }

int can_set_rate(unsigned int r)
{
	if (r > CAN_RATE_AUTO) {
		return -EINVAL;
	}
	cm_rate_sel = r;
	cm_rate = r == CAN_RATE_AUTO ? cm_rate : r;
	cm_locked = false;
	s_rate_ms = k_uptime_get();
	if (!cm_open) {
		return 0;
	}
	k_mutex_lock(&cm_io, K_FOREVER);
	int rc = cm_apply_cfg();

	k_mutex_unlock(&cm_io);
	return rc;
}

int can_set_input(enum can_input in)
{
	if (in >= CAN_IN_N) {
		return -EINVAL;
	}
	cm_input = in;
	cm_pol = 0;
	cm_default_thr();
	cm_locked = false;
	if (!cm_open) {
		return 0;
	}
	k_mutex_lock(&cm_io, K_FOREVER);
	int rc = cm_apply_cfg();

	k_mutex_unlock(&cm_io);
	return rc;
}

int can_open(void)
{
#ifdef CONFIG_AW2_CAN_MODE
	if (cm_open) {
		return 0;
	}
	struct can_mem *const mem = arena_take(&s_thread);   /* shared with cal and adcab step */

	if (!mem) {
		return -EBUSY;
	}
	s_was_running = scope_acq_running();
	if (scope_acq_cal_begin()) {
		arena_give();
		return -EBUSY;
	}
	s_hold = true;
	k_mutex_lock(&cm_io, K_FOREVER);
	uint8_t id[9];
	int rc = fpga_can_enter(NULL);

	rc = rc ?: cm_rd(RD, id, sizeof(id));
	if (!rc && memcmp(&id[5], "CAN1", 4)) {
		rc = -ENODEV;
	}
	rc = rc ?: cm_afe_setup();
	if (!rc) {
		fpga_fast_set(FPGA_FAST_CH1 | FPGA_FAST_CH2, false);   /* A = CH1, B = CH2 */
		s_total = s_stream = cm_ok = s_err = s_lost = s_ts_hi = s_ts_last = 0;
		cm_locked = false;
		cm_rate = cm_rate_sel == CAN_RATE_AUTO ? 0 : cm_rate_sel;
		s_rate_ms = s_ts_ms = k_uptime_get();
		cm_default_thr();
		rc = cm_apply_cfg();
		}
	cm_open = rc == 0;
	if (rc == 0) {
		s_quit = false;
		k_sem_reset(&s_wake);
		k_mutex_lock(&s_rlock, K_FOREVER);
		cm_mem = mem;
		k_mutex_unlock(&s_rlock);
		k_thread_create(&s_thread, (k_thread_stack_t *)mem->stack, CM_STACK, worker, NULL, NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
		k_thread_name_set(&s_thread, "can");
	}
	k_mutex_unlock(&cm_io);
	if (rc) {
		if (fpga_can_active()) {
			fpga_can_exit(NULL);
		}
		scope_cfg_touch();
		scope_acq_cal_end();
		s_hold = false;
		arena_give();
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
	k_mutex_lock(&cm_io, K_FOREVER);
	cm_open = false;
	if (fpga_can_exit(NULL) == 0) {
		(void)awg_resync();
		scope_cfg_touch();
	}
	k_mutex_unlock(&cm_io);
	s_quit = true;
	k_sem_give(&s_wake);
	k_mutex_lock(&s_rlock, K_FOREVER);
	cm_mem = NULL;   /* the ring and snapshot go with the block */
	k_mutex_unlock(&s_rlock);
	(void)arena_end(K_USEC(EXIT_WAIT_US));   /* worker exits; if not, the next take joins it again */
	scope_acq_cal_end();
	if (s_was_running) {
		scope_acq_start();
	}
	s_hold = false;
#endif
}


#ifdef CONFIG_AW2_CAN_TEST
/* ---- bench source: the FPGA test AWG plays a CAN frame ---- */

int can_test_play(const uint8_t *bits, unsigned int nbits, unsigned int rate, int rec_mv, int dom_mv)
{
	static const uint16_t div[4] = { 15, 31, 62, 125 };   /* 4 samples per bit: bus clock / (div + 1) = 4 x bit rate */
	uint16_t amp, off;
	uint8_t page[256];

	if (!cm_open || rate > 3 || nbits * 4 > 512) {
		return -EINVAL;
	}
	const bool low_dom = dom_mv < rec_mv;   /* dominant below recessive: swap the levels, flip the bits */

	fpga_awg_volts(abs(dom_mv - rec_mv), MIN(rec_mv, dom_mv), &amp, &off);
	k_mutex_lock(&cm_io, K_FOREVER);
	int rc = cm_wr8(R_CMD, CMD_AWG_STOP);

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
	rc = rc ?: cm_wr8(R_CMD, CMD_AWG_GO);
	k_mutex_unlock(&cm_io);
	return rc;
}

int can_test_thr(int hi_mv, int lo_mv)
{
	cm_hi_mv = hi_mv;
	cm_lo_mv = lo_mv;
	k_mutex_lock(&cm_io, K_FOREVER);
	int rc = cm_apply_cfg();

	k_mutex_unlock(&cm_io);
	return rc;
}

int can_test_stop(void)
{
	k_mutex_lock(&cm_io, K_FOREVER);
	int rc = cm_wr8(R_CMD, CMD_AWG_STOP);

	k_mutex_unlock(&cm_io);
	return rc;
}
#endif

