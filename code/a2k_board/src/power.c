/* Battery gauge, idle dim, auto-off, power button and standby (awto-2000#280).
 * Pin roles from the stock trace: PC1 VBUS, PB7 charger status (low = charging), PA0 power button. */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <soc.h>
#include <string.h>
#include "a2k_board/power.h"
#include "a2k_board/backlight.h"
#include "a2k_board/battery.h"
#include "a2k_board/leds.h"
#include "a2k_board/persist.h"
#include "a2k_board/supervisor.h"

LOG_MODULE_REGISTER(a2k_power, LOG_LEVEL_INF);

/* Battery voltage moves over minutes; one short ADC burst per sample period. */
#define SAMPLE_MS      2000
/* Stock low-battery threshold; 3 samples in a row (6 s) ride out load spikes. */
#define LOW_MV         3100
#define LOW_SAMPLES    3
#define COUNTDOWN_S    5
/* Stock: power button held 3 s. */
#define LONG_PRESS_MS  3000
/* Release wait before standby: the finger that held 3 s lifts within ~1.6 s; 2 s, logged on expiry. */
#define RELEASE_WAIT_MS 2000
#define HYST_MV        40
static const int16_t s_up_mv[POWER_LEVELS] = { 3450, 3650, 3800, 3950, 4100 };

extern bool g_is_renode;

static struct power_state s_st;
static int64_t s_last_act, s_next_sample, s_cd_end, s_press;
static uint8_t s_low_n;
/* With VBUS the charger output is on the divider whether or not a cell is fitted (awto-2000#376). A cell reads at least
 * LOW_MV (below it stock powers off), moves less than one gauge step and flips the charger status at most once (end of
 * charge) over the window; a floating output charges, recharges and flips it repeatedly. */
#define PRESENT_SAMPLES 8
#define STEP_MV         150   /* smallest gap in s_up_mv */
static int32_t s_win_mv[PRESENT_SAMPLES];
static uint16_t s_win_chg;    /* charging bit of the last samples, newest in bit 0 */
static uint8_t s_win_n;
static bool s_low_posted, s_btn_armed;
static void (*s_hook)(void);

static bool button_down(void) { return GPIOA->IDR & BIT(0); }

void power_set_hook(void (*fn)(void)) { s_hook = fn; }
const struct power_state *power_state(void) { return &s_st; }

void power_activity(void)
{
	s_last_act = k_uptime_get();
	if (s_st.why == POWER_WHY_IDLE) {
		s_st.why = POWER_WHY_NONE;
		s_st.off_in_s = 0;
	}
}

void power_shutdown_begin(enum power_why why)
{
	if (s_st.why == POWER_WHY_NONE || why == POWER_WHY_LOW) {
		LOG_WRN("power: shutdown in %u s, why %d (bat %d mV)", COUNTDOWN_S, why, s_st.bat_mv);
		s_st.why = why;
		s_cd_end = k_uptime_get() + (int64_t)COUNTDOWN_S * 1000;
		s_st.off_in_s = COUNTDOWN_S;
	}
}

