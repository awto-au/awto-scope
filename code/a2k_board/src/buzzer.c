#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_BUZZER) && DT_NODE_EXISTS(DT_ALIAS(buzzer))

#include <zephyr/drivers/pwm.h>
#include "a2k_board/buzzer.h"

#define MAX_BEEPS 4

static const struct pwm_dt_spec s_bz = PWM_DT_SPEC_GET(DT_ALIAS(buzzer));

/* Alternating on/off ms, starting with on; 0 ends. */
static const uint16_t s_pat[][6] = {
	[BZ_PROMPT] = { 80, 60, 80 },
	[BZ_YES]    = { 40, 40, 120 },
	[BZ_NO]     = { 300 },
	[BZ_DONE]   = { 80, 60, 80, 60, 250 },
	[BZ_ERROR]  = { 150, 80, 150, 80, 150 },
	[BZ_KEY]    = { 20 },   /* key click: audible, 60 cycles at the stock tone */
};
static uint16_t s_buf[2 * MAX_BEEPS];
static const uint16_t *s_p;
static bool s_on;

static void step_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(s_step, step_fn);

/* Square wave at the DTS period, half duty; duty 0 = silent. */
static void tone(bool on)
{
	if (pwm_is_ready_dt(&s_bz)) {
		pwm_set_dt(&s_bz, s_bz.period, on ? s_bz.period / 2 : 0);
	}
	s_on = on;
}

static void step_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	if (*s_p) {
		tone(!s_on);
		k_work_schedule(&s_step, K_MSEC(*s_p++));
	} else {
		tone(false);
	}
}

static void start(const uint16_t *p)
{
	k_work_cancel_delayable(&s_step);
	s_p = p;
	s_on = false;
	step_fn(NULL);
}

void buzzer_play(enum buzzer_tone t)
{
	start(s_pat[t]);
}

void buzzer_beep(uint16_t on_ms, uint8_t count)
{
	uint8_t n = MIN(count, MAX_BEEPS);
	unsigned int i = 0;

	for (; n && on_ms; n--) {
		s_buf[i++] = on_ms;
		s_buf[i++] = on_ms;
	}
	if (i) {
		s_buf[i - 1] = 0;
		start(s_buf);
	}
}

#endif
