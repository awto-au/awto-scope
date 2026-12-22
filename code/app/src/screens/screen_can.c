/* CAN screen (awto-2000#391): frame list + bus health page. Menu > CAN loads the CAN image, leaving restores the scope.
 * Keys: ENTER page, F1 rate, F2 input, F3 find, F4 / LEFT exit. */
#include "screens/screen_can.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "can_mode.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <lvgl.h>

#define ROWS      14
#define RENDER_MS 200   /* 5 Hz: a frame list, readable at that rate */
#define HEALTH_MS 1000  /* a health run takes two snapshots (tens of ms) */

static lv_obj_t *s_scr, *s_l[ROWS];
static int s_page, s_err;
static int64_t s_last_ms, s_health_ms;
static char s_msg[96];
static struct can_health s_h;
static const char *const s_in[] = { "diff", "CH1", "CH2" };
static const char *const s_rate[] = { "1M", "500k", "250k", "125k", "auto" };
static unsigned int s_rate_sel = CAN_RATE_AUTO;

static void set_text(lv_obj_t *l, const char *t)
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

static void draw_frames(void)
{
	struct can_stats s;
	char b[80];

	can_stats(&s);
	snprintf(b, sizeof(b), "CAN %s %s%s  ok %u err %u", s_in[can_input()], s_rate[s_rate_sel == CAN_RATE_AUTO ? 4 : s.rate],
		 s_rate_sel == CAN_RATE_AUTO ? (s.locked ? " (auto, locked)" : " (auto, scanning)") : "", s.ok, s.err);
	set_text(s_l[0], b);
	snprintf(b, sizeof(b), "lost: fpga %u ring %u   %s", s.fpga_drop, s.ring_lost, s_msg);
	set_text(s_l[1], b);
	for (unsigned int i = 0; i < ROWS - 3; i++) {
		struct a2k_can_frame f;

		if (can_frame_at(i, &f)) {
			can_frame_line(b, sizeof(b), &f);
		} else {
			b[0] = 0;
		}
		set_text(s_l[2 + i], b);
	}
}

static void draw_health(void)
{
	char b[80];

	if (s_h.rc) {
		set_text(s_l[0], "Bus health: no edge");
		for (int i = 1; i < ROWS - 1; i++) {
			set_text(s_l[i], "");
		}
		return;
	}
	snprintf(b, sizeof(b), "Bus health  input %s  bit %d ns", s_in[s_h.input], s_h.bit_ns);
	set_text(s_l[0], b);
	snprintf(b, sizeof(b), "H rec %d..%d dom %d..%d mV", s_h.h_rec[0], s_h.h_rec[2], s_h.h_dom[0], s_h.h_dom[2]);
	set_text(s_l[1], b);
	snprintf(b, sizeof(b), "L rec %d..%d dom %d..%d mV", s_h.l_rec[0], s_h.l_rec[2], s_h.l_dom[0], s_h.l_dom[2]);
	set_text(s_l[2], s_h.input == CAN_IN_DIFF ? b : "");
	snprintf(b, sizeof(b), "Vdiff rec %d dom %d  CM %d / %d mV", s_h.vd_rec, s_h.vd_dom, s_h.cm_rec, s_h.cm_dom);
	set_text(s_l[3], s_h.input == CAN_IN_DIFF ? b : "");
	snprintf(b, sizeof(b), "rise %d fall %d skew %d ns  over %d mV", s_h.rise_ns, s_h.fall_ns, s_h.skew_ns, s_h.over_h_mv);
	set_text(s_l[4], b);
	for (unsigned int i = 0; i < CAN_NCHK; i++) {
		if (i < s_h.nchk) {
			snprintf(b, sizeof(b), "%-21s %5d  %s", s_h.chk[i].name, s_h.chk[i].val, s_h.chk[i].res == 1 ? "PASS" : "FAIL");
		} else {
			b[0] = 0;
		}
		set_text(s_l[5 + i], b);
	}
}

static void draw(void)
{
	if (s_err) {
		snprintf(s_msg, sizeof(s_msg), s_err == -ENOEXEC ? "needs PC: load CAN image" : "load failed (%d)", s_err);
		set_text(s_l[0], s_msg);
		return;
	}
	if (s_page) {
		draw_health();
	} else {
		draw_frames();
	}
}

static void screen_can_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
	for (int i = 0; i < ROWS; i++) {
		s_l[i] = lv_label_create(s_scr);
		lv_obj_set_style_text_font(s_l[i], &aw_s12, LV_PART_MAIN);
		lv_obj_set_style_text_color(s_l[i], i == 0 ? lv_color_white() : lv_color_make(0xC0, 0xC0, 0xC0), LV_PART_MAIN);
		lv_obj_set_pos(s_l[i], 4, 4 + i * 15);
		lv_label_set_text(s_l[i], "");
	}
	lv_obj_set_style_text_color(s_l[ROWS - 1], lv_color_make(0x80, 0x80, 0x80), LV_PART_MAIN);
	lv_obj_set_pos(s_l[ROWS - 1], 4, 222);
	lv_label_set_text(s_l[ROWS - 1], "ENTER page F1 rate F2 in F3 find F4 exit");
	lv_screen_load(s_scr);
	s_page = 0;
	s_msg[0] = 0;
	set_text(s_l[0], "loading image from PC ...");
	lv_refr_now(NULL);   /* can_open blocks until the host has streamed the image */
	s_err = can_open();
	s_rate_sel = CAN_RATE_AUTO;
	draw();
}

static void screen_can_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	can_close();
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void screen_can_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case KEY_F4:
	case KEY_LEFT:
	case UI_CAN_CLOSE:
		a2k_screen_pop();
		return;
	case KEY_ENTER:
	case UI_CAN_PAGE:
		s_page = !s_page;
		s_health_ms = 0;
		break;
	case KEY_F1:
		s_rate_sel = (s_rate_sel + 1) % (CAN_RATE_AUTO + 1);
		can_set_rate(s_rate_sel);
		break;
	case KEY_F2:
		can_set_input((can_input() + 1) % CAN_IN_N);
		break;
	case KEY_F3:
		snprintf(s_msg, sizeof(s_msg), "finding...");
		draw();
		can_find(s_msg, sizeof(s_msg));
		s_rate_sel = CAN_RATE_AUTO;
		break;
	default:
		return;
	}
	draw();
}

static void screen_can_render(void *ctx)
{
	ARG_UNUSED(ctx);
	const int64_t now = k_uptime_get();

	if (s_err || now - s_last_ms < RENDER_MS) {
		return;
	}
	s_last_ms = now;
	if (s_page && now - s_health_ms >= HEALTH_MS) {
		s_health_ms = now;
		can_health(&s_h);
	}
	draw();
}

const a2k_screen_ops_t screen_can_ops = {
	.on_enter  = screen_can_enter,
	.on_exit   = screen_can_exit,
	.on_key    = screen_can_key,
	.on_render = screen_can_render,
};

void screen_can_open(void)
{
	if (a2k_screen_top() != &screen_can_ops) {
		a2k_screen_push(&screen_can_ops, NULL);
	}
}
