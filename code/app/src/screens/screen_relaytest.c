/* Relay click test: toggles each AFE shift-register bit per channel, Dan answers by ear
 * (F1 yes, F2 no, F3 repeat, F4 abort). Maps bits to relays, awto-2000#135. */
#include "screens/screen_relaytest.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/buzzer.h"
#include "a2k_board/diag_log.h"
#include "a2k_board/fpga.h"
#include "a2k_board/stock_fpga.h"
#include "a2k_board/supervisor.h"
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <lvgl.h>

LOG_MODULE_REGISTER(aw2_relaytest, LOG_LEVEL_INF);

#define BITS 8
/* Quiet gap after the safe write so its own click (if any) is not taken for the test click. */
#define GAP_MS  400
/* Lets LVGL show "clicking now" before the click. */
#define SHOW_MS 100

enum phase { P_BUSY, P_CLICK, P_WAIT, P_DONE };
enum { R_NONE, R_YES, R_NO };

static lv_obj_t *s_scr, *s_lbl;
static uint8_t s_ch, s_bit, s_base;
static uint8_t s_res[2][BITS];
static volatile uint8_t s_phase;
static volatile bool s_dirty;
static bool s_restore;

static bool is_coil(unsigned int bit)
{
	return (FPGA_AFE_COILS >> bit) & 1;
}

static uint8_t other_coil(unsigned int bit)
{
	return FPGA_AFE_COILS & ~(1u << bit);
}

/* Value written for the step: coil bits pulse from the cleared base, others toggle. */
static uint8_t test_cfg(void)
{
	return is_coil(s_bit) ? s_base | (1u << s_bit) : s_base ^ (1u << s_bit);
}

static void work_fn(struct k_work *w);
static K_WORK_DEFINE(s_work, work_fn);

static void work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	if (s_restore) {
		stock_fpga_afe_write(1, s_base);
		stock_fpga_afe_write(2, s_base);
		return;
	}
	stock_fpga_afe_write(s_ch + 1, s_base);
	if (is_coil(s_bit)) {
		/* latching relay: pulse the other coil first so this pulse must flip it */
		stock_fpga_afe_write(s_ch + 1, s_base | other_coil(s_bit));
	}
	k_msleep(GAP_MS);
	s_phase = P_CLICK;
	s_dirty = true;
	k_msleep(SHOW_MS);
	int rc = stock_fpga_afe_write(s_ch + 1, test_cfg());

	if (rc) {
		buzzer_play(BZ_ERROR);
	}
	s_phase = P_WAIT;
	s_dirty = true;
	buzzer_play(BZ_PROMPT);
}

static void run_step(void)
{
	s_phase = P_BUSY;
	s_dirty = true;
	s_restore = false;
	k_work_submit(&s_work);
}

static void finish(void)
{
	static const char c[] = { '-', 'Y', 'n' };

	s_phase = P_DONE;
	s_dirty = true;
	s_restore = true;
	k_work_submit(&s_work);
	LOG_INF("relaytest summary (base 0x%02x; Y = click heard):", s_base);
	LOG_INF("  bit   7 6 5 4 3 2 1 0");
	for (int ch = 0; ch < 2; ch++) {
		LOG_INF("  CH%d   %c %c %c %c %c %c %c %c", ch + 1, c[s_res[ch][7]], c[s_res[ch][6]],
			c[s_res[ch][5]], c[s_res[ch][4]], c[s_res[ch][3]], c[s_res[ch][2]],
			c[s_res[ch][1]], c[s_res[ch][0]]);
	}
}

static void answer(uint8_t r)
{
	LOG_INF("relaytest CH%u bit %u (0x%02x -> 0x%02x): %s", s_ch + 1, s_bit, s_base,
		test_cfg(), r == R_YES ? "click" : "no click");
	s_res[s_ch][s_bit] = r;
	buzzer_play(r == R_YES ? BZ_YES : BZ_NO);
	if (++s_bit == BITS) {
		s_bit = 0;
		if (++s_ch == 2) {
			buzzer_play(BZ_DONE);
			finish();
			return;
		}
	}
	run_step();
}

