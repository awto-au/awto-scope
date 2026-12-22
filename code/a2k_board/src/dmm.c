#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM)

#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/drv.h"
#include "a2k_board/dmm.h"
#include "a2k_board/buzzer.h"
#include "a2k_board/persist.h"

LOG_MODULE_REGISTER(a2k_dmm, LOG_LEVEL_INF);

/* CS7721 TXD -> USART2 RX (PA3), 2400 8N1, one-way (docs/hantek/dmm-cs7721.md).
 * Frame layout and segment codes: FS9721_LP3 datasheet section 13. The OEM digit
 * table (fw_dmm_cs7721_decode_digits 0x0802a06c) is the same with nibbles swapped. */

static a2k_drv_t s_status = { .name = "dmm" };

static uint8_t s_work[DMM_FRAME_LEN];      /* ISR: frame being assembled */
static uint8_t s_latest[DMM_FRAME_LEN];    /* ISR: last complete frame */
static uint8_t s_next;                     /* next expected sequence number, 0 = hunting */
static uint32_t s_seq;                     /* complete frames received */
static volatile int64_t s_latest_ms;       /* uptime of the last complete frame */
static struct dmm_stats s_stats;

/* ── USART2 receive ─────────────────────────────────────────────────────── */

static void rx_byte(uint8_t b)
{
	uint8_t seq = b >> 4;

	if (seq == 1) {
		s_next = 1;   /* frame start always resyncs */
	} else if (seq != s_next) {
		if (s_next != 0) {
			s_stats.frames_bad_seq++;
		}
		s_next = 0;
		return;
	}
	if (s_next == 0) {
		return;
	}
	s_work[seq - 1] = b & 0x0F;
	if (seq == DMM_FRAME_LEN) {
		memcpy(s_latest, s_work, sizeof(s_latest));
		s_seq++;
		s_latest_ms = k_uptime_get();
		s_stats.frames_ok++;
		s_next = 0;
	} else {
		s_next = seq + 1;
	}
}

static void uart_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t buf[16];

	uart_irq_update(dev);
	while (uart_irq_rx_ready(dev)) {
		int n = uart_fifo_read(dev, buf, sizeof(buf));

		for (int i = 0; i < n; i++) {
			rx_byte(buf[i]);
		}
	}
}

/* ── front end: isolated-side drive + 74HC595 function/range registers ──────────
 * Stock bring-up on first DMM entry (fw_dmm_tim4_tone_init, fw_dmm_pulse_bit7,
 * fw_dmm_range_set; awto-2000#239). No CS7721 frames arrive without it. */

#define DMM_NODE DT_NODELABEL(dmm)

#if DT_NODE_HAS_PROP(DMM_NODE, sr_data_gpios) && DT_NODE_HAS_PROP(DMM_NODE, pwms) && defined(CONFIG_PWM)
static const struct gpio_dt_spec s_sr_d = GPIO_DT_SPEC_GET(DMM_NODE, sr_data_gpios);
static const struct gpio_dt_spec s_sr_c = GPIO_DT_SPEC_GET(DMM_NODE, sr_clk_gpios);
static const struct gpio_dt_spec s_sr_l[2] = {
	GPIO_DT_SPEC_GET(DMM_NODE, sr1_latch_gpios), GPIO_DT_SPEC_GET(DMM_NODE, sr2_latch_gpios),
};
static const struct pwm_dt_spec s_drive = PWM_DT_SPEC_GET(DMM_NODE);
static uint8_t s_sr[2] = { 0xFF, 0xFF };   /* stock shadows start 0xFF (.data) */

/* Stock waits between register writes; the analog reason is unknown, so keep them. */
#define STEP_MS   50
#define SETTLE_MS 300
/* Stock pace: 100 us per clock phase, 200 us latch pulse. At 1 us no frames arrive
 * (bench 2026-12-14); the 595s likely sit behind slow optocouplers (U600). */
#define SR_PHASE_US 100
#define SR_LATCH_US 200

/* MSB first; data taken on the clock's rising edge (clock idles high); latch = high pulse. */
void dmm_sr_write(unsigned int n, uint8_t v)
{
	if (n > 1) {
		return;
	}
	for (int b = 7; b >= 0; b--) {
		gpio_pin_set_dt(&s_sr_d, (v >> b) & 1);
		gpio_pin_set_dt(&s_sr_c, 0);
		k_busy_wait(SR_PHASE_US);
		gpio_pin_set_dt(&s_sr_c, 1);
		k_busy_wait(SR_PHASE_US);
	}
	gpio_pin_set_dt(&s_sr_l[n], 1);
	k_busy_wait(SR_LATCH_US);
	gpio_pin_set_dt(&s_sr_l[n], 0);
	s_sr[n] = v;
}

