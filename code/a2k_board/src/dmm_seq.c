#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM)

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>
#include "a2k_board/dmm.h"
#include "dmm_priv.h"

#ifdef DMM_HAS_FRONT
LOG_MODULE_DECLARE(a2k_dmm);

/* ── front end: isolated-side drive + 74HC595 function/range registers ──────────
 * Stock bring-up on first DMM entry (fw_dmm_tim4_tone_init, fw_dmm_pulse_bit7,
 * fw_dmm_range_set; awto-2000#239). No CS7721 frames arrive without it. */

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
/* Stock pace per clock phase and latch pulse; faster gives no frames (code-facts-board.md).
 * The 595s likely sit behind slow optocouplers (U600). */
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

int dmm_front_init(void)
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
	/* Stock duty: CCR3 = 300 of ARR 650 in PWM2 mode -> high for 351 / 651 counts */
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

void dmm_run_func(enum dmm_func f)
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
			uint8_t nib[DMM_FRAME_LEN] = { 0 };

			dmm_frame_get(nib);
			if (nib[0] & st->val) {
				select_pulse();
			}
		}
		k_msleep(st->ms);
	}
}

bool dmm_seq_supported(enum dmm_func f)
{
	return f < DMM_FN_COUNT && s_func_seq[f].n;
}


#endif /* DMM_HAS_FRONT */

#endif /* CONFIG_AW2_DMM */
