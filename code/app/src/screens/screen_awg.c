/* AWG screen (awto-2000#280): parameter grid, shape preview, output on/off.
 * Keys: LEFT/RIGHT pick a row, UP/DOWN change it (frequency steps grow by decade as stock),
 * ENTER cycles the step multiplier, RUN/PAUSE toggles the output, F1 next type, F3 defaults.
 * Shell `awgscreen` opens it. Settings live in a2k_board/awg.h. */
#include "screens/screen_awg.h"

#if defined(CONFIG_AW2_AWG)

#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/awg.h"
#include "fonts/aw_font_syms.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lvgl.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#define SCR_W   320
#define SCR_H   240
#define BAR_H   22
#define ROW_Y   26
#define ROW_H   20
#define KEYS_H  26
#define KEYS_Y  (SCR_H - KEYS_H)
#define PV_X    10
#define PV_W    300
#define PV_H    40
#define PV_Y    (KEYS_Y - PV_H - 6)
#define PV_N    75                 /* preview points, one per 4 px */
#define AMP_STEP_MV 10             /* x multiplier */
#define MSG_MS  3000               /* error text on screen: long enough to read */

#define C_BG    lv_color_make(0x00, 0x00, 0x00)
#define C_BAR   lv_color_make(0x50, 0x00, 0x60)
#define C_TEXT  lv_color_make(0xFF, 0xFF, 0xFF)
#define C_DIM   lv_color_make(0x90, 0x90, 0x90)
#define C_SEL   lv_color_make(0x30, 0x30, 0x70)
#define C_ON    lv_color_make(0x40, 0xFF, 0x60)
#define C_OFF   lv_color_make(0x70, 0x70, 0x70)
#define C_TRACE lv_color_make(0x00, 0xD8, 0xFF)

enum { F_TYPE, F_FREQ, F_AMP, F_OFF, F_D0, F_D1, F_D2, F_COUNT };

static const char *const k_type[A2K_AWG_TYPES] = { "Square", "Ramp", "Sine", "Trapezoid",
						   "Arb 1", "Arb 2", "Arb 3", "Arb 4" };
static const unsigned k_mult[] = { 1, 10, 100, 1000 };

static lv_obj_t *s_scr, *s_state, *s_msg, *s_name[F_COUNT], *s_val[F_COUNT], *s_selbg, *s_line, *s_pvmsg;
static lv_obj_t *s_key[4];
static lv_point_precise_t *s_pts;   /* heap while the screen is open */
static unsigned s_sel, s_mult_i;
static bool s_pv_dirty;
static uint32_t s_msg_until;

static lv_obj_t *rect(lv_obj_t *p, int x, int y, int w, int h, lv_color_t c)
{
	lv_obj_t *o = lv_obj_create(p);

	lv_obj_remove_style_all(o);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_color(o, c, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
	return o;
}

static lv_obj_t *label(lv_obj_t *p, lv_color_t c, int x, int y, const char *t)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_style_text_font(l, &aw_b16, LV_PART_MAIN);
	lv_obj_set_pos(l, x, y);
	lv_label_set_text(l, t);
	return l;
}

static void set_text(lv_obj_t *l, const char *t)   /* LVGL redraws even an unchanged string */
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

/* Rows shown for the current type; row index -> field */
static unsigned duty_rows(void)
{
	switch (awg_cfg()->type) {
	case A2K_AWG_SQUARE:
	case A2K_AWG_RAMP: return 1;
	case A2K_AWG_TRAP: return 3;
	default:           return 0;
	}
}

static unsigned row_count(void) { return F_D0 + duty_rows(); }

static void fmt_mv(char *b, size_t n, int32_t mv)
{
	const int32_t a = abs(mv);

	snprintf(b, n, "%s%d.%02d V", mv < 0 ? "-" : "", (int)(a / 1000), (int)(a % 1000) / 10);
}

static void fmt_freq(char *b, size_t n, uint32_t hz)
{
	if (hz >= 1000000) {
		snprintf(b, n, "%u.%03u MHz", (unsigned)(hz / 1000000), (unsigned)(hz % 1000000) / 1000);
	} else if (hz >= 1000) {
		snprintf(b, n, "%u.%03u kHz", (unsigned)(hz / 1000), (unsigned)(hz % 1000));
	} else {
		snprintf(b, n, "%u Hz", (unsigned)hz);
	}
}

static void row_text(unsigned f, const char **name, char *b, size_t n)
{
	const struct awg_cfg *c = awg_cfg();

	b[0] = '\0';
	switch (f) {
	case F_TYPE: *name = "Type"; snprintf(b, n, "%s", k_type[c->type]); break;
	case F_FREQ: *name = "Freq"; fmt_freq(b, n, c->freq_hz); break;
	case F_AMP: {
		char pk[16];

		*name = "Amp";
		fmt_mv(pk, sizeof(pk), c->peak_mv);
		snprintf(b, n, "%s pk  %d.%02d Vpp", pk, (int)(c->peak_mv / 500), (int)(c->peak_mv * 2 % 1000) / 10);
		break;
	}
	case F_OFF: *name = "Offset"; fmt_mv(b, n, c->off_mv); break;
	default:
		switch (c->type) {
		case A2K_AWG_SQUARE: *name = "Duty"; snprintf(b, n, "%u %%", c->sq_duty); break;
		case A2K_AWG_RAMP:   *name = "Symm"; snprintf(b, n, "%u %%", c->ramp_sym); break;
		default:
			*name = f == F_D0 ? "Rise" : f == F_D1 ? "High" : "Fall";
			snprintf(b, n, "%u %%", f == F_D0 ? c->trap_rise : f == F_D1 ? c->trap_high : c->trap_fall);
		}
	}
}