uint8_t dmm_sr_get(unsigned int n) { return n > 1 ? 0 : s_sr[n]; }

static int front_init(void)
{
	const struct gpio_dt_spec *pins[] = { &s_sr_d, &s_sr_c, &s_sr_l[0], &s_sr_l[1] };

	for (int i = 0; i < ARRAY_SIZE(pins); i++) {
		int rc = gpio_pin_configure_dt(pins[i], GPIO_OUTPUT_INACTIVE);   /* stock: all low */

		if (rc) {
			return rc;
		}
	}
	if (!pwm_is_ready_dt(&s_drive)) {
		return -ENODEV;
	}
	/* 54 % high: stock CCR3 = 300 of ARR 650 in PWM2 mode -> high for 351 / 651 counts */
	int rc = pwm_set_dt(&s_drive, s_drive.period, s_drive.period / 651 * 351);

	if (rc) {
		return rc;
	}
	k_msleep(SETTLE_MS);
	dmm_sr_write(0, 0xFF); k_msleep(STEP_MS);   /* fw_dmm_pulse_bit7 */
	dmm_sr_write(0, 0x7F); k_msleep(STEP_MS);
	dmm_sr_write(0, 0xFF); k_msleep(STEP_MS);
	k_msleep(SETTLE_MS);
	dmm_dc_volts();
	return 0;
}

/* ── functions: stock 74HC595 sequences (awto-2000#240) ──────────────────────
 * - SR1 b4:1 = CS7721 MEA4:1, b6 = SELECT button (active low); SR2 = 3 opto signals, role unknown.
 * - No REL/RANGE lines exist; HOLD and REL are done in software by the UI. */

enum { OP_SR1, OP_SR2, OP_SELECT, OP_SELECT_IF, OP_SELECT_OHM };

struct sr_step {
	uint8_t op;
	uint8_t val;   /* OP_SR1/2: byte; OP_SELECT_IF: frame[0] bit mask that needs a SELECT; OP_SELECT_OHM: target position */
	uint16_t ms;   /* wait after the step: SELECT presses only; the optos switch in us (awto-2000#313) */
};

#define SEQ(...) { ((const struct sr_step[]){ __VA_ARGS__ }), \
	sizeof((const struct sr_step[]){ __VA_ARGS__ }) / sizeof(struct sr_step) }
#define OHM_BASE { OP_SR1, 0xEF, 0 }, { OP_SR2, 0x31, 0 }, { OP_SR2, 0x3F, 0 }, { OP_SR1, 0xFB, 0 }
#define F0_AC 0x8   /* frame nibble 0: bit3 AC, bit2 DC */
#define F0_DC 0x4

static const struct {
	const struct sr_step *steps;
	uint8_t n;
} s_func_seq[DMM_FN_COUNT] = {
	[DMM_FN_DCV]   = SEQ({ OP_SR1, 0xF5, 0 }, { OP_SR2, 0xCF, 0 }, { OP_SR2, 0xC1, 0 }),
	[DMM_FN_ACV]   = SEQ({ OP_SR1, 0xF3, 0 }, { OP_SR2, 0xCF, 0 }, { OP_SR2, 0xC1, 0 }),
	[DMM_FN_MV]    = SEQ({ OP_SR1, 0xF7, 0 }, { OP_SR2, 0xCF, 0 }, { OP_SR2, 0x3F, 0 }),
	[DMM_FN_OHM]   = SEQ(OHM_BASE, { OP_SELECT_OHM, 0, 0 }),
	[DMM_FN_DIODE] = SEQ(OHM_BASE, { OP_SELECT_OHM, 1, 0 }),
	[DMM_FN_CONT]  = SEQ(OHM_BASE, { OP_SELECT_OHM, 2, 0 }),
	[DMM_FN_CAP]   = SEQ({ OP_SR1, 0xEF, 0 }, { OP_SR2, 0x31, 0 }, { OP_SR2, 0x3F, 0 }),
	[DMM_FN_DCA]   = SEQ({ OP_SR1, 0xF1, 0 }, { OP_SELECT_IF, F0_AC, 0 }),
	[DMM_FN_ACA]   = SEQ({ OP_SR1, 0xF1, 0 }, { OP_SELECT_IF, F0_DC, 0 }),
	[DMM_FN_DCMA]  = SEQ({ OP_SR1, 0xFD, 0 }, { OP_SELECT_IF, F0_AC, 0 }),
	[DMM_FN_ACMA]  = SEQ({ OP_SR1, 0xFD, 0 }, { OP_SELECT_IF, F0_DC, 0 }),
};

