/* System, save / recall, cursor and preset SCPI commands (awto-2000#280). Reuses persist_sys (menu
 * settings), scope_store, scope_view cursors and screen_auto_apply; no new state except a few flags. */
#include "remote/scpi_misc.h"
#include "remote/scpi_port.h"
#include "remote/scpi_scope.h"

#include <errno.h>
#include <math.h>
#include <strings.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "remote/scpi_dmm.h"
#include "a2k_board/backlight.h"
#include "a2k_board/power.h"
#include "a2k_board/unit_id.h"
#include "fw_version.h"
#include "scope_acq.h"
#include "cal_run.h"
#include "scope_cfg.h"
#include "scope_store.h"
#include "scope_view.h"
#include "screens/screen_auto.h"

#ifndef SCPI_ERROR_DATA_OUT_OF_RANGE
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#endif
#ifndef SCPI_ERROR_HARDWARE_ERROR
#define SCPI_ERROR_HARDWARE_ERROR (-240)
#endif


static scpi_result_t range_err(scpi_t *ctx)
{
	SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
	return SCPI_RES_ERR;
}

static scpi_result_t exec_err(scpi_t *ctx)
{
	SCPI_ErrorPush(ctx, SCPI_ERROR_EXECUTION_ERROR);
	return SCPI_RES_ERR;
}

/* ── *SAV / *RCL: the Custom1 / Custom2 setups ───────────────────────── */

/* Slot 1..SCOPE_STORE_SETUPS -> 0-based; false (-222) outside. */
static bool slot_param(scpi_t *ctx, unsigned int max, unsigned int *slot)
{
	int32_t n;

	if (!SCPI_ParamInt32(ctx, &n, TRUE)) {
		return false;
	}
	if (n < 1 || (uint32_t)n > max) {
		(void)range_err(ctx);
		return false;
	}
	*slot = (unsigned int)n - 1u;
	return true;
}

scpi_result_t scpi_sav(scpi_t *ctx)
{
	unsigned int n;
	struct scope_setup s;

	if (!slot_param(ctx, SCOPE_STORE_SETUPS, &n)) {
		return SCPI_RES_ERR;
	}
	scope_setup_get(&s);
	return scope_store_save_setup(n, &s) ? exec_err(ctx) : SCPI_RES_OK;
}

scpi_result_t scpi_rcl(scpi_t *ctx)
{
	unsigned int n;
	struct scope_setup s;

	if (!slot_param(ctx, SCOPE_STORE_SETUPS, &n)) {
		return SCPI_RES_ERR;
	}
	if (scope_store_load_setup(n, &s)) {
		return exec_err(ctx);
	}
	scope_setup_apply(&s);
	return SCPI_RES_OK;
}

/* ── :SAVE:WAVeform / :LOAD:WAVeform ─────────────────────────────────── */

scpi_result_t scpi_save_wave(scpi_t *ctx)
{
	unsigned int n;

	if (!slot_param(ctx, SCOPE_STORE_WAVES, &n)) {
		return SCPI_RES_ERR;
	}
	if (!scpi_frame(ctx)) {
		return SCPI_RES_ERR;
	}
	return scope_store_save_wave(n, &((struct scpi_port *)ctx->user_context)->frame) ? exec_err(ctx)
											  : SCPI_RES_OK;
}

/* Recall stops the run and shows the stored frame; measurements and :WAV:DATA? read it. */
scpi_result_t scpi_load_wave(scpi_t *ctx)
{
	unsigned int n;
	struct scope_frame *f = &((struct scpi_port *)ctx->user_context)->frame;

	if (!slot_param(ctx, SCOPE_STORE_WAVES, &n)) {
		return SCPI_RES_ERR;
	}
	if (scope_store_load_wave(n, f)) {
		return exec_err(ctx);
	}
	scope_acq_inject(f);
	return SCPI_RES_OK;
}

/* ── :ACQuire:MDEPth ─────────────────────────────────────────────────── */

