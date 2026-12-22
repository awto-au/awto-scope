/* Diag screen (awto-2000#328): Menu > Diag parks acquisition, loads the Test & Diag image, streamed by the host, into the FPGA
 * and shows a raw capture summary plus an AWG player (td_shell.c). Leaving refreshes the FPGA to the scope image in
 * config flash, restores front end / AWG and resumes acquisition. Keys: ENTER wave, UP/DN rate, F4 / LEFT exit. */
#include "screens/screen_diag.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/awg.h"
#include "a2k_board/fpga_diag.h"
#include "a2k_board/supervisor.h"
#include "a2k_board/td.h"
#include "scope_acq.h"
#include "scope_cfg.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <lvgl.h>

LOG_MODULE_REGISTER(a2k_diag, LOG_LEVEL_INF);

#define RENDER_MS 250   /* capture + stats ~10 ms; 4 Hz is readable */
#define AWG_LEN   256

enum { W_OFF, W_SINE, W_SQUARE, W_TRI, W_RAMP, N_WAVE };
static const char s_kind[N_WAVE] = { 0, 's', 'q', 't', 'r' };
static const char *const s_wave_txt[N_WAVE] = { "Off", "Sine", "Square", "Triangle", "Ramp" };
/* Sample period in bus clocks (62.5 MHz): loop = 62.5 MHz / div / AWG_LEN */
static const uint16_t s_div[] = { 16, 62, 250, 625, 6250 };

static lv_obj_t *s_scr, *s_l[8];
static bool s_hold, s_loaded, s_was_running;
static int s_wave, s_rate = 1;
static int s_err;
static uint32_t s_load_us, s_back_us;
static int64_t s_last_ms;
static struct td_stat s_st[2];
static int s_meas_rc;
static uint8_t s_ver;
static bool s_is_td;

static void set_text(lv_obj_t *l, const char *t)
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

static void apply_awg(void)
{
	if (s_loaded) {
		s_err = td_awg(s_kind[s_wave], AWG_LEN, s_div[s_rate], 2047);
	}
}

static void fmt_chan(char *b, size_t n, const char *name, const struct td_stat *t)
{
	snprintf(b, n, "%s mean %u.%03u rms %u.%02u pp %u..%u clip %u", name, t->mean_m / 1000, t->mean_m % 1000,
		 t->rms_c / 100, t->rms_c % 100, t->min, t->max, t->clip);
}

static void draw(void)
{
	char b[64];

	set_text(s_l[0], "Diag: Test & Diag image");
	if (!s_loaded) {
		snprintf(b, sizeof(b), s_err == -ENOEXEC ? "needs PC: load Diag image" : "Load failed (%d), scope image restored", s_err);
		set_text(s_l[1], b);
		return;
	}
	snprintf(b, sizeof(b), "ident %s v%u, loaded in %u.%u ms", s_is_td ? "TDG1" : "?", s_ver,
		 (unsigned)(s_load_us / 1000), (unsigned)(s_load_us % 1000) / 100);
	set_text(s_l[1], b);
	snprintf(b, sizeof(b), "AWG %s  %u S/s  loop %u Hz", s_wave_txt[s_wave], 62500000U / s_div[s_rate],
		 62500000U / s_div[s_rate] / AWG_LEN);
	set_text(s_l[2], b);
	if (s_meas_rc) {
		snprintf(b, sizeof(b), "capture error %d", s_meas_rc);
		set_text(s_l[3], b);
		return;
	}
	fmt_chan(b, sizeof(b), "A", &s_st[0]);
	set_text(s_l[3], b);
	fmt_chan(b, sizeof(b), "B", &s_st[1]);
	set_text(s_l[4], b);
	snprintf(b, sizeof(b), "A ac-rms %u.%02u cross %u   B ac-rms %u.%02u cross %u", s_st[0].ac_c / 100,
		 s_st[0].ac_c % 100, s_st[0].cross, s_st[1].ac_c / 100, s_st[1].ac_c % 100, s_st[1].cross);
	set_text(s_l[5], b);
}

static void release(void);

