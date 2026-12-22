/* Calibrate screen (awto-2000#246): wiring, Run / Verify / view values / what changed, live progress, result.
 * Keys: UP/DOWN select or scroll, ENTER do, F4 back (Abort while running), LEFT back. Every action is a function
 * (act_*) that the buttons and the bench shell `ui cal <open|run|verify|show|diff|result|abort|back>` both call; the
 * shell posts virtual keys UI_CAL_* so the work runs on the UI thread. cal_run.c does the calibrating. */
#include "screens/screen_cal.h"
#include "screens/keys.h"
#ifdef CONFIG_AW2_DIAG_MODE
#include "screens/screen_diag.h"
#endif
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/supervisor.h"
#include "cal_run.h"
#include "fonts/aw_font_syms.h"
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <lvgl.h>

#define SCR_W     320
#define LIST_ROWS 13
#define ROW_PITCH 14
#define ROW_Y0    28
#define ITEM_Y0   118
#define ITEM_PITCH 22
#define RENDER_MS 200   /* progress refresh: faster than the elapsed readout resolution */

enum mode { M_HOME, M_RUN, M_LIST };
enum list_src { L_VERIFY, L_SHOW, L_DIFF };
enum item { I_RUN, I_VERIFY, I_SHOW, I_DIFF, N_ITEMS };

static const char *const s_item_txt[N_ITEMS] = { "Run calibration + verify", "Verify only", "View cal values",
						 "What changed" };
static const char *const s_wiring[] = {
	"Wire before starting:",
	"  AWG out -> CH1 and DMM V/COM",
	"  AWG out -> CH2 (optional): unwired = UNCAL",
	"Verify checks against the AWG model and",
	"DMM that made the cal, not an external",
	"reference (awto-2000#334). About 30 s.",
};

static lv_obj_t *s_scr, *s_title, *s_hint, *s_sel, *s_bar, *s_bar_fill;
static lv_obj_t *s_row[LIST_ROWS], *s_item[N_ITEMS];
static enum mode s_mode;
static enum list_src s_src;
static enum mode s_ret;       /* where Back goes from a list: M_HOME */
static bool s_have_result;    /* a run finished since boot: the result list can be shown */
static int s_cur, s_top;
static int64_t s_last_ms;
static const lv_color_t C_DIM = LV_COLOR_MAKE(0x80, 0x80, 0x80), C_TXT = LV_COLOR_MAKE(0xC0, 0xC0, 0xC0),
			C_OK = LV_COLOR_MAKE(0x00, 0xE0, 0x40), C_BAD = LV_COLOR_MAKE(0xFF, 0x40, 0x40),
			C_YEL = LV_COLOR_MAKE(0xFF, 0xE0, 0x00);

static void set_text(lv_obj_t *l, const char *t)   /* LVGL redraws even an unchanged string */
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

static lv_obj_t *mk_label(const lv_font_t *f, lv_color_t c, int x, int y)
{
	lv_obj_t *l = lv_label_create(s_scr);

	lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_pos(l, x, y);
	lv_label_set_text(l, "");
	return l;
}