/* The capture holds FPGA_CAPTURE_DEPTH points and nothing selects another depth: only that value is accepted. */
scpi_result_t scpi_acq_mdepth(scpi_t *ctx)
{
	int32_t d;

	if (!SCPI_ParamInt32(ctx, &d, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (d != FPGA_CAPTURE_DEPTH) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_acq_mdepth_q(scpi_t *ctx)
{
	SCPI_ResultUInt32(ctx, FPGA_CAPTURE_DEPTH);
	return SCPI_RES_OK;
}

/* :ACQuire:DIGital ON|OFF: acquire as 2-level run-length words (needs an FPGA image with digital mode). */
scpi_result_t scpi_acq_digital(scpi_t *ctx)
{
	scpi_bool_t b;

	if (!SCPI_ParamBool(ctx, &b, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (b && !fpga_has_digital()) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_SETTINGS_CONFLICT);
		return SCPI_RES_ERR;
	}
	scope_set_digital(b);
	return SCPI_RES_OK;
}

scpi_result_t scpi_acq_digital_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, fpga_digital_wanted());
	return SCPI_RES_OK;
}

/* :ACQuire:DIGital:FAMily V1P8|V3P3|V5|V12|CUSTom: threshold preset (also sets both V/div); CUSTom keeps the last thresholds. */
scpi_result_t scpi_acq_dig_family(scpi_t *ctx)
{
	static const struct { const char *n; unsigned int fam; } t[] = {
		{ "V1P8", SCOPE_DIG_1V8 }, { "V3P3", SCOPE_DIG_3V3 }, { "V5", SCOPE_DIG_5V }, { "V12", SCOPE_DIG_12V }, { "CUSTOM", SCOPE_DIG_CUSTOM },
	};
	const char *s;
	size_t len;

	if (!SCPI_ParamCharacters(ctx, &s, &len, TRUE)) {
		return SCPI_RES_ERR;
	}
	for (size_t i = 0; i < ARRAY_SIZE(t); i++) {
		if (strlen(t[i].n) == len && !strncasecmp(s, t[i].n, len)) {
			scope_set_dig_family(t[i].fam);
			return SCPI_RES_OK;
		}
	}
	SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
	return SCPI_RES_ERR;
}

scpi_result_t scpi_acq_dig_family_q(scpi_t *ctx)
{
	static const char *const nm[] = { "V1P8", "V3P3", "V5", "V12", "CUSTOM" };
	struct scope_cfg c;

	scope_cfg_get(&c);
	SCPI_ResultMnemonic(ctx, nm[MIN(c.dig_family, SCOPE_DIG_CUSTOM)]);
	return SCPI_RES_OK;
}

/* :ACQuire:DIGital:THReshold:LOW|HIGH <V>: sets Custom, the other threshold from the current setting. Low must stay below high. */
static scpi_result_t dig_threshold(scpi_t *ctx, bool high)
{
	float v;
	struct scope_cfg c;
	int lo, hi;

	if (!SCPI_ParamFloat(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_cfg_get(&c);
	scope_dig_mv(&c, &lo, &hi);
	*(high ? &hi : &lo) = (int)lroundf(v * 1000.0f);
	if (lo >= hi) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_SETTINGS_CONFLICT);
		return SCPI_RES_ERR;
	}
	scope_set_dig_custom(lo, hi);
	return SCPI_RES_OK;
}

static scpi_result_t dig_threshold_q(scpi_t *ctx, bool high)
{
	struct scope_cfg c;
	int lo, hi;

	scope_cfg_get(&c);
	scope_dig_mv(&c, &lo, &hi);
	SCPI_ResultFloat(ctx, (float)(high ? hi : lo) / 1000.0f);
	return SCPI_RES_OK;
}

scpi_result_t scpi_acq_dig_low(scpi_t *ctx) { return dig_threshold(ctx, false); }
scpi_result_t scpi_acq_dig_low_q(scpi_t *ctx) { return dig_threshold_q(ctx, false); }
scpi_result_t scpi_acq_dig_high(scpi_t *ctx) { return dig_threshold(ctx, true); }
scpi_result_t scpi_acq_dig_high_q(scpi_t *ctx) { return dig_threshold_q(ctx, true); }

/* ── :AUTomotive:PRESet <id> (ids as `auto list`) ────────────────────── */

scpi_result_t scpi_auto_preset(scpi_t *ctx)
{
	int32_t id;

	if (!SCPI_ParamInt32(ctx, &id, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (id < 0 || id > UINT16_MAX) {
		return range_err(ctx);
	}
	int rc = screen_auto_apply((uint16_t)id, NULL);

	if (rc == -EINVAL) {
		return range_err(ctx);
	}
	if (rc) {
		SCPI_ErrorPush(ctx, rc == -ERANGE ? SCPI_ERROR_SETTINGS_CONFLICT : SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

/* ── :CALibrate:STARt / :STATus? ─────────────────────────────────────── */

/* :CALibrate:STARt [unix_time]: background calibration against the DMM (cal_run.c); poll :STATus?.
 * Needs the AWG output wired to CH1 and the DMM. -200 if one is running or the build lacks it. */
scpi_result_t scpi_cal_start(scpi_t *ctx)
{
	uint32_t t = 0;

	if (!SCPI_ParamUInt32(ctx, &t, FALSE) && SCPI_ParamErrorOccurred(ctx)) {
		return SCPI_RES_ERR;
	}
	return cal_run_start(t) ? exec_err(ctx) : SCPI_RES_OK;
}

scpi_result_t scpi_cal_abort(scpi_t *ctx)
{
	ARG_UNUSED(ctx);
	cal_run_abort();
	return SCPI_RES_OK;
}

/* :CALibrate:VERify:STARt: linearity verify of the stored cal, no recalibration; poll :CALibrate:VERify?. */
scpi_result_t scpi_cal_verify_start(scpi_t *ctx)
{
	return cal_verify_start() ? exec_err(ctx) : SCPI_RES_OK;
}

static scpi_result_t lines_q(scpi_t *ctx, bool (*line)(unsigned int, char *, size_t), unsigned int first)
{
	char b[64];

	for (unsigned int i = first; line(i, b, sizeof(b)); i++) {
		SCPI_ResultText(ctx, b);
	}
	return SCPI_RES_OK;
}

/* RUNNING, or PASS|FAIL|NONE then the summary of the last verify, then one text per verify line (per range INL, gain,
 * offset). */
scpi_result_t scpi_cal_verify_q(scpi_t *ctx)
{
	SCPI_ResultText(ctx, cal_verify_msg());
	return lines_q(ctx, cal_verify_line, 1);
}

/* IDLE | RUNNING | DONE | FAILED | ABORTED, the current step or failure text, stage name, elapsed ms, stage number, stages. */
scpi_result_t scpi_cal_status_q(scpi_t *ctx)
{
	static const char *const n[] = { "IDLE", "RUNNING", "DONE", "FAILED", "ABORTED" };
	struct cal_progress p;

	cal_run_progress(&p);
	SCPI_ResultMnemonic(ctx, n[p.state]);
	SCPI_ResultText(ctx, cal_run_msg());
	SCPI_ResultText(ctx, p.stage);
	SCPI_ResultUInt32(ctx, p.elapsed_ms);
	SCPI_ResultUInt32(ctx, p.stage_no);
	SCPI_ResultUInt32(ctx, p.stage_n);
	return SCPI_RES_OK;
}

/* :CALibrate:TIMes?: "<stage> <ms>" per finished stage of the last run. */
scpi_result_t scpi_cal_times_q(scpi_t *ctx)
{
	const char *name;
	uint32_t ms;
	char b[32];

	for (unsigned int i = 0; cal_stage_time(i, &name, &ms); i++) {
		snprintf(b, sizeof(b), "%s %u", name, (unsigned)ms);
		SCPI_ResultText(ctx, b);
	}
	return SCPI_RES_OK;
}

/* :CALibrate:SHOW?: the stored record, one text per line. */
scpi_result_t scpi_cal_show_q(scpi_t *ctx) { return lines_q(ctx, cal_show_line, 0); }

/* :CALibrate:VALid? -> CH1, CH2, AWG: 1 = a valid cal record covers it, 0 = running on nominal values (uncal). */
scpi_result_t scpi_cal_valid_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, persist_cal_scope_ok(0));
	SCPI_ResultBool(ctx, persist_cal_scope_ok(1));
	SCPI_ResultBool(ctx, persist_cal_awg_ok());
	return SCPI_RES_OK;
}

/* :SYSTem:SETTings:ERRor? -> 0, or the errno of the last background settings save that failed (settings not stored). */
scpi_result_t scpi_sys_persist_q(scpi_t *ctx)
{
	SCPI_ResultInt32(ctx, persist_save_error());
	return SCPI_RES_OK;
}

/* :CALibrate:DIFF?: what the last run changed vs the record before it. */
scpi_result_t scpi_cal_diff_q(scpi_t *ctx) { return lines_q(ctx, cal_diff_line, 0); }

/* ── :SYSTem:* (menu settings, persist_sys) ──────────────────────────── */

scpi_result_t scpi_sys_back(scpi_t *ctx)
{
	int32_t v;
	struct persist_sys s = *persist_sys_get();

	if (!SCPI_ParamInt32(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (v < 1 || v > BACKLIGHT_LEVEL_MAX) {
		return range_err(ctx);
	}
	s.backlight = v == BACKLIGHT_LEVEL_MAX ? 0 : (uint8_t)v;
	backlight_set_level((uint8_t)v);
	persist_sys_set(&s);
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_back_q(scpi_t *ctx)
{
	SCPI_ResultUInt32(ctx, persist_sys_backlight(persist_sys_get()));
	return SCPI_RES_OK;
}

/* Dim timeout 30 / 60 / 90 / 120 s or 0 = never: the menu steps. */
scpi_result_t scpi_sys_back_tim(scpi_t *ctx)
{
	int32_t v;
	struct persist_sys s = *persist_sys_get();

	if (!SCPI_ParamInt32(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (v < 0 || v > 120 || v % 30) {
		return range_err(ctx);
	}
	s.dim = (uint8_t)(v / 30);
	persist_sys_set(&s);
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_back_tim_q(scpi_t *ctx)
{
	SCPI_ResultUInt32(ctx, persist_sys_dim_s(persist_sys_get()));
	return SCPI_RES_OK;
}

/* Auto power-off 5 / 10 / 20 / 30 min or 0 = never: the menu steps. */
scpi_result_t scpi_sys_pow_auto(scpi_t *ctx)
{
	static const uint8_t min[] = { 0, 5, 10, 20, 30 };
	int32_t v;
	struct persist_sys s = *persist_sys_get();

	if (!SCPI_ParamInt32(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	for (size_t i = 0; i < ARRAY_SIZE(min); i++) {
		if (v == min[i]) {
			s.auto_off = (uint8_t)i;
			persist_sys_set(&s);
			return SCPI_RES_OK;
		}
	}
	return range_err(ctx);
}

scpi_result_t scpi_sys_pow_auto_q(scpi_t *ctx)
{
	SCPI_ResultUInt32(ctx, persist_sys_off_s(persist_sys_get()) / 60u);
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_beep(scpi_t *ctx)
{
	scpi_bool_t on;
	struct persist_sys s = *persist_sys_get();

	if (!SCPI_ParamBool(ctx, &on, TRUE)) {
		return SCPI_RES_ERR;
	}
	s.key_sound_off = !on;
	persist_sys_set(&s);
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_beep_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, !persist_sys_get()->key_sound_off);
	return SCPI_RES_OK;
}

/* model, firmware, PCB, FPGA. No PCB revision is readable: "n/a". FPGA is read back live: "<ident> v<image>" or "none". */
scpi_result_t scpi_sys_info_q(scpi_t *ctx)
{
	char fpga[24] = "none";
	char id[FPGA_IDENT_LEN + 1];
	uint8_t ver;

	if (fpga_ident(id, &ver) == 0) {
		snprintf(fpga, sizeof(fpga), "%s v%u", id, ver);
	}

	SCPI_ResultText(ctx, unit_id_model());
	SCPI_ResultText(ctx, fw_ver_str);
	SCPI_ResultText(ctx, "n/a");
	SCPI_ResultText(ctx, fpga);
	return SCPI_RES_OK;
}

/* :SYSTem:BUILD? "<git describe>","<date>","<slot0 SHA-256 prefix>": identity of the running image */
scpi_result_t scpi_sys_build_q(scpi_t *ctx)
{
	char id[20];

	fw_image_id(id, sizeof(id));
	SCPI_ResultText(ctx, fw_ver_git);
	SCPI_ResultText(ctx, fw_ver_date);
	SCPI_ResultText(ctx, id);
	return SCPI_RES_OK;
}

/* :SYSTem:SERial "<text>": store the Hantek serial as a UFM record; :SYSTem:SERial? reads it */
scpi_result_t scpi_sys_serial(scpi_t *ctx)
{
	char buf[UNIT_SERIAL_LEN];
	size_t len;

	if (!SCPI_ParamCopyText(ctx, buf, sizeof(buf), &len, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (unit_id_serial_set(buf)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_serial_q(scpi_t *ctx)
{
	SCPI_ResultText(ctx, unit_id_serial());
	return SCPI_RES_OK;
}

/* :SYSTem:UID? -> the 96-bit MCU UID as 24 hex digits (stock bank 3 read 1) */
scpi_result_t scpi_sys_uid_q(scpi_t *ctx)
{
	const uint8_t *u = unit_id_uid();
	char hex[2 * UNIT_UID_LEN + 1];

	for (size_t i = 0; i < UNIT_UID_LEN; i++) {
		snprintf(hex + 2 * i, 3, "%02X", u[i]);
	}
	SCPI_ResultText(ctx, hex);
	return SCPI_RES_OK;
}

/* :SYSTem:USBMode SCPI|HANTek: saved (UFM), applied by a cold reboot; the Hantek personality has no shell for `usbmode`. */
static const scpi_choice_def_t s_usbmode[] = { { "SCPI", 0 }, { "HANTek", 1 }, SCPI_CHOICE_LIST_END };

static void usbmode_reboot(struct k_work *w)
{
	ARG_UNUSED(w);
	sys_reboot(SYS_REBOOT_COLD);
}

scpi_result_t scpi_sys_usbmode(scpi_t *ctx)
{
	static K_WORK_DELAYABLE_DEFINE(s_reboot, usbmode_reboot);
	int32_t m;

	if (!SCPI_ParamChoice(ctx, s_usbmode, &m, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (persist_usb_mode_set((uint8_t)m)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	k_work_schedule(&s_reboot, K_MSEC(100));   /* lets the reply leave the CDC port: 12 B at FS is under 1 ms */
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_usbmode_q(scpi_t *ctx)
{
	const char *name;

	SCPI_ChoiceToName(s_usbmode, persist_usb_mode_get(), &name);
	SCPI_ResultMnemonic(ctx, name);
	return SCPI_RES_OK;
}

/* :SYSTem:BATTery? -> level 0..4, charging 0|1; error -241 with no battery, -230 before the first sample. The gauge has 0..POWER_LEVELS bars; the top two share 4. */
scpi_result_t scpi_sys_batt_q(scpi_t *ctx)
{
	const struct power_state *ps = power_state();

	if (ps->absent) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_MISSING);   /* USB-powered, no battery fitted */
		return SCPI_RES_ERR;
	}
	if (!ps->valid) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);   /* no sample yet */
		return SCPI_RES_ERR;
	}
	SCPI_ResultUInt32(ctx, MIN(ps->level, 4u));
	SCPI_ResultBool(ctx, ps->charging);
	return SCPI_RES_OK;
}

/* ── :CURSor:* (manual cursors, scope_view) ──────────────────────────── */

static bool s_type_time;   /* :CURS:MAN:TYPE while the cursors are off */

static bool cur_time(void)
{
	uint8_t m = scope_view()->cur_mode;

	return m == SCOPE_CUR_OFF ? s_type_time : m == SCOPE_CUR_TIME;
}

static const scpi_choice_def_t s_curs_mode[] = {
	{ "OFF", 0 }, { "MANual", 1 }, SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_curs_mode(scpi_t *ctx)
{
	int32_t m;

	if (!SCPI_ParamChoice(ctx, s_curs_mode, &m, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_type_time = cur_time();
	scope_view()->cur_mode = !m ? SCOPE_CUR_OFF : s_type_time ? SCOPE_CUR_TIME : SCOPE_CUR_VOLT;
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_mode_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, scope_view()->cur_mode == SCOPE_CUR_OFF ? "OFF" : "MAN");
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_source(scpi_t *ctx)
{
	return scpi_source(ctx, TRUE, &scope_view()->cur_src) ? SCPI_RES_OK : SCPI_RES_ERR;
}

scpi_result_t scpi_curs_source_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, scope_view()->cur_src ? "CHAN2" : "CHAN1");
	return SCPI_RES_OK;
}

static const scpi_choice_def_t s_curs_type[] = {
	{ "VOLTage", 0 }, { "TIME", 1 }, SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_curs_type(scpi_t *ctx)
{
	int32_t t;

	if (!SCPI_ParamChoice(ctx, s_curs_type, &t, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_type_time = t;
	if (scope_view()->cur_mode != SCOPE_CUR_OFF) {
		scope_view()->cur_mode = t ? SCOPE_CUR_TIME : SCOPE_CUR_VOLT;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_type_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, cur_time() ? "TIME" : "VOLT");
	return SCPI_RES_OK;
}

/* One cursor: time / volt axis, A (0) or B (1). Positions are 0..255 across the graticule. */
static scpi_result_t cur_set(scpi_t *ctx, bool time, unsigned int k)
{
	float v;
	struct scope_cfg c;

	if (!SCPI_ParamFloat(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_cfg_get(&c);
	int pos = scope_view_cur_pos(&c, time, scope_view()->cur_src, v);

	if (pos < 0) {
		return range_err(ctx);
	}
	scope_view()->cur_pos[time][k] = (uint8_t)pos;
	return SCPI_RES_OK;
}

static float cur_get(bool time, unsigned int k)
{
	struct scope_cfg c;
	const struct scope_view *sv = scope_view();

	scope_cfg_get(&c);
	return scope_view_cur_value(&c, time, sv->cur_src, sv->cur_pos[time][k]);
}

static scpi_result_t cur_q(scpi_t *ctx, bool time, unsigned int k)
{
	SCPI_ResultFloat(ctx, cur_get(time, k));
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_cax(scpi_t *ctx) { return cur_set(ctx, true, 0); }
scpi_result_t scpi_curs_cbx(scpi_t *ctx) { return cur_set(ctx, true, 1); }
scpi_result_t scpi_curs_cay(scpi_t *ctx) { return cur_set(ctx, false, 0); }
scpi_result_t scpi_curs_cby(scpi_t *ctx) { return cur_set(ctx, false, 1); }
scpi_result_t scpi_curs_cax_q(scpi_t *ctx) { return cur_q(ctx, true, 0); }
scpi_result_t scpi_curs_cbx_q(scpi_t *ctx) { return cur_q(ctx, true, 1); }
scpi_result_t scpi_curs_cay_q(scpi_t *ctx) { return cur_q(ctx, false, 0); }
scpi_result_t scpi_curs_cby_q(scpi_t *ctx) { return cur_q(ctx, false, 1); }

scpi_result_t scpi_curs_xdel_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, cur_get(true, 1) - cur_get(true, 0));
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_ydel_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, cur_get(false, 1) - cur_get(false, 0));
	return SCPI_RES_OK;
}

/* 1 / XDELta; 9.9e37 (Rigol "not available") when the cursors coincide. */
scpi_result_t scpi_curs_ixdel_q(scpi_t *ctx)
{
	float d = cur_get(true, 1) - cur_get(true, 0);

	SCPI_ResultFloat(ctx, d != 0.0f ? 1.0f / d : 9.9e37f);
	return SCPI_RES_OK;
}