/* fw_dmm_pulse_select: SELECT released, pressed, released */
static void select_pulse(void)
{
	dmm_sr_write(0, s_sr[0] | BIT(6)); k_msleep(50);
	dmm_sr_write(0, s_sr[0] & ~BIT(6)); k_msleep(100);
	dmm_sr_write(0, s_sr[0] | BIT(6)); k_msleep(50);
}

/* Current mode: SELECT is needed only if the chip came up in the other AC/DC state, so read a frame of the new range
 * (mA or A prefix, newer than the SR1 write: a conversion in flight still shows the old range). Limit: AMPS_FRAMES
 * conversions x FRAME_MS x 1.25; on expiry use the latest frame and log. */
#define AMPS_FRAMES 4
#define FRAME_MS      250   /* ~4 frames/s */
#define FRAME_POLL_MS 50    /* poll step, a fraction of FRAME_MS; not a timeout */
static void wait_amps(bool milli)
{
	struct dmm_reading r;
	uint32_t first, seq;
	const int64_t t0 = k_uptime_get();

	dmm_reading_get(&r, &first);
	while (k_uptime_get() - t0 < AMPS_FRAMES * FRAME_MS * 5 / 4) {
		int rc = dmm_reading_get(&r, &seq);

		if ((!rc || rc == -EOVERFLOW) && seq != first && r.unit == DMM_UNIT_AMPERE && (r.prefix_exp10 == -3) == milli) {
			return;
		}
		k_msleep(FRAME_POLL_MS);
	}
	LOG_WRN("dmm: no amps frame in %lld ms (limit %d ms), SELECT from the latest frame", k_uptime_get() - t0,
		AMPS_FRAMES * FRAME_MS * 5 / 4);
}

/* Fixed settle (Dan, awto-2000#313): frame 1 after the sequence may straddle the input change, frame 2
 * is a whole conversion with the new inputs. Autorange stepping after that is the operator's to judge.
 * Cap: 1 frame (the next comes only when a capacitor charges). Limit: measured slowest frame 2 x1.25. */
#define SETTLE_FLUSH_FRAMES 2
#define FLUSH_WORST_MS      1403   /* Diode, awto-2000#313 */
#define SETTLE_MAX_MS       (FLUSH_WORST_MS * 5 / 4)

/* Ohm, Diode and Continuity share the MEA lines; SELECT cycles Ohm -> Diode -> Continuity -> Ohm, so the presses
 * needed depend on the mode the chip is in now, read from the latest frame (other functions: Ohm after OHM_BASE). */
static int ohm_pos(void)
{
	struct dmm_reading r;
	int rc = dmm_reading_get(&r, NULL);

	if ((rc && rc != -EOVERFLOW) || r.status == DMM_INVALID) {
		return 0;
	}
	if (r.flags & DMM_FLAG_DIODE) {
		return 1;
	}
	return r.unit == DMM_UNIT_OHM && (r.flags & DMM_FLAG_BEEP) ? 2 : 0;
}

/* Press SELECT until the latest frame shows the target mode: a press can be lost, and the frame is the only
 * readback. A press is checked after SETTLE_FLUSH_FRAMES new frames (limit SETTLE_MAX_MS); OHM_ATTEMPTS presses in all. */
#define OHM_ATTEMPTS 2
static void select_ohm(int target)
{
	for (int a = 0; a < OHM_ATTEMPTS; a++) {
		const int n = (target + 3 - ohm_pos()) % 3;

		if (n == 0) {
			return;
		}
		for (int i = n; i > 0; i--) {
			select_pulse();
			k_msleep(i > 1 ? 100 : 0);
		}
		struct dmm_reading r;
		uint32_t first, seq, got = 0;
		const int64_t t0 = k_uptime_get();

		dmm_reading_get(&r, &first);
		while (got < SETTLE_FLUSH_FRAMES && k_uptime_get() - t0 < SETTLE_MAX_MS) {
			if (dmm_reading_get(&r, &seq) != -EAGAIN && seq != first) {
				first = seq;
				got++;
			}
			k_msleep(FRAME_POLL_MS);
		}
	}
	if (ohm_pos() != target) {
		LOG_WRN("dmm: meter not in ohm-family mode %d after %d presses", target, OHM_ATTEMPTS);
	}
}