static lv_obj_t *mk_box(lv_color_t c, int x, int y, int w, int h)
{
	lv_obj_t *o = lv_obj_create(s_scr);

	lv_obj_remove_style_all(o);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_color(o, c, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
	return o;
}

static void show(lv_obj_t *o, bool on)
{
	if (on) {
		lv_obj_set_hidden(o, false);
	} else {
		lv_obj_set_hidden(o, true);
	}
}

static unsigned int list_len(void)
{
	char b[64];
	unsigned int n = 0;
	bool (*f)(unsigned int, char *, size_t) = s_src == L_VERIFY ? cal_verify_line
						 : s_src == L_SHOW   ? cal_show_line : cal_diff_line;

	while (f(n, b, sizeof(b))) {
		n++;
	}
	return n;
}

static void draw_list(void)
{
	bool (*f)(unsigned int, char *, size_t) = s_src == L_VERIFY ? cal_verify_line
						 : s_src == L_SHOW   ? cal_show_line : cal_diff_line;
	char b[64];

	for (int i = 0; i < LIST_ROWS; i++) {
		if (!f((unsigned int)(s_top + i), b, sizeof(b))) {
			b[0] = '\0';
		}
		set_text(s_row[i], b);
		lv_obj_set_style_text_color(s_row[i], strstr(b, "FAIL") ? C_BAD : C_TXT, LV_PART_MAIN);
	}
}

static void draw_home(void)
{
	lv_obj_set_style_text_color(s_title, lv_color_white(), LV_PART_MAIN);
	set_text(s_title, "Calibrate");
	for (int i = 0; i < LIST_ROWS; i++) {
		set_text(s_row[i], i < (int)ARRAY_SIZE(s_wiring) ? s_wiring[i] : "");
		lv_obj_set_style_text_color(s_row[i], i == 0 ? C_YEL : C_TXT, LV_PART_MAIN);
	}
	for (int i = 0; i < N_ITEMS; i++) {
		set_text(s_item[i], s_item_txt[i]);
		lv_obj_set_pos(s_item[i], 8, ITEM_Y0 + i * ITEM_PITCH);
		show(s_item[i], true);
	}
	lv_obj_set_y(s_sel, ITEM_Y0 + s_cur * ITEM_PITCH - 2);
	show(s_sel, true);
	show(s_bar, false);
	set_text(s_hint, "UP/DN select  ENTER go  F4 back");
}

static void draw_run(void)
{
	struct cal_progress p;
	char b[64];
	const char *name;
	uint32_t ms;

	cal_run_progress(&p);
	set_text(s_title, p.verify_only ? "Verifying..." : "Calibrating...");
	snprintf(b, sizeof(b), "Stage %u/%u: %s", p.stage_no, p.stage_n, p.stage);
	set_text(s_item[0], b);
	set_text(s_item[1], p.step);
	snprintf(b, sizeof(b), "Elapsed %u.%u s", (unsigned)(p.elapsed_ms / 1000), (unsigned)(p.elapsed_ms % 1000) / 100);
	set_text(s_item[2], b);
	lv_obj_set_width(s_bar_fill, p.stage_n ? (SCR_W - 16) * (p.stage_no ? p.stage_no - 1 : 0) / p.stage_n : 0);
	for (int i = 0; i < LIST_ROWS; i++) {
		if (i >= 8 && cal_stage_time((unsigned int)(i - 8), &name, &ms)) {
			snprintf(b, sizeof(b), "%-14s %u.%03u s", name, (unsigned)(ms / 1000), (unsigned)(ms % 1000));
		} else {
			b[0] = '\0';
		}
		set_text(s_row[i], b);
		lv_obj_set_style_text_color(s_row[i], C_DIM, LV_PART_MAIN);
	}
}

static void enter_mode(enum mode m)
{
	s_mode = m;
	s_top = 0;
	for (int i = 0; i < N_ITEMS; i++) {
		show(s_item[i], false);
		lv_obj_set_style_text_color(s_item[i], lv_color_white(), LV_PART_MAIN);
	}
	show(s_sel, false);
	show(s_bar, false);
	for (int i = 0; i < LIST_ROWS; i++) {
		lv_obj_set_pos(s_row[i], 8, ROW_Y0 + i * ROW_PITCH);
	}
	switch (m) {
	case M_HOME:
		draw_home();
		break;
	case M_RUN:
		for (int i = 0; i < 3; i++) {
			lv_obj_set_pos(s_item[i], 8, 36 + i * 26);
			show(s_item[i], true);
		}
		show(s_bar, true);
		lv_obj_set_style_text_color(s_title, lv_color_white(), LV_PART_MAIN);
		set_text(s_hint, "F4 / ENTER: Abort");
		draw_run();
		break;
	case M_LIST: {
		char b[64];
		struct cal_progress p;

		cal_run_progress(&p);
		if (s_src == L_VERIFY) {
			const bool ok = strncmp(cal_verify_msg(), "PASS", 4) == 0;

			snprintf(b, sizeof(b), "%s  %u.%u s", ok ? "PASS" : "FAIL", (unsigned)(p.elapsed_ms / 1000),
				 (unsigned)(p.elapsed_ms % 1000) / 100);
			lv_obj_set_style_text_color(s_title, ok ? C_OK : C_BAD, LV_PART_MAIN);
			set_text(s_title, b);
			set_text(s_hint, p.verify_only ? "UP/DN scroll  F2 Values  F4 Back"
						       : "UP/DN scroll  F1 Changes  F2 Values  F4 Back");
		} else {
			lv_obj_set_style_text_color(s_title, lv_color_white(), LV_PART_MAIN);
			set_text(s_title, s_src == L_SHOW ? "Cal values" : "What changed");
			set_text(s_hint, "UP/DN scroll  F4 Back");
		}
		draw_list();
		break;
	}
	}
}

/* ---- actions: the buttons and the bench shell both come through these ---- */

static void act_open_list(enum list_src src, enum mode ret)
{
	s_src = src;
	s_ret = ret;
	enter_mode(M_LIST);
}

static void act_show(void) { act_open_list(L_SHOW, s_mode == M_LIST && s_src == L_VERIFY ? M_LIST : M_HOME); }
static void act_diff(void) { act_open_list(L_DIFF, s_mode == M_LIST && s_src == L_VERIFY ? M_LIST : M_HOME); }

static void act_result(void)
{
	if (s_have_result) {
		act_open_list(L_VERIFY, M_HOME);
	}
}

static void act_start(bool verify_only)
{
	if (s_mode == M_RUN || cal_run_active()) {
		return;
	}
	if ((verify_only ? cal_verify_start() : cal_run_start(0)) == 0) {
		enter_mode(M_RUN);
	}
}

static void act_abort(void)
{
	if (cal_run_active()) {
		cal_run_abort();
		set_text(s_hint, "Aborting...");
	}
}

static void act_back(void)
{
	if (s_mode == M_RUN) {
		act_abort();   /* cannot leave a running cal */
	} else if (s_mode == M_LIST && s_ret == M_LIST) {
		act_open_list(L_VERIFY, M_HOME);
	} else if (s_mode == M_LIST) {
		enter_mode(M_HOME);
	} else {
		a2k_screen_pop();
	}
}

static void act_select(void)
{
	switch (s_cur) {
	case I_RUN:    act_start(false); break;
	case I_VERIFY: act_start(true); break;
	case I_SHOW:   act_show(); break;
	default:       act_diff(); break;
	}
}

/* ---- screen ---- */

void screen_cal_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

	s_sel = mk_box(lv_color_make(0x30, 0x30, 0x70), 4, 0, SCR_W - 8, ITEM_PITCH - 2);
	s_bar = mk_box(lv_color_make(0x30, 0x30, 0x30), 8, 130, SCR_W - 16, 12);
	s_bar_fill = lv_obj_create(s_bar);
	lv_obj_remove_style_all(s_bar_fill);
	lv_obj_set_size(s_bar_fill, 0, 12);
	lv_obj_set_style_bg_color(s_bar_fill, C_OK, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_bar_fill, LV_OPA_COVER, LV_PART_MAIN);
	s_title = mk_label(&aw_b16, lv_color_white(), 8, 4);
	for (int i = 0; i < LIST_ROWS; i++) {
		s_row[i] = mk_label(&aw_s12, C_TXT, 8, ROW_Y0 + i * ROW_PITCH);
	}
	for (int i = 0; i < N_ITEMS; i++) {
		s_item[i] = mk_label(&aw_b16, lv_color_white(), 8, ITEM_Y0 + i * ITEM_PITCH);
	}
	s_hint = mk_label(&aw_s12, C_DIM, 8, 224);
	lv_screen_load(s_scr);
	s_last_ms = k_uptime_get();
	if (cal_run_active()) {   /* started over SCPI or shell: show it */
		enter_mode(M_RUN);
	} else {
		enter_mode(M_HOME);
	}
}

