/* Home: one-page summary of every input/output. Diag builds add pin/FPGA annunciators
 * (GPIOx_IDR, valid in any pin mode but analog; roles per awto-2000#238) and the bench log.
 * "--" = source not wired up yet (awto-2000#239). */
#include "screens/screen_home.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/battery.h"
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
#if defined(CONFIG_AW2_STOCK_FPGA)
#include "a2k_board/diag_log.h"
#include "a2k_board/stock_fpga.h"
#endif

#define REFRESH_MS 500   /* readable update rate; values change slower than this */

enum { R_DMM, R_CH, R_AWG, R_PWR, R_FPGA, R_FW, R_CAL, R_MCU, N_ROWS };
static const char *const s_row_name[N_ROWS] = {
	"DMM", "CH1/CH2", "AWG", "Battery", "FPGA", "Firmware", "Cal/SN", "MCU",
};
#define VAL_LEN 40
static char (*s_val)[VAL_LEN];   /* heap-allocated while the screen is open */
static lv_obj_t *s_scr, *s_vlbl[N_ROWS];
static int64_t s_next;

/* Diag: aw_s12 rows and log; line_space -4 packs its 17 px line to 13 px */
#if defined(CONFIG_AW2_STOCK_FPGA)
#define ROW_FONT (&aw_s12)
#define VAL_X    64
#define ROW_H    13
#define LOG_LINE_H 13
#else
#define ROW_FONT (&aw_b16)
#define VAL_X    96
#define ROW_H    17
#endif

#if defined(CONFIG_AW2_STOCK_FPGA)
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
static uint8_t s_ident[8];
static int s_ident_rc = -ENODATA;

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
	s_ident_rc = stock_fpga_ident(s_ident);
	return ((N_TAGS + PER_ROW - 1) / PER_ROW) * (TAG_H + 1) + 2;
}

static void diag_log_build(lv_obj_t *scr, int y)
{
	s_log = lv_label_create(scr);
	lv_obj_set_style_text_font(s_log, &aw_s12, LV_PART_MAIN);
	lv_obj_set_style_text_line_space(s_log, LOG_LINE_H - 17, LV_PART_MAIN);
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
#endif /* CONFIG_AW2_STOCK_FPGA */

static void fill_values(void)
{
	struct dmm_reading r;
	uint32_t seq;
	char dmm[24];

	if (dmm_reading_get(&r, &seq) == 0) {
		dmm_reading_text(&r, dmm, sizeof(dmm));
		snprintf(s_val[R_DMM], VAL_LEN, "%s", dmm);
	} else {
		snprintf(s_val[R_DMM], VAL_LEN, "-- (no meter frames)");
	}
	snprintf(s_val[R_CH], VAL_LEN, "-- / --");
	snprintf(s_val[R_AWG], VAL_LEN, "--");
	struct battery_info bi = { 0 };
	int brc = -ENOTSUP;
#if defined(CONFIG_AW2_BATTERY)
	brc = battery_sample(&bi);
#endif
	/* USB/charge pin roles unresolved (stock drives PC2 as an output): show raw, awto-2000#239 */
	char usb[16];

	snprintf(usb, sizeof(usb), "PC2 %d PB7 %d", bi.pc2, bi.pb7);
	if (brc == 0) {
		snprintf(s_val[R_PWR], VAL_LEN, "%d.%02d V  %s", bi.bat_mv / 1000, bi.bat_mv % 1000 / 10, usb);
	} else {
		snprintf(s_val[R_PWR], VAL_LEN, "--  %s", usb);
	}
#if defined(CONFIG_AW2_STOCK_FPGA)
	if (s_ident_rc == 0 && s_ident[6]) {
		snprintf(s_val[R_FPGA], VAL_LEN, "Hantek V%02u (stock)", s_ident[6]);
	} else
#endif
	{
		snprintf(s_val[R_FPGA], VAL_LEN, "%s", fpga_status()->ok ? "aw2_gateware" : "no aw2_gateware");
	}
	snprintf(s_val[R_FW], VAL_LEN, "aw2 %s", __DATE__);
	snprintf(s_val[R_CAL], VAL_LEN, "--");
	uint32_t s = k_uptime_seconds();

	if (brc == 0) {
		snprintf(s_val[R_MCU], VAL_LEN, "%d\xc2\xb0" "C %d.%02dV up %u:%02u:%02u", bi.temp_c10 / 10,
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
#if defined(CONFIG_AW2_STOCK_FPGA)
	s_text = lv_malloc_zeroed(S_TEXT_LEN);
#endif
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_black(), LV_PART_MAIN);
#if defined(CONFIG_AW2_STOCK_FPGA)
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
#if defined(CONFIG_AW2_STOCK_FPGA)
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
#if defined(CONFIG_AW2_STOCK_FPGA)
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
#if defined(CONFIG_AW2_STOCK_FPGA)
	diag_refresh();
#endif
}

const a2k_screen_ops_t screen_home_ops = {
	.on_enter  = home_enter,
	.on_exit   = home_exit,
	.on_key    = NULL,
	.on_render = home_render,
};