static void run_func(enum dmm_func f)
{
	for (int i = 0; i < s_func_seq[f].n; i++) {
		const struct sr_step *st = &s_func_seq[f].steps[i];

		if (st->op == OP_SR1 || st->op == OP_SR2) {
			dmm_sr_write(st->op, st->val);
		} else if (st->op == OP_SELECT) {
			select_pulse();
		} else if (st->op == OP_SELECT_OHM) {
			select_ohm(st->val);
		} else {
			wait_amps(f == DMM_FN_DCMA || f == DMM_FN_ACMA);
			if (s_latest[0] & st->val) {
				select_pulse();
			}
		}
		k_msleep(st->ms);
	}
}

static bool s_front_up;
static atomic_t s_req_func = ATOMIC_INIT(-1);
static atomic_t s_switching = ATOMIC_INIT(-1);   /* target while a switch (and guard) runs */
static enum dmm_func s_func = DMM_FN_DCV;
static uint32_t s_func_seq_done;   /* s_seq when the last sequence finished */

void dmm_dc_volts(void)
{
	run_func(DMM_FN_DCV);
	s_func = DMM_FN_DCV;
}

/* fw_dmm_validate_mode_codes: does the frame's annunciator set match the function? */
static bool frame_matches(enum dmm_func f, const struct dmm_reading *r)
{
	bool ac = r->flags & DMM_FLAG_AC, dc = r->flags & DMM_FLAG_DC, m = r->prefix_exp10 == -3;

	switch (f) {
	case DMM_FN_DCV:   return r->unit == DMM_UNIT_VOLT && dc && !m;
	case DMM_FN_ACV:   return r->unit == DMM_UNIT_VOLT && ac;
	case DMM_FN_MV:    return r->unit == DMM_UNIT_VOLT && dc && m;
	case DMM_FN_OHM:   return r->unit == DMM_UNIT_OHM && !(r->flags & DMM_FLAG_BEEP);
	case DMM_FN_CONT:  return r->unit == DMM_UNIT_OHM && (r->flags & DMM_FLAG_BEEP);
	case DMM_FN_DIODE: return r->flags & DMM_FLAG_DIODE;
	case DMM_FN_CAP:   return r->unit == DMM_UNIT_FARAD;
	case DMM_FN_DCA:   return r->unit == DMM_UNIT_AMPERE && dc && !m;
	case DMM_FN_ACA:   return r->unit == DMM_UNIT_AMPERE && ac && !m;
	case DMM_FN_DCMA:  return r->unit == DMM_UNIT_AMPERE && dc && m;
	case DMM_FN_ACMA:  return r->unit == DMM_UNIT_AMPERE && ac && m;
	default:           return true;
	}
}


/* ── current-mode guard (awto-2000#256) ───────────────────────────────────────
 * Stock fw_dmm_mode_dispatch / fw_dmm_func_a / fw_dmm_func_ma switch with no voltage check.
 * Before A/mA: measure DC V then AC V, refuse when every frame is above DMM_GUARD_MV (overload counts). */
#define SETTLE_FRAMES 8     /* also the mode self-check below */
#define GUARD_FRAMES  2     /* consecutive frames per measurement; refuse only if all exceed */
/* AC V converter: first frames after a switch decay from ~9 V (from CAP), awto-2000#298 */
#define AC_SKIP_FRAMES 2
/* Worst case: SETTLE_FRAMES to switch + skip + GUARD_FRAMES, x1.25. On expiry: refuse (fail safe). */
#define GUARD_WAIT_MS ((SETTLE_FRAMES + AC_SKIP_FRAMES + GUARD_FRAMES) * FRAME_MS * 5 / 4)
#define REFUSE_BEEP_MS 150  /* three beeps, UI choice: clearly not a key click */
#define WARN_BEEP_MS   400

static uint32_t s_refusals;
static int32_t s_refused_mv;
static bool s_ol_warned;

/* |value| in millivolts of a volts reading, saturated; -1 = overload */
static int32_t reading_mv(const struct dmm_reading *r)
{
	if (r->status == DMM_OVERLOAD) {
		return -1;
	}
	int64_t v = r->count < 0 ? -(int64_t)r->count : r->count;
	int e = r->exp10 + 3;

	for (; e > 0; e--) {
		v *= 10;
	}
	for (; e < 0; e++) {
		v /= 10;
	}
	return v > INT32_MAX ? INT32_MAX : (int32_t)v;
}