void screen_cal_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void scroll(int d)
{
	const int max = MAX(0, (int)list_len() - LIST_ROWS);

	s_top = CLAMP(s_top + d, 0, max);
	draw_list();
}

void screen_cal_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case UI_CAL_RUN:    act_start(false); return;
	case UI_CAL_VERIFY: act_start(true); return;
	case UI_CAL_SHOW:   act_show(); return;
	case UI_CAL_DIFF:   act_diff(); return;
	case UI_CAL_RESULT: act_result(); return;
	case UI_CAL_ABORT:  act_abort(); return;
	case UI_CAL_BACK:   act_back(); return;
	default: break;
	}
	if (s_mode == M_RUN) {
		if (key == KEY_F4 || key == KEY_ENTER) {
			act_abort();
		}
		return;
	}
	if (s_mode == M_HOME) {
		switch (key) {
		case KEY_UP:    s_cur = (s_cur + N_ITEMS - 1) % N_ITEMS; draw_home(); break;
		case KEY_DOWN:  s_cur = (s_cur + 1) % N_ITEMS; draw_home(); break;
		case KEY_ENTER: act_select(); break;
		case KEY_F4:
		case KEY_LEFT:  act_back(); break;
		default: break;
		}
		return;
	}
	switch (key) {   /* M_LIST */
	case KEY_UP:    scroll(-1); break;
	case KEY_DOWN:  scroll(1); break;
	case KEY_F1: {
		struct cal_progress p;

		cal_run_progress(&p);
		if (s_src == L_VERIFY && !p.verify_only) {
			act_diff();
		}
		break;
	}
	case KEY_F2:    act_show(); break;
	case KEY_F4:
	case KEY_LEFT:  act_back(); break;
	default: break;
	}
}

