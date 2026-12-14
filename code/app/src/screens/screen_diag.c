/* Diag load: annunciators for board signals + the last bench-command output.
 * Pin levels come straight from GPIOx_IDR (valid in any pin mode except analog), so
 * pins Zephyr never configures still show. Roles from the stock inventory, awto-2000#238. */
#include "screens/screen_diag.h"
#include "screens/screen_boot.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/diag_log.h"
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <lvgl.h>

#define REFRESH_MS 200   /* human-readable rate; IDR reads are free, LVGL redraws are not */

#define GPIO_IDR(port) (*(volatile uint32_t *)(0x40010808u + 0x400u * (port)))
enum { PA, PB, PC, PD, PE };

static const struct {
	const char *name;   /* on-screen tag */
	uint8_t port, pin;
} s_pins[] = {
	{ "BRD",  PE, 1 },  /* FPGA/analog board enable */
	{ "SSPI", PB, 4 },  /* MachXO2 config CS, idle high */
	{ "PB15", PB, 15 }, /* stock: 110.6 kHz TIM1 CH3N after first DMM entry */
	{ "PC2",  PC, 2 },  /* stock: "VBUS sense", configured as output low */
	{ "PB7",  PB, 7 },  /* stock: charger flag? */
	{ "PC0",  PC, 0 },  /* stock: unknown output */
	{ "PB9",  PB, 9 },  /* stock: set high at LCD init, never cleared */
	{ "PA2",  PA, 2 },  /* stock: input pull-up; we use it as USART2 TX */
	{ "PA1",  PA, 1 },
	{ "PC1",  PC, 1 },
	{ "PWR",  PA, 0 },  /* power button */
	{ "USB+", PC, 15 }, /* D+ pull-up enable */
	{ "RUN",  PE, 5 },  /* green LED */
	{ "HOLD", PE, 3 },  /* red LED */
};

/* FPGA REG 00 bits (awto-2000#237) */
static const struct {
	const char *name;
	uint8_t mask;
} s_fbits[] = {
	{ "DONE", BIT(1) }, { "AWG", BIT(6) }, { "B0", BIT(0) },
};

#define N_PINS  ARRAY_SIZE(s_pins)
#define N_FBITS ARRAY_SIZE(s_fbits)
#define N_TAGS  (N_PINS + N_FBITS + 1)   /* + FPGA phase/raw */
#define PER_ROW 6

static lv_obj_t *s_scr, *s_log;
static lv_obj_t *s_tag[N_TAGS];
static lv_style_t st_tag, st_on, st_off, st_unk;
static char s_text[DIAG_LOG_LINES * (DIAG_LOG_COLS + 1) + 1];
static char s_fpga[16];
static uint32_t s_seq;
static int64_t s_next;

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
	lv_style_set_pad_all(&st_tag, 2);
	lv_style_set_text_font(&st_tag, &lv_font_unscii_8);
	lv_style_init(&st_on);
	lv_style_set_bg_color(&st_on, lv_color_make(0x20, 0xC0, 0x40));
	lv_style_set_text_color(&st_on, lv_color_black());
	lv_style_init(&st_off);
	lv_style_set_bg_color(&st_off, lv_color_make(0x30, 0x30, 0x30));
	lv_style_set_text_color(&st_off, lv_color_make(0xA0, 0xA0, 0xA0));
	lv_style_init(&st_unk);
	lv_style_set_bg_color(&st_unk, lv_color_make(0x60, 0x40, 0x00));
	lv_style_set_text_color(&st_unk, lv_color_white());
}

static void tag_set(int i, int on)   /* on: 1, 0, or -1 = unknown */
{
	lv_obj_t *t = s_tag[i];

	lv_obj_remove_style(t, &st_on, LV_PART_MAIN);
	lv_obj_remove_style(t, &st_off, LV_PART_MAIN);
	lv_obj_remove_style(t, &st_unk, LV_PART_MAIN);
	lv_obj_add_style(t, on < 0 ? &st_unk : on ? &st_on : &st_off, LV_PART_MAIN);
}

static void screen_diag_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	styles_init();
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_black(), LV_PART_MAIN);

	const int w = LV_HOR_RES / PER_ROW, h = 14;

	for (int i = 0; i < N_TAGS; i++) {
		lv_obj_t *t = lv_label_create(s_scr);

		lv_obj_add_style(t, &st_tag, LV_PART_MAIN);
		lv_obj_set_pos(t, (i % PER_ROW) * w + 1, (i / PER_ROW) * (h + 2) + 1);
		lv_obj_set_size(t, w - 2, h);
		lv_label_set_text_static(t, i < N_PINS ? s_pins[i].name
					 : i < N_PINS + N_FBITS ? s_fbits[i - N_PINS].name : s_fpga);
		s_tag[i] = t;
	}
	s_log = lv_label_create(s_scr);
	lv_obj_set_style_text_font(s_log, &lv_font_unscii_8, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_log, lv_color_make(0xE0, 0xE0, 0xE0), LV_PART_MAIN);
	lv_obj_set_pos(s_log, 0, ((N_TAGS + PER_ROW - 1) / PER_ROW) * (h + 2) + 4);
	lv_label_set_text_static(s_log, s_text);
	s_seq = 0;
	s_next = 0;
	lv_screen_load(s_scr);
}

static void screen_diag_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

/* Any physical key returns to the key-test grid. */
static void screen_diag_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	if (key != DIAG_KEY_SHOW) {
		a2k_screen_set_root(&screen_boot_ops, NULL);
	}
}

static void screen_diag_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_scr || k_uptime_get() < s_next) {
		return;
	}
	s_next = k_uptime_get() + REFRESH_MS;

	for (int i = 0; i < N_PINS; i++) {
		tag_set(i, !!(GPIO_IDR(s_pins[i].port) & BIT(s_pins[i].pin)));
	}
	int st = diag_fpga_status_get();

	for (int i = 0; i < N_FBITS; i++) {
		tag_set(N_PINS + i, st < 0 ? -1 : !!(st & s_fbits[i].mask));
	}
	if (st < 0) {
		snprintf(s_fpga, sizeof(s_fpga), "ST --");
	} else {
		snprintf(s_fpga, sizeof(s_fpga), "ST%02x p%u", st, (st >> 2) & 7);
	}
	lv_label_set_text_static(s_tag[N_TAGS - 1], s_fpga);
	tag_set(N_TAGS - 1, st < 0 ? -1 : 0);

	uint32_t seq = diag_log_copy(s_text, sizeof(s_text));

	if (seq != s_seq) {
		s_seq = seq;
		lv_label_set_text_static(s_log, s_text);
	}
}

const a2k_screen_ops_t screen_diag_ops = {
	.on_enter  = screen_diag_enter,
	.on_exit   = screen_diag_exit,
	.on_key    = screen_diag_key,
	.on_render = screen_diag_render,
};
