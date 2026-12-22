/* :SYSTem:* SCPI commands (menu settings, persist_sys, identity, USB mode, battery). */
#include "remote/scpi_misc.h"
#include "remote/scpi_port.h"
#include "remote/scpi_scope.h"
#include "remote/scpi_dmm.h"

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "a2k_board/backlight.h"
#include "a2k_board/power.h"
#include "a2k_board/unit_id.h"
#include "fw_version.h"
#include "scope_arena.h"
#ifdef CONFIG_AW2_ISR_STACK_WATCH
#include "a2k_board/isr_stack_watch.h"
#endif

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
	k_work_schedule(&s_reboot, K_MSEC(100));   /* lets the reply leave the CDC port first */
	return SCPI_RES_OK;
}

scpi_result_t scpi_sys_usbmode_q(scpi_t *ctx)
{
	const char *name;

	SCPI_ChoiceToName(s_usbmode, persist_usb_mode_get(), &name);
	SCPI_ResultMnemonic(ctx, name);
	return SCPI_RES_OK;
}

/* :SYSTem:STACks?: one "<name>,<size>,<unused>" text per thread stack (INIT_STACKS fill), plus "isr" and the last
 * arena owner (cal, can). Bench: scripts/stack_tour.py, awto-2000#404. */
static void stack_row(scpi_t *ctx, const char *name, size_t size, size_t unused)
{
	char row[40];

	snprintf(row, sizeof(row), "%s,%u,%u", name, (unsigned int)size, (unsigned int)unused);
	SCPI_ResultText(ctx, row);
}

static void stack_thread(const struct k_thread *t, void *user)
{
	size_t unused;
	const char *name = k_thread_name_get((k_tid_t)t);

	if (t == arena_last_owner() || k_thread_stack_space_get(t, &unused) != 0) {
		return;
	}
	stack_row(user, name ? name : "?", t->stack_info.size, unused);
}

scpi_result_t scpi_sys_stacks_q(scpi_t *ctx)
{
	const struct k_thread *a = arena_last_owner();
	size_t unused;

	k_thread_foreach_unlocked(stack_thread, ctx);
	if (a && k_thread_stack_space_get(a, &unused) == 0) {
		stack_row(ctx, k_thread_name_get((k_tid_t)a), a->stack_info.size, unused);
	}
#ifdef CONFIG_AW2_ISR_STACK_WATCH
	size_t size;

	unused = isr_stack_unused(&size);
	stack_row(ctx, "isr", size, unused);
#endif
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