void screen_cal_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_mode != M_RUN || k_uptime_get() - s_last_ms < RENDER_MS) {
		return;
	}
	s_last_ms = k_uptime_get();
	if (cal_run_active()) {
		draw_run();
		return;
	}
	s_have_result = true;
	switch (cal_run_state()) {
	case CAL_DONE:
		act_open_list(L_VERIFY, M_HOME);
		break;
	default:   /* failed or aborted: show the record that is stored now */
		act_open_list(L_SHOW, M_HOME);
		set_text(s_title, cal_run_state() == CAL_ABORTED ? "Aborted: stored cal" : "Failed: stored cal");
		lv_obj_set_style_text_color(s_title, C_BAD, LV_PART_MAIN);
		break;
	}
}

const a2k_screen_ops_t screen_cal_ops = {
	.on_enter  = screen_cal_enter,
	.on_exit   = screen_cal_exit,
	.on_key    = screen_cal_key,
	.on_render = screen_cal_render,
};

void screen_cal_open(void)
{
	if (a2k_screen_top() != &screen_cal_ops) {
		a2k_screen_push(&screen_cal_ops, NULL);
	}
}

#if defined(CONFIG_SHELL)
/* `ui cal <open|run|verify|show|diff|result|abort|back>`: bench path, no keypad. Posts the virtual key the action's
 * button handler takes; anything but `open` and `back` opens the screen first. */
static int cmd_ui_cal(const struct shell *sh, size_t argc, char **argv)
{
	static const struct { const char *n; uint8_t key; } t[] = {
		{ "open", UI_CAL_OPEN }, { "run", UI_CAL_RUN }, { "verify", UI_CAL_VERIFY }, { "show", UI_CAL_SHOW },
		{ "diff", UI_CAL_DIFF }, { "result", UI_CAL_RESULT }, { "abort", UI_CAL_ABORT }, { "back", UI_CAL_BACK },
	};

	for (size_t i = 0; argc > 1 && i < ARRAY_SIZE(t); i++) {
		if (strcmp(argv[1], t[i].n) == 0) {
			if (t[i].key != UI_CAL_OPEN && t[i].key != UI_CAL_BACK) {
				(void)supervisor_post(MSG_KEYPAD, UI_CAL_OPEN);
			}
			return supervisor_post(MSG_KEYPAD, t[i].key);
		}
	}
	shell_error(sh, "ui cal open|run|verify|show|diff|result|abort|back");
	return -EINVAL;
}
#ifdef CONFIG_AW2_DIAG_MODE
static int cmd_ui_diag(const struct shell *sh, size_t argc, char **argv)
{
	return screen_diag_shell(sh, argc, argv);
}
#endif
SHELL_STATIC_SUBCMD_SET_CREATE(sub_ui, SHELL_CMD_ARG(cal, NULL, "cal <cmd>: cal screen actions", cmd_ui_cal, 2, 0),
#ifdef CONFIG_AW2_DIAG_MODE
			       SHELL_CMD_ARG(diag, NULL, "diag <open|close|wave|rate|status>: Diag screen", cmd_ui_diag, 2, 0),
#endif
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(ui, &sub_ui, "UI actions without the keypad", NULL);
#endif
