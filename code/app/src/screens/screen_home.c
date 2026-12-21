/* System info (Menu > System info): one page of identity and live state. CONFIG_AW2_KEY_TEST adds
 * pin/FPGA annunciators (GPIOx_IDR, valid in any pin mode but analog; roles per awto-2000#238)
 * and the bench log. "--" = no data. */
#include "screens/screen_home.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/battery.h"
#include "a2k_board/power.h"
#include "a2k_board/persist.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/unit_id.h"
#include "screens/dmm_text.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <lvgl.h>
#if defined(CONFIG_AW2_KEY_TEST)
#include "a2k_board/diag_log.h"
#endif

#define REFRESH_MS 500   /* readable update rate; values change slower than this */

enum { R_MODEL, R_SN, R_UID, R_FW, R_FPGA, R_DMM, R_CH, R_AWG, R_PWR, R_MCU, N_ROWS };
static const char *const s_row_name[N_ROWS] = {
	"Model", "Serial", "MCU UID", "Firmware", "FPGA", "DMM", "CH1/CH2", "AWG", "Battery", "MCU",
};
#ifndef AW2_FW_STR
#define AW2_FW_STR "unknown"
#endif
#define VAL_LEN 40
static char (*s_val)[VAL_LEN];   /* heap-allocated while the screen is open */
static lv_obj_t *s_scr, *s_vlbl[N_ROWS];
static int64_t s_next;

/* Diag: aw_s12 rows and log; negative line_space packs its line to 13 px */
#if defined(CONFIG_AW2_KEY_TEST)
#define ROW_FONT (&aw_s12)
#define VAL_X    64
#define ROW_H    13
#define LOG_LINE_H 13
#else
#define ROW_FONT (&aw_b16)
#define VAL_X    96
#define ROW_H    17
#endif

#if defined(CONFIG_AW2_KEY_TEST)
#define GPIO_IDR(port) (*(volatile uint32_t *)(0x40010808u + 0x400u * (port)))
enum { PA, PB, PC, PD, PE };
static const struct {
	const char *name;
	uint8_t port, pin;
} s_pins[] = {
	{ "BRD", PE, 1 },   { "SSPI", PB, 4 }, { "PB15", PB, 15 }, { "PC2", PC, 2 },
	{ "PB7", PB, 7 },   { "PC0", PC, 0 },  { "PB9", PB, 9 },   { "PA2", PA, 2 },
	{ "PA1", PA, 1 },   { "PC1", PC, 1 },  { "PWR", PA, 0 },   { "USB+", PC, 15 },
	{ "RUN", PE, 5 },   { "HOLD", PE, 3 },
};
static const struct {
	const char *name;
	uint8_t mask;
} s_fbits[] = { { "DONE", BIT(1) }, { "AWG", BIT(6) }, { "B0", BIT(0) } };
#define N_PINS  ARRAY_SIZE(s_pins)
#define N_FBITS ARRAY_SIZE(s_fbits)
#define N_TAGS  (N_PINS + N_FBITS + 1)   /* + status byte */
#define PER_ROW 6
#define TAG_H   14
static lv_obj_t *s_tag[N_TAGS], *s_log;
static lv_style_t st_tag, st_on, st_off, st_unk;
static char s_fpga_tag[12];
#define S_TEXT_LEN (DIAG_LOG_LINES * (DIAG_LOG_COLS + 1) + 1)
static char *s_text;   /* heap-allocated while the screen is open */
static uint32_t s_seq;
static int s_log_lines;   /* lines that fit under the summary */

static void styles_init(void)
{
	static bool done;

	if (done) {
		return;
	}
	done = true;
	lv_style_init(&st_tag);
	lv_style_set_bg_opa(&st_tag, LV_OPA_COVER);
	lv_style_set_radius(&st_tag, 2);
	lv_style_set_pad_left(&st_tag, 2);
	lv_style_set_text_font(&st_tag, &aw_s12);
	lv_style_init(&st_on);
	lv_style_set_bg_color(&st_on, lv_color_make(0x20, 0xC0, 0x40));
	lv_style_set_text_color(&st_on, lv_color_black());
	lv_style_init(&st_off);
	lv_style_set_bg_color(&st_off, lv_color_make(0x30, 0x30, 0x30));
	lv_style_set_text_color(&st_off, lv_color_white());
	lv_style_init(&st_unk);
	lv_style_set_bg_color(&st_unk, lv_color_make(0x60, 0x40, 0x00));
	lv_style_set_text_color(&st_unk, lv_color_white());
}

static void tag_set(int i, int on)   /* 1, 0, or -1 = unknown */
{
	lv_obj_remove_style(s_tag[i], &st_on, LV_PART_MAIN);
	lv_obj_remove_style(s_tag[i], &st_off, LV_PART_MAIN);
	lv_obj_remove_style(s_tag[i], &st_unk, LV_PART_MAIN);
	lv_obj_add_style(s_tag[i], on < 0 ? &st_unk : on ? &st_on : &st_off, LV_PART_MAIN);
}