static void rebuild_preview(void)
{
	const struct awg_cfg *c = awg_cfg();
	const bool empty = A2K_AWG_IS_ARB(c->type) && !awg_arb_valid(c->type - A2K_AWG_ARB1);

	for (int i = 0; i < PV_N; i++) {
		const int v = empty ? 0 : awg_sample(i * A2K_AWG_PTS / PV_N);

		s_pts[i].x = (lv_value_precise_t)(i * (PV_W - 1) / (PV_N - 1));
		s_pts[i].y = (lv_value_precise_t)(PV_H / 2 - v * (PV_H / 2 - 2) / A2K_AWG_FULL);
	}
	lv_line_set_points(s_line, s_pts, PV_N);
	set_text(s_pvmsg, empty ? "slot empty" : "");
	s_pv_dirty = false;
}

static void show_keys(void)
{
	char b[16];
	const char *k[4] = { "TYPE", "", "DEFAULT", "" };

	snprintf(b, sizeof(b), "STEP x%u", k_mult[s_mult_i]);
	k[1] = b;
	k[3] = awg_cfg()->on ? "OUT OFF" : "OUT ON";
	for (int i = 0; i < 4; i++) {
		set_text(s_key[i], k[i]);
	}
}

static void refresh(void)
{
	char b[48];
	const char *nm;
	const unsigned rows = row_count();

	for (unsigned f = 0; f < F_COUNT; f++) {
		const bool show = f < rows;

		if (show) {
			row_text(f, &nm, b, sizeof(b));
			set_text(s_name[f], nm);
			set_text(s_val[f], b);
			lv_obj_set_hidden(s_name[f], false);
			lv_obj_set_hidden(s_val[f], false);
		} else {
			lv_obj_set_hidden(s_name[f], true);
			lv_obj_set_hidden(s_val[f], true);
		}
	}
	if (s_sel >= rows) {
		s_sel = rows - 1;
	}
	lv_obj_set_y(s_selbg, ROW_Y + s_sel * ROW_H);
	show_keys();
}

void screen_awg_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_pts = lv_malloc(PV_N * sizeof(*s_pts));
	s_scr = lv_obj_create(NULL);
	lv_obj_remove_style_all(s_scr);
	lv_obj_set_style_bg_color(s_scr, C_BG, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_scrollable(s_scr, false);

	rect(s_scr, 0, 0, SCR_W, BAR_H, C_BAR);
	label(s_scr, C_TEXT, 6, 0, LV_SYMBOL_AUDIO "  AWG");
	s_msg = label(s_scr, lv_color_make(0xFF, 0x60, 0x60), 90, 0, "");
	s_state = label(s_scr, C_OFF, SCR_W - 52, 0, "OFF");

	s_selbg = rect(s_scr, 2, ROW_Y, SCR_W - 4, ROW_H, C_SEL);
	for (unsigned f = 0; f < F_COUNT; f++) {
		s_name[f] = label(s_scr, C_DIM, 8, ROW_Y + f * ROW_H, "");
		s_val[f] = label(s_scr, C_TEXT, 90, ROW_Y + f * ROW_H, "");
	}
	lv_obj_t *pv = rect(s_scr, PV_X, PV_Y, PV_W, PV_H, lv_color_make(0x08, 0x10, 0x18));

	s_line = lv_line_create(pv);
	lv_obj_set_style_line_color(s_line, C_TRACE, LV_PART_MAIN);
	lv_obj_set_style_line_width(s_line, 1, LV_PART_MAIN);
	s_pvmsg = label(pv, C_DIM, 100, 10, "");
	rect(s_scr, 0, KEYS_Y - 1, SCR_W, 1, lv_color_make(0x50, 0x50, 0x50));
	for (int i = 0; i < 4; i++) {
		lv_obj_t *bg = rect(s_scr, i * SCR_W / 4 + 2, KEYS_Y + 2, SCR_W / 4 - 4, KEYS_H - 3,
				    lv_color_make(0xFF, 0xFF, 0xFF));

		lv_obj_set_style_radius(bg, 3, LV_PART_MAIN);
		s_key[i] = label(s_scr, lv_color_black(), i * SCR_W / 4, KEYS_Y + 2, "");
		lv_obj_set_width(s_key[i], SCR_W / 4);
		lv_obj_set_style_text_align(s_key[i], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
	}
	s_msg_until = 0;
	refresh();
	rebuild_preview();
	lv_screen_load(s_scr);
}

void screen_awg_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
	if (s_pts) {
		lv_free(s_pts);
		s_pts = NULL;
	}
}