/* Blocks the dmm_front queue for SETTLE_FLUSH_FRAMES new frames, expiry, or a superseding request. */
static void settle_flush(enum dmm_func f, int64_t t0)
{
	struct dmm_reading r;
	uint32_t seq, last = 0;
	unsigned int frames = 0;
	int64_t t1 = k_uptime_get();

	dmm_reading_get(&r, &last);   /* frames up to now predate the sequence's end */
	while (k_uptime_get() - t1 < SETTLE_MAX_MS) {
		if (atomic_get(&s_req_func) >= 0) {
			return;
		}
		int rc = dmm_reading_get(&r, &seq);

		if ((rc && rc != -EOVERFLOW) || seq == last) {
			k_msleep(FRAME_POLL_MS);
			continue;
		}
		last = seq;
		if (++frames == (f == DMM_FN_CAP ? 1 : SETTLE_FLUSH_FRAMES)) {
			LOG_INF("dmm: %s ready in %lld ms", dmm_func_name(f), k_uptime_get() - t0);
			return;
		}
	}
	LOG_WRN("dmm: %s: %u of %d frames after %lld ms (limit %d ms)", dmm_func_name(f), frames,
		SETTLE_FLUSH_FRAMES, k_uptime_get() - t1, SETTLE_MAX_MS);
}

/* Switch to volts function f and read it. Returns false on timeout (mv unchanged). */
static bool measure_mv(enum dmm_func f, int32_t *mv)
{
	struct dmm_reading r;
	uint32_t seq, first = 0;
	int32_t least = INT32_MAX;   /* smallest |mV|; overload = INT32_MAX */
	int skip = f == DMM_FN_ACV ? AC_SKIP_FRAMES : 0;
	int got = 0;

	if (s_func != f) {
		run_func(f);
		s_func = f;
	}
	dmm_reading_get(&r, &first);
	for (int64_t t0 = k_uptime_get(); k_uptime_get() - t0 < GUARD_WAIT_MS; k_msleep(FRAME_POLL_MS)) {
		if (dmm_reading_get(&r, &seq) || seq == first || r.status == DMM_INVALID ||
		    !frame_matches(f, &r)) {
			continue;
		}
		first = seq;
		if (skip > 0) {
			skip--;
			continue;
		}
		int32_t m = reading_mv(&r);

		least = MIN(least, m < 0 ? INT32_MAX : m);
		if (++got == GUARD_FRAMES) {
			*mv = least == INT32_MAX ? -1 : least;
			return true;
		}
	}
	LOG_ERR("dmm: guard: no %s frames within %d ms", dmm_func_name(f), GUARD_WAIT_MS);
	return false;
}

/* true = at most DMM_GUARD_MV on the terminals */
static bool guard_pass(void)
{
	static const enum dmm_func probe[] = { DMM_FN_DCV, DMM_FN_ACV };

	for (int i = 0; i < ARRAY_SIZE(probe); i++) {
		int32_t mv = -1;

		if (!measure_mv(probe[i], &mv) || mv < 0 || mv > DMM_GUARD_MV) {
			s_refused_mv = mv;
			s_refusals++;
			LOG_WRN("dmm: current mode refused: %s %d mV (limit %d)", dmm_func_name(probe[i]),
				mv, DMM_GUARD_MV);
			buzzer_beep(REFUSE_BEEP_MS, 3);
			return false;
		}
		LOG_INF("dmm: guard: %s %d mV", dmm_func_name(probe[i]), mv);
	}
	return true;
}

bool dmm_is_current_mode(void) { return dmm_func_is_current(s_func); }

/* Frame older than this = no reading. Volts and ohm modes: 1.25 x the slowest measured frame gap (mV, 900 ms, #313).
 * Cap: an open input sends one frame, then none for 6 s+ (#313): 1.25 x 6 s. */
#define STALE_MS     (900 * 5 / 4)
#define STALE_CAP_MS (6000 * 5 / 4)

static int64_t stale_limit_ms(void) { return s_func == DMM_FN_CAP ? STALE_CAP_MS : STALE_MS; }
static bool frame_is_current_func(const struct dmm_reading *r) { return frame_matches(s_func, r); }

uint32_t dmm_guard_refusals(int32_t *mv)
{
	if (mv) {
		*mv = s_refused_mv;
	}
	return s_refusals;
}