static int diag_build(lv_obj_t *scr)
{
	const int w = LV_HOR_RES / PER_ROW;

	styles_init();
	for (int i = 0; i < N_TAGS; i++) {
		lv_obj_t *t = lv_label_create(scr);

		lv_obj_add_style(t, &st_tag, LV_PART_MAIN);
		lv_obj_set_pos(t, (i % PER_ROW) * w + 1, (i / PER_ROW) * (TAG_H + 1));
		lv_obj_set_size(t, w - 2, TAG_H);
		lv_label_set_text_static(t, i < N_PINS ? s_pins[i].name
					 : i < N_PINS + N_FBITS ? s_fbits[i - N_PINS].name : s_fpga_tag);
		s_tag[i] = t;
	}
	return ((N_TAGS + PER_ROW - 1) / PER_ROW) * (TAG_H + 1) + 2;
}

static void diag_log_build(lv_obj_t *scr, int y)
{
	s_log = lv_label_create(scr);
	lv_obj_set_style_text_font(s_log, &aw_s12, LV_PART_MAIN);
	lv_obj_set_style_text_line_space(s_log, LOG_LINE_H - lv_font_get_line_height(&aw_s12), LV_PART_MAIN);
	lv_obj_set_style_text_color(s_log, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_pos(s_log, 0, y);
	lv_obj_set_size(s_log, LV_HOR_RES, LV_VER_RES - y);
	lv_label_set_long_mode(s_log, LV_LABEL_LONG_CLIP);
	lv_label_set_text_static(s_log, "");
	s_log_lines = (LV_VER_RES - y) / LOG_LINE_H;
	s_seq = 0;
}

static void diag_refresh(void)
{
	for (int i = 0; i < N_PINS; i++) {
		tag_set(i, !!(GPIO_IDR(s_pins[i].port) & BIT(s_pins[i].pin)));
	}
	int st = diag_fpga_status_get();

	for (int i = 0; i < N_FBITS; i++) {
		tag_set(N_PINS + i, st < 0 ? -1 : !!(st & s_fbits[i].mask));
	}
	snprintf(s_fpga_tag, sizeof(s_fpga_tag), st < 0 ? "ST --" : "ST %02x", st);
	lv_label_set_text_static(s_tag[N_TAGS - 1], s_fpga_tag);
	tag_set(N_TAGS - 1, st < 0 ? -1 : 0);

	/* newest lines at the bottom: the label clips, so show only the tail that fits */
	uint32_t seq = diag_log_copy(s_text, S_TEXT_LEN);

	if (seq != s_seq) {
		const char *tail = s_text + strlen(s_text);
		int n = 0;

		while (tail > s_text && n < s_log_lines) {
			if (*--tail == '\n' && ++n == s_log_lines) {
				tail++;
			}
		}
		s_seq = seq;
		lv_label_set_text_static(s_log, tail);
	}
}
#endif /* CONFIG_AW2_KEY_TEST */

static void fmt_mv(char *b, size_t n, unsigned int mv)
{
	if (mv >= 1000) {
		snprintf(b, n, "%uV", mv / 1000);
	} else {
		snprintf(b, n, "%umV", mv);
	}
}

static void fill_channels(char *out, size_t n)
{
	char part[2][14] = { "--", "--" };

	for (unsigned int ch = 0; ch < 2; ch++) {
		struct fpga_afe a;

		if (fpga_afe_get(ch, &a) == 0 && a.mv_per_div) {
			char v[8];

			fmt_mv(v, sizeof(v), a.mv_per_div);
			snprintf(part[ch], sizeof(part[ch]), "%s %s", v, a.dc ? "DC" : "AC");
		}
	}
	const bool u0 = !persist_cal_scope_ok(0), u1 = !persist_cal_scope_ok(1);

	snprintf(out, n, "%s / %s%s", part[0], part[1], u0 && u1 ? "  UNCAL" : u0 ? "  UNCAL 1" : u1 ? "  UNCAL 2" : "");
}

static void fill_values(void)
{
	struct dmm_reading r;
	uint32_t seq;
	char dmm[24];

	snprintf(s_val[R_MODEL], VAL_LEN, "%s", unit_id_model());
	snprintf(s_val[R_SN], VAL_LEN, "%.30s", unit_id_serial_valid() ? unit_id_hantek_serial() : "--");
	const uint8_t *u = unit_id_uid();

	snprintf(s_val[R_UID], VAL_LEN, "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x", u[0], u[1],
		 u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11]);
	if (dmm_reading_fresh(&r, &seq) == 0) {
		dmm_reading_text(&r, dmm, sizeof(dmm));
		snprintf(s_val[R_DMM], VAL_LEN, "%s", dmm);
	} else {
		snprintf(s_val[R_DMM], VAL_LEN, "-- (no meter frames)");
	}
	fill_channels(s_val[R_CH], VAL_LEN);
	snprintf(s_val[R_AWG], VAL_LEN, "%s", unit_id_awg_present() > 0 ? "fitted" : "--");
	struct battery_info bi = { 0 };
	int brc = -ENOTSUP;
#if defined(CONFIG_AW2_BATTERY)
	brc = battery_sample(&bi);
#endif
	const struct power_state *ps = power_state();
	char usb[24];

	snprintf(usb, sizeof(usb), "%s %u/%d", bi.charging ? "USB chg" : bi.vbus ? "USB full" : "bat",
		 ps->level, POWER_LEVELS);
	if (ps->absent) {
		snprintf(s_val[R_PWR], VAL_LEN, "no battery  USB");
	} else if (!ps->valid) {
		snprintf(s_val[R_PWR], VAL_LEN, "--  %s", bi.vbus ? "USB" : "bat");
	} else if (brc == 0) {
		snprintf(s_val[R_PWR], VAL_LEN, "%d.%02d V  %s", bi.bat_mv / 1000, bi.bat_mv % 1000 / 10, usb);
	} else {
		snprintf(s_val[R_PWR], VAL_LEN, "--  %s", usb);
	}
	snprintf(s_val[R_FPGA], VAL_LEN, "%s", fpga_status()->ok ? "aw2_gateware" : "no aw2_gateware");
	snprintf(s_val[R_FW], VAL_LEN, "aw2 %s", AW2_FW_STR);
	uint32_t s = k_uptime_seconds();

	if (brc == 0) {
		snprintf(s_val[R_MCU], VAL_LEN, "~%d\xc2\xb0" "C %d.%02dV up %u:%02u:%02u", bi.temp_c10 / 10,
			 bi.vdda_mv / 1000, bi.vdda_mv % 1000 / 10, s / 3600, s / 60 % 60, s % 60);
	} else {
		snprintf(s_val[R_MCU], VAL_LEN, "--\xc2\xb0" "C  up %u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
	}
	for (int i = 0; i < N_ROWS; i++) {
		lv_label_set_text_static(s_vlbl[i], s_val[i]);
	}
}

static void home_enter(void *ctx)
{
	int y = 2;

	ARG_UNUSED(ctx);
	s_val = lv_malloc_zeroed(N_ROWS * VAL_LEN);
#if defined(CONFIG_AW2_KEY_TEST)
	s_text = lv_malloc_zeroed(S_TEXT_LEN);
#endif
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_black(), LV_PART_MAIN);
#if defined(CONFIG_AW2_KEY_TEST)
	y = diag_build(s_scr);
#endif
	for (int i = 0; i < N_ROWS; i++) {
		lv_obj_t *n = lv_label_create(s_scr);
		bool hide = i == R_AWG && unit_id_awg_present() == 0;   /* -1 = unknown: keep shown */

		lv_label_set_text_static(n, s_row_name[i]);
		lv_obj_set_style_text_font(n, ROW_FONT, LV_PART_MAIN);
		lv_obj_set_style_text_color(n, lv_color_white(), LV_PART_MAIN);
		lv_obj_set_pos(n, 4, y);
		s_vlbl[i] = lv_label_create(s_scr);
		lv_obj_set_style_text_color(s_vlbl[i], lv_color_white(), LV_PART_MAIN);
		lv_obj_set_style_text_font(s_vlbl[i], ROW_FONT, LV_PART_MAIN);
		lv_obj_set_pos(s_vlbl[i], VAL_X, y);
		lv_label_set_text_static(s_vlbl[i], "");
		if (hide) {
			lv_obj_add_flag(n, LV_OBJ_FLAG_HIDDEN);
			lv_obj_add_flag(s_vlbl[i], LV_OBJ_FLAG_HIDDEN);
			continue;
		}
		y += ROW_H;
	}
#if defined(CONFIG_AW2_KEY_TEST)
	diag_log_build(s_scr, y + 2);
#endif
	s_next = 0;
	lv_screen_load(s_scr);
}

static void home_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
		lv_free(s_val);
		s_val = NULL;
#if defined(CONFIG_AW2_KEY_TEST)
		lv_free(s_text);
		s_text = NULL;
#endif
	}
}

static void home_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_scr || k_uptime_get() < s_next) {
		return;
	}
	s_next = k_uptime_get() + REFRESH_MS;
	fill_values();
#if defined(CONFIG_AW2_KEY_TEST)
	diag_refresh();
#endif
}

const a2k_screen_ops_t screen_home_ops = {
	.on_enter  = home_enter,
	.on_exit   = home_exit,
	.on_key    = NULL,
	.on_render = home_render,
};