static void note(int rc)
{
	char b[32];

	if (rc) {
		snprintf(b, sizeof(b), rc == -ENOTSUP ? "not on this FPGA" : rc == -ENODEV ? "no AWG board" :
			 rc == -ERANGE ? "out of range" : "hardware error %d", rc);
		set_text(s_msg, b);
		s_msg_until = k_uptime_get_32() + MSG_MS;
	}
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* One arrow press on the selected row. */
static int edit(int dir)
{
	const struct awg_cfg *c = awg_cfg();
	const unsigned m = k_mult[s_mult_i];
	const int step = AMP_STEP_MV * m;

	switch (s_sel) {
	case F_TYPE:
		return awg_set_type((c->type + A2K_AWG_TYPES + dir) % A2K_AWG_TYPES);
	case F_FREQ:
		return awg_set_freq(a2k_awg_freq_move(c->type, c->freq_hz, dir, m));
	case F_AMP:
		return awg_set_peak_mv(clampi(c->peak_mv + dir * step, 0, A2K_AWG_PEAK_MAX_MV - abs(c->off_mv)));
	case F_OFF: {
		const int room = A2K_AWG_PEAK_MAX_MV - c->peak_mv;

		return awg_set_offset_mv(clampi(c->off_mv + dir * step, -room, room));
	}
	default: {
		const int d = dir * (int)m;

		if (c->type == A2K_AWG_SQUARE) {
			return awg_set_square_duty(clampi(c->sq_duty + d, 1, 99));
		}
		if (c->type == A2K_AWG_RAMP) {
			return awg_set_ramp_sym(clampi(c->ramp_sym + d, 1, 99));
		}
		unsigned f[3] = { c->trap_rise, c->trap_high, c->trap_fall };
		const unsigned i = s_sel - F_D0;
		const int others = f[0] + f[1] + f[2] - f[i];

		f[i] = clampi(f[i] + d, 1, 100 - others);
		return awg_set_trap(f[0], f[1], f[2]);
	}
	}
}

void screen_awg_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	int rc = 0;

	switch (key) {
	case KEY_LEFT:  s_sel = (s_sel + row_count() - 1) % row_count(); break;
	case KEY_RIGHT: s_sel = (s_sel + 1) % row_count(); break;
	case KEY_UP:    rc = edit(1); s_pv_dirty = true; break;
	case KEY_DOWN:  rc = edit(-1); s_pv_dirty = true; break;
	case KEY_F1:
		rc = awg_set_type((awg_cfg()->type + 1) % A2K_AWG_TYPES);
		s_pv_dirty = true;
		break;
	case KEY_ENTER:
	case KEY_F2:
		s_mult_i = (s_mult_i + 1) % ARRAY_SIZE(k_mult);
		break;
	case KEY_F3:
		rc = awg_defaults();
		s_pv_dirty = true;
		break;
	case KEY_RUN:
	case KEY_F4:
		rc = awg_enable(!awg_cfg()->on);
		break;
	default:
		return;
	}
	note(rc);
	refresh();
}

void screen_awg_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_scr) {
		return;
	}
	const bool on = awg_cfg()->on;

	set_text(s_state, on ? "ON" : "OFF");
	lv_obj_set_style_text_color(s_state, on ? C_ON : C_OFF, LV_PART_MAIN);
	if (s_msg_until && (int32_t)(k_uptime_get_32() - s_msg_until) >= 0) {
		set_text(s_msg, "");
		s_msg_until = 0;
	}
	if (s_pv_dirty) {
		rebuild_preview();
	}
	show_keys();
}

static int cmd_awgscreen(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	a2k_screen_set_root(&screen_awg_ops, NULL);
	shell_print(sh, "AWG screen");
	return 0;
}
SHELL_CMD_REGISTER(awgscreen, NULL, "open the AWG screen", cmd_awgscreen);

#else   /* no AWG driver: placeholder */

#include "screens/screen_placeholder.h"
#include "a2k/ui/screen_mgr.h"
#include <lvgl.h>

static placeholder_ctx_t s_ctx;

void screen_awg_enter(void *ctx)
{
	s_ctx.ignore_key = (uint8_t)(uintptr_t)ctx;
	screen_placeholder_build(&s_ctx, LV_SYMBOL_AUDIO "  AWG", lv_color_make(0x50, 0x00, 0x60));
}

void screen_awg_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_ctx.scr) { lv_obj_delete(s_ctx.scr); s_ctx.scr = NULL; }
}

void screen_awg_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	if (screen_placeholder_key(&s_ctx, key)) { a2k_screen_pop(); }
}

void screen_awg_render(void *ctx) { ARG_UNUSED(ctx); }

#endif

const a2k_screen_ops_t screen_awg_ops = {
	.on_enter  = screen_awg_enter,
	.on_exit   = screen_awg_exit,
	.on_key    = screen_awg_key,
	.on_render = screen_awg_render,
};