static void screen_diag_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
	for (int i = 0; i < 8; i++) {
		s_l[i] = lv_label_create(s_scr);
		lv_obj_set_style_text_color(s_l[i], i == 0 ? lv_color_white() : lv_color_make(0xC0, 0xC0, 0xC0), LV_PART_MAIN);
		lv_obj_set_pos(s_l[i], 8, 6 + i * 22);
		lv_label_set_text(s_l[i], "");
	}
	lv_obj_set_style_text_color(s_l[7], lv_color_make(0x80, 0x80, 0x80), LV_PART_MAIN);
	lv_obj_set_pos(s_l[7], 8, 214);
	lv_label_set_text(s_l[7], "ENTER wave  UP/DN rate  F4 exit");
	lv_screen_load(s_scr);

	if (!s_hold) {
		set_text(s_l[0], "Diag: loading image from PC ...");
		lv_refr_now(NULL);   /* fpga_diag_enter blocks until the host has streamed the image */
		s_was_running = scope_acq_running();
		s_hold = scope_acq_cal_begin() == 0;   /* stops acquisition, takes the capture hardware */
		s_err = s_hold ? fpga_diag_enter(&s_load_us) : -EBUSY;
		s_loaded = s_err == 0;
		s_wave = W_OFF;
		s_meas_rc = 0;
		if (s_loaded && td_ident(&s_ver, &s_is_td)) {
			s_loaded = false;
			s_err = -EIO;
		}
		LOG_INF("diag: enter rc %d, load %u us, TD %d v%u", s_err, s_load_us, s_is_td, s_ver);
		if (!s_loaded) {
			release();   /* the scope image is already back (enter refreshes on failure) */
		}
	}
	draw();
}

static void release(void)
{
	if (!s_hold) {
		return;
	}
	if (s_loaded) {
		(void)td_awg(0, 0, 0, 0);
		int rc = fpga_diag_exit(&s_back_us);

		LOG_INF("diag: exit rc %d, back %u us", rc, s_back_us);
		if (rc == 0) {
			(void)awg_resync();
			scope_cfg_touch();   /* front end, offsets and trigger reach the new image on the next capture */
		}
		s_loaded = false;
	}
	scope_acq_cal_end();
	if (s_was_running) {
		scope_acq_start();
	}
	s_hold = false;
}

bool screen_diag_loaded(void)
{
	return s_loaded;
}

static void screen_diag_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	release();
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void screen_diag_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case KEY_F4:
	case KEY_LEFT:
	case UI_DIAG_CLOSE:
		a2k_screen_pop();
		return;
	case KEY_ENTER:
	case UI_DIAG_WAVE:
		s_wave = (s_wave + 1) % N_WAVE;
		break;
	case KEY_UP:
	case UI_DIAG_RATE:
		s_rate = (s_rate + 1) % ARRAY_SIZE(s_div);
		break;
	case KEY_DOWN:
		s_rate = (s_rate + ARRAY_SIZE(s_div) - 1) % ARRAY_SIZE(s_div);
		break;
	default:
		return;
	}
	apply_awg();
	draw();
}

static void screen_diag_render(void *ctx)
{
	ARG_UNUSED(ctx);
	const int64_t now = k_uptime_get();

	if (!s_loaded || now - s_last_ms < RENDER_MS) {
		return;
	}
	s_last_ms = now;
	s_meas_rc = td_measure(s_st);
	draw();
}

const a2k_screen_ops_t screen_diag_ops = {
	.on_enter  = screen_diag_enter,
	.on_exit   = screen_diag_exit,
	.on_key    = screen_diag_key,
	.on_render = screen_diag_render,
};

void screen_diag_open(void)
{
	if (a2k_screen_top() != &screen_diag_ops) {
		a2k_screen_push(&screen_diag_ops, NULL);
	}
}

int screen_diag_shell(const struct shell *sh, int argc, char **argv)
{
	static const struct { const char *n; uint8_t key; } t[] = {
		{ "open", UI_DIAG_OPEN }, { "close", UI_DIAG_CLOSE }, { "wave", UI_DIAG_WAVE }, { "rate", UI_DIAG_RATE },
	};

	if (argc > 1 && !strcmp(argv[1], "status")) {
		shell_print(sh, "diag: open %d loaded %d err %d load %u us back %u us wave %s rate %u meas rc %d",
			    a2k_screen_top() == &screen_diag_ops, s_loaded, s_err, s_load_us, s_back_us, s_wave_txt[s_wave],
			    s_div[s_rate], s_meas_rc);
		for (int i = 0; i < 2; i++) {
			shell_print(sh, "  %c n %u mean_m %u rms_c %u ac_c %u min %u max %u clip %u cross %u", 'A' + i,
				    s_st[i].n, s_st[i].mean_m, s_st[i].rms_c, s_st[i].ac_c, s_st[i].min, s_st[i].max,
				    s_st[i].clip, s_st[i].cross);
		}
		return 0;
	}
	for (size_t i = 0; argc > 1 && i < ARRAY_SIZE(t); i++) {
		if (strcmp(argv[1], t[i].n) == 0) {
			return supervisor_post(MSG_KEYPAD, t[i].key);
		}
	}
	shell_error(sh, "ui diag open|close|wave|rate|status");
	return -EINVAL;
}