static void front_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	if (!s_front_up) {
		int rc = front_init();

		if (rc) {
			LOG_ERR("dmm: front end bring-up failed (%d)", rc);
			return;
		}
		s_front_up = true;
		s_func_seq_done = s_seq;
		LOG_INF("dmm: front end up, DC volts (SR1 0x%02x SR2 0x%02x)", s_sr[0], s_sr[1]);
	}
	atomic_val_t f = atomic_get(&s_req_func);

	if (f >= 0) {
		int64_t t0 = k_uptime_get();

		atomic_set(&s_switching, f);
		atomic_set(&s_req_func, -1);
		enum dmm_func prev = s_func;
		bool refused = dmm_func_is_current(f) && !dmm_func_is_current(prev) && !guard_pass();

		if (refused) {
			f = prev;   /* the probe left the meter in volts: back to where the user was */
		}
		if (!refused || s_func != (enum dmm_func)f) {
			run_func((enum dmm_func)f);
		}
		s_func = (enum dmm_func)f;
		s_func_seq_done = s_seq;
		settle_flush(s_func, t0);
		atomic_set(&s_switching, -1);
		LOG_INF("dmm: %s (SR1 0x%02x SR2 0x%02x)", dmm_func_name(s_func), s_sr[0], s_sr[1]);
	}
}
static K_WORK_DEFINE(s_front_work, front_work_fn);

/* Own queue: the sequences sleep for seconds and sysworkq also runs the USB CDC ACM work (SCPI).
 * Low priority: the ~1 s sequences must not starve the UI or capture threads. */
#define FRONT_STACK 1024   /* = sysworkq stack, which ran this work before */
#define FRONT_PRIO  10     /* with the other background threads */
static K_THREAD_STACK_DEFINE(s_front_stack, FRONT_STACK);
static struct k_work_q s_front_q;

/* Mode self-check: frames are ~4/s. Skip SETTLE_FRAMES after a sequence (the meter is still
 * switching), then re-send after MISMATCH_FRAMES wrong frames in a row; give up after RETRIES. */
#define CHECK_MS        500
#define MISMATCH_FRAMES 3
#define RETRIES         3

static void check_work_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(s_check_work, check_work_fn);

static void check_work_fn(struct k_work *w)
{
	static uint32_t last_seq, bad;
	static uint8_t retries;
	struct dmm_reading r;
	uint32_t seq;

	ARG_UNUSED(w);
	k_work_schedule(&s_check_work, K_MSEC(CHECK_MS));
	if (!s_front_up || atomic_get(&s_req_func) >= 0 || dmm_reading_get(&r, &seq) == -EAGAIN ||
	    seq == last_seq || seq < s_func_seq_done + SETTLE_FRAMES) {
		return;
	}
	last_seq = seq;
	if (dmm_is_current_mode() && r.unit == DMM_UNIT_AMPERE) {
		if (r.status == DMM_OVERLOAD && !s_ol_warned) {
			LOG_WRN("dmm: overload in current mode");
			buzzer_beep(WARN_BEEP_MS, 2);
		}
		s_ol_warned = r.status == DMM_OVERLOAD;
	}
	if (r.status == DMM_INVALID || frame_matches(s_func, &r)) {
		bad = 0;
		retries = 0;
		return;
	}
	if (++bad < MISMATCH_FRAMES || retries >= RETRIES) {
		return;
	}
	bad = 0;
	if (++retries == RETRIES) {
		LOG_ERR("dmm: meter not in %s after %u re-sends", dmm_func_name(s_func), RETRIES);
	}
	LOG_WRN("dmm: frame does not match %s, re-sending", dmm_func_name(s_func));
	atomic_set(&s_req_func, s_func);
	k_work_submit_to_queue(&s_front_q, &s_front_work);
}

bool dmm_func_supported(enum dmm_func f) { return f < DMM_FN_COUNT && s_func_seq[f].n; }

int dmm_func_set(enum dmm_func f)
{
	if (!dmm_func_supported(f)) {
		return -ENOTSUP;
	}
	atomic_set(&s_req_func, f);
	k_work_submit_to_queue(&s_front_q, &s_front_work);
#ifdef CONFIG_AW2_UFM
	persist_settings_touch();
#endif
	return 0;
}

/* Longest sequence: CONT = OHM_BASE 500 + two SELECT pulses (200 each) + 100 ms + the frame check, twice (select_ohm).
 * Worst switch: into A/mA = two guard probes (sequence + GUARD_WAIT_MS each) + the target sequence + settle. */
#define SEQ_MAX_MS      1000
#define OHM_SEQ_MAX_MS  (500 + OHM_ATTEMPTS * (2 * 200 + 100 + SETTLE_MAX_MS))
#define SWITCH_WORST_MS (2 * (SEQ_MAX_MS + GUARD_WAIT_MS) + OHM_SEQ_MAX_MS + SETTLE_MAX_MS)