static void draw(void)
{
	char t[420];
	int n = 0;

	s_dirty = false;
	if (s_phase == P_DONE) {
		static const char c[] = { '-', 'Y', 'n' };

		lv_obj_set_style_text_font(s_lbl, &lv_font_unscii_8, LV_PART_MAIN);
		n = snprintf(t, sizeof(t), "Relay test summary (Y = click)\n\nbit   7 6 5 4 3 2 1 0\n");
		for (int ch = 0; ch < 2; ch++) {
			n += snprintf(t + n, sizeof(t) - n, "CH%d   ", ch + 1);
			for (int b = BITS - 1; b >= 0; b--) {
				n += snprintf(t + n, sizeof(t) - n, "%c ", c[s_res[ch][b]]);
			}
			n += snprintf(t + n, sizeof(t) - n, "\n");
		}
		snprintf(t + n, sizeof(t) - n, "\nbase 0x%02x. F4 = exit", s_base);
	} else {
		lv_obj_set_style_text_font(s_lbl, lv_font_get_default(), LV_PART_MAIN);
		snprintf(t, sizeof(t), "CH%u %s bit %u  (0x%02x -> 0x%02x)\n\n%s\n\n"
			 "F1 yes  F2 no  F3 repeat  F4 abort",
			 s_ch + 1, !is_coil(s_bit) ? "line" : s_bit == 0 ? "relay coil A" : "relay coil B",
			 s_bit, s_base, test_cfg(),
			 s_phase == P_BUSY ? "getting ready..." :
			 s_phase == P_CLICK ? "clicking now" : "Did you hear a click?");
	}
	lv_label_set_text(s_lbl, t);
}

static void rt_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	uint8_t cfg;

	fpga_afe_cfg(&FPGA_AFE_DEFAULT, &cfg);
	s_base = cfg & ~FPGA_AFE_COILS;
	s_ch = 0;
	s_bit = 0;
	memset(s_res, R_NONE, sizeof(s_res));
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_black(), LV_PART_MAIN);
	lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
	s_lbl = lv_label_create(s_scr);
	lv_obj_set_style_text_color(s_lbl, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_width(s_lbl, LV_HOR_RES - 16);
	lv_obj_align(s_lbl, LV_ALIGN_TOP_LEFT, 8, 8);
	lv_screen_load(s_scr);
	LOG_INF("relaytest start, base 0x%02x", s_base);
	run_step();
}

static void rt_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_phase != P_DONE) {
		s_restore = true;
		k_work_submit(&s_work);
	}
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void rt_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	if (s_phase == P_DONE) {
		if (key == KEY_F4 || key == KEY_ENTER) {
			(void)supervisor_post(MSG_KEYPAD, DIAG_KEY_SHOW);
		}
		return;
	}
	if (s_phase != P_WAIT) {
		return;
	}
	switch (key) {
	case KEY_F1: answer(R_YES); break;
	case KEY_F2: answer(R_NO); break;
	case KEY_F3: run_step(); break;
	case KEY_F4:
		LOG_INF("relaytest aborted at CH%u bit %u", s_ch + 1, s_bit);
		buzzer_play(BZ_NO);
		finish();
		break;
	}
}

static void rt_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr && s_dirty) {
		draw();
	}
}

const a2k_screen_ops_t screen_relaytest_ops = {
	.on_enter  = rt_enter,
	.on_exit   = rt_exit,
	.on_key    = rt_key,
	.on_render = rt_render,
};

static int cmd_relaytest(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "relaytest: F1 yes, F2 no, F3 repeat, F4 abort; log via LOG_INF");
	return supervisor_post(MSG_KEYPAD, DIAG_KEY_RELAYTEST);
}
SHELL_CMD_REGISTER(relaytest, NULL, "relay click test screen (awto-2000#135)", cmd_relaytest);