void power_off(void)
{
	LOG_INF("power: standby");
	backlight_off();
	leds_power_set(false);
	leds_run_set(false);
	if (g_is_renode) {
		return;
	}
	int64_t until = k_uptime_get() + RELEASE_WAIT_MS;

	while (button_down()) {
		if (k_uptime_get() > until) {
			LOG_ERR("power: button still down after %d ms, entering standby anyway", RELEASE_WAIT_MS);
			break;
		}
		k_msleep(10);
	}
	(void)irq_lock();
	RCC->APB1ENR |= RCC_APB1ENR_PWREN;
	(void)RCC->APB1ENR;
	PWR->CSR |= PWR_CSR_EWUP;
	PWR->CR |= PWR_CR_CWUF | PWR_CR_PDDS;
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;
	SysTick->CTRL = 0;   /* a pending tick or IRQ would make WFI return instead of entering standby */
	SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
	for (unsigned int i = 0; i < ARRAY_SIZE(NVIC->ICER); i++) {
		NVIC->ICER[i] = 0xFFFFFFFFu;
		NVIC->ICPR[i] = 0xFFFFFFFFu;
	}
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static uint8_t level_for(int32_t mv, uint8_t cur)
{
	uint8_t n = cur;

	while (n < POWER_LEVELS && mv >= s_up_mv[n]) {
		n++;
	}
	while (n > 0 && mv < s_up_mv[n - 1] - HYST_MV) {
		n--;
	}
	return n;
}

static void sample(void)
{
#if defined(CONFIG_AW2_BATTERY)
	struct battery_info bi;
	int rc = battery_sample(&bi);

	s_st.usb = bi.vbus;
	s_st.charging = bi.charging;
	if (rc) {
		return;
	}
	if (!bi.vbus) {   /* running from the cell */
		s_win_n = 0;
		s_st.absent = false;
	} else {
		memmove(s_win_mv, s_win_mv + 1, sizeof(s_win_mv) - sizeof(s_win_mv[0]));
		s_win_mv[PRESENT_SAMPLES - 1] = bi.bat_mv;
		s_win_chg = (uint16_t)((s_win_chg << 1) | bi.charging);
		s_win_n = MIN(s_win_n + 1, PRESENT_SAMPLES);
		if (s_win_n < PRESENT_SAMPLES) {
			s_st.valid = false;   /* not decided yet */
			return;
		}
		int32_t lo = s_win_mv[0], hi = s_win_mv[0];

		for (int i = 1; i < PRESENT_SAMPLES; i++) {
			lo = MIN(lo, s_win_mv[i]);
			hi = MAX(hi, s_win_mv[i]);
		}
		const unsigned int flips = (unsigned int)__builtin_popcount((s_win_chg ^ (s_win_chg >> 1)) & ((1u << (PRESENT_SAMPLES - 1)) - 1u));
		const bool absent = lo < LOW_MV || hi - lo > STEP_MV || flips > 1;

		if (absent != s_st.absent) {
			LOG_INF("power: battery %s (lo %d hi %d mV, %u status flips)", absent ? "absent" : "present", lo, hi, flips);
		}
		s_st.absent = absent;
	}
	if (s_st.absent) {
		s_st.valid = false;
		s_st.bat_mv = 0;
		s_st.level = 0;
		s_low_n = 0;
		return;
	}
	s_st.bat_mv = bi.bat_mv;
	s_st.level = level_for(bi.bat_mv, s_st.valid ? s_st.level : 0);
	s_st.valid = true;
	if (!s_st.usb && bi.bat_mv < LOW_MV) {
		if (++s_low_n >= LOW_SAMPLES && !s_low_posted) {
			s_low_posted = supervisor_post(MSG_BATTERY_LOW, bi.bat_mv) == 0;
		}
	} else {
		s_low_n = 0;
		s_low_posted = false;
	}
#endif
}

static void idle(int64_t now)
{
	const struct persist_sys *sys = persist_sys_get();
	uint32_t dim = persist_sys_dim_s(sys), off = persist_sys_off_s(sys);
	int64_t idle_ms = now - s_last_act;

	backlight_dim(!s_st.usb && dim && idle_ms >= (int64_t)dim * 1000);
	if (!s_st.usb && off && idle_ms >= (int64_t)off * 1000) {
		power_shutdown_begin(POWER_WHY_IDLE);
	}
}

static void button(int64_t now)
{
	if (!button_down()) {
		s_btn_armed = true;   /* a button held at boot does not count */
		s_press = 0;
	} else if (s_btn_armed) {
		if (!s_press) {
			s_press = now;
		} else if (now - s_press >= LONG_PRESS_MS) {
			s_btn_armed = false;
			LOG_INF("power: button held %d ms", LONG_PRESS_MS);
			power_off();
		}
	}
}

void power_poll(void)
{
	int64_t now = k_uptime_get();

	if (now >= s_next_sample) {
		s_next_sample = now + SAMPLE_MS;
		sample();
	}
	if (s_st.why != POWER_WHY_LOW) {
		idle(now);
	}
	button(now);
	if (s_st.why != POWER_WHY_NONE) {
		int64_t left = s_cd_end - now;

		if (left <= 0) {
			power_off();
		}
		s_st.off_in_s = (uint8_t)((left + 999) / 1000);
	}
	if (s_hook) {
		s_hook();
	}
}

#if !defined(CONFIG_AW2_UFM)
/* No UFM (Renode): settings live in RAM only. */
static struct persist_sys s_sys;
static struct persist_scope_settings s_scope;

const struct persist_sys *persist_sys_get(void) { return &s_sys; }
void persist_sys_set(const struct persist_sys *s) { s_sys = *s; }
static uint8_t s_usb_mode;
uint8_t persist_usb_mode_get(void) { return s_usb_mode; }
int persist_usb_mode_set(uint8_t m) { s_usb_mode = m; return 0; }
bool persist_scope_get(struct persist_scope_settings *out) { *out = s_scope; return s_scope.valid == 1; }
int persist_save_error(void) { return 0; }
void persist_scope_set(const struct persist_scope_settings *in) { s_scope = *in; s_scope.valid = 1; }
#endif