bool dmm_settling(void)
{
	return atomic_get(&s_req_func) >= 0 || atomic_get(&s_switching) >= 0;
}

int dmm_switch_wait(void)
{
	const int64_t limit = SWITCH_WORST_MS * 5 / 4, t0 = k_uptime_get();

	while (atomic_get(&s_req_func) >= 0 || atomic_get(&s_switching) >= 0) {
		if (k_uptime_get() - t0 > limit) {
			LOG_WRN("dmm: switch still running after %lld ms (limit %lld)", k_uptime_get() - t0, limit);
			return -ETIMEDOUT;
		}
		k_msleep(FRAME_POLL_MS);
	}
	return 0;
}

enum dmm_func dmm_func_get(void)
{
	atomic_val_t f = atomic_get(&s_req_func);
	atomic_val_t sw = atomic_get(&s_switching);

	/* the guard's volts probes move s_func; report the target until the switch ends */
	return f >= 0 ? (enum dmm_func)f : sw >= 0 ? (enum dmm_func)sw : s_func;
}


#define FRONT_START() do { \
	k_work_queue_start(&s_front_q, s_front_stack, K_THREAD_STACK_SIZEOF(s_front_stack), FRONT_PRIO, NULL); \
	k_thread_name_set(k_work_queue_thread_get(&s_front_q), "dmm_front"); \
	k_work_submit_to_queue(&s_front_q, &s_front_work); \
	k_work_schedule(&s_check_work, K_MSEC(CHECK_MS)); } while (0)   /* ~1 s of stock waits: off the boot path */
#else
#define FRONT_START() do { } while (0)
static int64_t stale_limit_ms(void) { return 1125; }
static bool frame_is_current_func(const struct dmm_reading *r) { return true; }
bool dmm_func_supported(enum dmm_func f) { return false; }
int dmm_func_set(enum dmm_func f) { return -ENOTSUP; }
enum dmm_func dmm_func_get(void) { return DMM_FN_DCV; }
int dmm_switch_wait(void) { return 0; }
bool dmm_settling(void) { return false; }
bool dmm_is_current_mode(void) { return false; }
uint32_t dmm_guard_refusals(int32_t *mv) { if (mv) { *mv = 0; } return 0; }
#endif

const char *dmm_func_name(enum dmm_func f)
{
	static const char * const names[DMM_FN_COUNT] = {
		[DMM_FN_DCV] = "DC V", [DMM_FN_ACV] = "AC V", [DMM_FN_MV] = "DC mV",
		[DMM_FN_OHM] = "Ohm", [DMM_FN_CONT] = "Continuity", [DMM_FN_DIODE] = "Diode",
		[DMM_FN_CAP] = "Capacitance", [DMM_FN_DCA] = "DC A",
		[DMM_FN_ACA] = "AC A", [DMM_FN_DCMA] = "DC mA", [DMM_FN_ACMA] = "AC mA",
	};

	return f < DMM_FN_COUNT ? names[f] : "?";
}

int dmm_init(void)
{
	const struct device *uart = DEVICE_DT_GET(DT_NODELABEL(usart2));

	s_status.enabled = true;
	if (!device_is_ready(uart)) {
		LOG_ERR("dmm: usart2 not ready");
		return s_status.err = -ENODEV;
	}
	int rc = uart_irq_callback_user_data_set(uart, uart_isr, NULL);

	if (rc < 0) {
		LOG_ERR("dmm: usart2 irq callback: %d", rc);
		return s_status.err = rc;
	}
	uart_irq_rx_enable(uart);
	FRONT_START();
	s_status.ok = true;
	LOG_INF("dmm: CS7721 receiver on usart2 (2400 8N1, 14-byte frames)");
	return 0;
}

const a2k_drv_t *dmm_status(void) { return &s_status; }

static bool copy_latest(uint8_t out[DMM_FRAME_LEN], uint32_t *seq)
{
	unsigned int key = irq_lock();
	uint32_t n = s_seq;

	memcpy(out, s_latest, DMM_FRAME_LEN);
	irq_unlock(key);
	if (seq) {
		*seq = n;
	}
	return n != 0;
}

int dmm_frame_get(uint8_t out[DMM_FRAME_LEN])
{
	return copy_latest(out, NULL) ? 0 : -EAGAIN;
}

int dmm_reading_get(struct dmm_reading *out, uint32_t *seq)
{
	uint8_t nib[DMM_FRAME_LEN];

	if (!copy_latest(nib, seq)) {
		return -EAGAIN;
	}
	return dmm_decode(nib, out);
}

