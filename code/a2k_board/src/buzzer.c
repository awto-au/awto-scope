#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_BUZZER) && DT_NODE_EXISTS(DT_ALIAS(buzzer))

#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>
#include "a2k_board/buzzer.h"

LOG_MODULE_REGISTER(a2k_buzzer, LOG_LEVEL_INF);

static const struct pwm_dt_spec s_bz = PWM_DT_SPEC_GET(DT_ALIAS(buzzer));
static uint16_t s_ms;
static uint8_t s_left;   /* beeps still to start */
static bool s_on;

static void step_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(s_step, step_fn);

/* Square wave at the DTS period (stock 3030 Hz), 50 % duty; duty 0 = silent. */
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
	if (s_on) {
		tone(false);
		if (s_left) {
			k_work_schedule(&s_step, K_MSEC(s_ms));
		}
	} else if (s_left) {
		s_left--;
		tone(true);
		k_work_schedule(&s_step, K_MSEC(s_ms));
	}
}

void buzzer_beep(uint16_t on_ms, uint8_t count)
{
	if (!count || !on_ms) {
		return;
	}
	k_work_cancel_delayable(&s_step);
	s_ms = on_ms;
	s_left = count - 1;
	tone(true);
	k_work_schedule(&s_step, K_MSEC(on_ms));
}

#endif