int dmm_reading_fresh(struct dmm_reading *out, uint32_t *seq)
{
	int rc = dmm_reading_get(out, seq);

	if (rc == -EAGAIN) {
		return rc;
	}
	if (k_uptime_get() - s_latest_ms > stale_limit_ms()) {
		return -ETIMEDOUT;   /* the meter stopped sending: not a live reading */
	}
	if (dmm_settling() || (out->status != DMM_INVALID && !frame_is_current_func(out))) {
		return -ESTALE;      /* frame from before the function switch finished */
	}
	return rc;
}

void dmm_stats_get(struct dmm_stats *out)
{
	unsigned int key = irq_lock();

	*out = s_stats;
	irq_unlock(key);
}

#if defined(CONFIG_SHELL)

static int cmd_dmm(const struct shell *sh, size_t argc, char **argv)
{
	static const char * const flag_names[] = {
		"AC", "DC", "AUTO", "DIODE", "BEEP", "HOLD", "REL", "BAT",
	};
	struct dmm_reading r;
	struct dmm_stats st;
	uint8_t nib[DMM_FRAME_LEN];
	uint32_t seq;
	char text[24];

	dmm_stats_get(&st);
	shell_print(sh, "frames ok %u, resyncs %u", st.frames_ok, st.frames_bad_seq);
	int rc = dmm_reading_get(&r, &seq);

	if (rc == -EAGAIN) {
		shell_print(sh, "no frame received yet");
		return 0;
	}
	dmm_reading_format(&r, text, sizeof(text));
	shell_fprintf(sh, SHELL_NORMAL, "frame %u: %s  (count %d e%d)", seq, text, r.count, r.exp10);
	for (int i = 0; i < ARRAY_SIZE(flag_names); i++) {
		if (r.flags & BIT(i)) {
			shell_fprintf(sh, SHELL_NORMAL, " %s", flag_names[i]);
		}
	}
	shell_print(sh, "");
	dmm_frame_get(nib);
	shell_hexdump(sh, nib, sizeof(nib));
	return 0;
}

#if DT_NODE_HAS_PROP(DMM_NODE, sr_data_gpios) && DT_NODE_HAS_PROP(DMM_NODE, pwms) && defined(CONFIG_PWM)
/* dmm sr [<1|2> <byte>]: show or write a 74HC595 function/range register */
static int cmd_sr(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 3) {
		uint32_t sr, v;

		if (!a2k_parse_num(argv[1], 2, &sr) || sr < 1 || !a2k_parse_hex(argv[2], 0xFF, &v)) {
			shell_error(sh, "dmm sr: <1|2 dec> <byte hex 0..ff>");
			return -EINVAL;
		}
		dmm_sr_write(sr - 1, v);
	}
	shell_print(sh, "SR1 0x%02x  SR2 0x%02x", dmm_sr_get(0), dmm_sr_get(1));
	return 0;
}

static int cmd_dcv(const struct shell *sh, size_t argc, char **argv)
{
	dmm_dc_volts();
	shell_print(sh, "DC volts: SR1 0x%02x  SR2 0x%02x", dmm_sr_get(0), dmm_sr_get(1));
	return 0;
}

/* dmm func [n]: list functions, or select one (same path as the DMM screen, guard included) */
static int cmd_func(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 2) {
		int rc = dmm_func_set((enum dmm_func)strtoul(argv[1], NULL, 10));

		if (rc) {
			shell_error(sh, "dmm func %s: %d", argv[1], rc);
			return rc;
		}
	}
	for (int f = 0; f < DMM_FN_COUNT; f++) {
		shell_print(sh, "%c %d %s", f == dmm_func_get() ? '*' : ' ', f, dmm_func_name(f));
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_dmm,
	SHELL_CMD_ARG(sr, NULL, "sr [<1|2 dec> <byte hex>]: show/write 74HC595 register", cmd_sr, 1, 2),
	SHELL_CMD(dcv, NULL, "select DC volts (stock fw_dmm_range_set)", cmd_dcv),
	SHELL_CMD_ARG(func, NULL, "func [n dec]: list or select a DMM function", cmd_func, 1, 1),
	SHELL_SUBCMD_SET_END);
#define DMM_SUB &sub_dmm
#else
#define DMM_SUB NULL
#endif
SHELL_CMD_REGISTER(dmm, DMM_SUB, "Latest CS7721 DMM reading, flags, counters, raw frame", cmd_dmm);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_DMM */
