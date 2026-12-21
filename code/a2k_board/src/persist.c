#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_UFM)

#include <string.h>
#include <zephyr/logging/log.h>
#include "a2k_board/persist.h"
#include "a2k_board/unit_id.h"
#include "a2k_board/fpga.h"
#include "a2k_board/dmm.h"
#include "a2k_board/awg.h"
#include "a2k_board/backlight.h"
#include "a2k/dsp/cal.h"

LOG_MODULE_REGISTER(a2k_persist, LOG_LEVEL_INF);

/* Settings save is deferred until 5 s after the last change: a burst (key repeat) is one record. */
#define SAVE_DELAY_MS 5000

BUILD_ASSERT(PERSIST_DMM_FN == DMM_FN_COUNT);
BUILD_ASSERT(sizeof(struct persist_cal_scope) <= UFM_MAX_BLOB);
BUILD_ASSERT(sizeof(struct persist_cal_dmm) <= UFM_MAX_BLOB);
BUILD_ASSERT(sizeof(struct persist_settings) <= UFM_MAX_BLOB);

static struct persist_cal_scope s_scope;
static struct persist_cal_awg   s_awg;
static struct persist_cal_dmm   s_dmm;
static struct persist_settings  s_saved;   /* last loaded or saved; skips saves that change nothing */
static uint8_t  s_have;                    /* bit per ufm_id: a record exists */
static bool     s_armed, s_pending;
static int      s_save_err;   /* result of the last settings save, 0 = ok */
static int64_t  s_deadline;
static uint8_t  s_boot_to, s_last_mode;   /* live copies of the settings fields */
static struct persist_sys s_sys;
static struct persist_scope_settings s_scope_set;
static bool (*s_extra_blob)(struct ufm_blob *out);

void persist_register_blob(bool (*get)(struct ufm_blob *out)) { s_extra_blob = get; }

static int load_blob(uint8_t id, uint8_t ver, void *dst, size_t len)
{
	size_t got;
	int rc = ufm_store_load(id, dst, len, &got);   /* cap = len: a longer record is -ENOSPC */

	if (rc == -ENOENT) {
		return rc;
	}
	s_have |= BIT(id);
	if (rc || got != len || *(uint8_t *)dst != ver) {
		LOG_WRN("persist: id %u rc %d len %u: defaults", id, rc, (unsigned)got);
		memset(dst, 0, len);
		*(uint8_t *)dst = ver;
		return rc ? rc : -EPROTO;
	}
	return 0;
}

static void collect(struct persist_settings *s)
{
	memset(s, 0, sizeof(*s));
	s->ver = PERSIST_VER_SET;
	s->dmm_func = dmm_func_get();
	s->boot_to = s_boot_to;
	s->last_mode = s_last_mode;
	s->sys = s_sys;
	s->scope = s_scope_set;
#ifdef CONFIG_AW2_AWG
	s->awg_hz = awg_cfg()->freq_hz;
#endif
	for (unsigned int ch = 0; ch < 2; ch++) {
		struct fpga_afe a;

		if (fpga_afe_get(ch, &a) == 0) {
			s->afe_mv[ch] = a.mv_per_div;
			s->afe_flags[ch] = (a.dc ? 1 : 0) | (a.bw_limit ? 2 : 0) | (a.gnd ? 4 : 0);
		}
	}
}

int persist_init(void)
{
	struct ufm_stats st;
	int rc = ufm_store_init(&st);

	if (rc) {
		LOG_ERR("persist: ufm scan failed: %d, defaults", rc);
		return rc;
	}
	s_scope.ver = PERSIST_VER_SCOPE;
	s_awg.ver = PERSIST_VER_AWG;
	s_dmm.ver = PERSIST_VER_DMM;
	load_blob(UFM_ID_CAL_SCOPE, PERSIST_VER_SCOPE, &s_scope, sizeof(s_scope));
	load_blob(UFM_ID_CAL_AWG, PERSIST_VER_AWG, &s_awg, sizeof(s_awg));
	load_blob(UFM_ID_CAL_DMM, PERSIST_VER_DMM, &s_dmm, sizeof(s_dmm));
	if (IS_ENABLED(CONFIG_AW2_SETTINGS_PERSIST)) {
		load_blob(UFM_ID_SETTINGS, PERSIST_VER_SET, &s_saved, sizeof(s_saved));
	}
	LOG_INF("persist: %u records, free page %u, have 0x%02x", st.records, st.free_page, s_have);
	return 0;
}

void persist_apply_settings(void)
{
	if (s_saved.ver != PERSIST_VER_SET) {
		return;
	}
	s_boot_to = s_saved.boot_to;
	s_last_mode = s_saved.last_mode;
	s_sys = s_saved.sys;
	s_scope_set = s_saved.scope;
	backlight_set_level(persist_sys_backlight(&s_sys));
	for (unsigned int ch = 0; ch < 2; ch++) {
		struct fpga_afe a = {
			.mv_per_div = s_saved.afe_mv[ch],
			.dc = s_saved.afe_flags[ch] & 1,
			.bw_limit = s_saved.afe_flags[ch] & 2,
			.gnd = s_saved.afe_flags[ch] & 4,
		};

		if (a.mv_per_div && fpga_afe_apply(ch, &a)) {
			LOG_WRN("persist: CH%u afe not applied", ch + 1);
		}
	}
#ifdef CONFIG_AW2_AWG
	if (s_saved.awg_hz) {
		awg_set_freq(s_saved.awg_hz);
	}
#endif
	if (dmm_func_supported(s_saved.dmm_func)) {
		dmm_func_set(s_saved.dmm_func);
	}
}

void persist_arm(void)
{
	s_armed = true;
	ufm_arm_writes(true);
}

void persist_settings_touch(void)
{
	if (IS_ENABLED(CONFIG_AW2_SETTINGS_PERSIST) && s_armed) {
		s_deadline = k_uptime_get() + SAVE_DELAY_MS;
		s_pending = true;
	}
}

const struct persist_sys *persist_sys_get(void) { return &s_sys; }

void persist_sys_set(const struct persist_sys *s)
{
	if (memcmp(s, &s_sys, sizeof(s_sys))) {
		s_sys = *s;
		persist_settings_touch();
	}
}

bool persist_scope_get(struct persist_scope_settings *out)
{
	*out = s_scope_set;
	return s_scope_set.valid == 1;
}

void persist_scope_set(const struct persist_scope_settings *in)
{
	struct persist_scope_settings n = *in;

	n.valid = 1;
	if (memcmp(&n, &s_scope_set, sizeof(n))) {
		s_scope_set = n;
		persist_settings_touch();
	}
}

uint8_t persist_boot_get(void) { return s_boot_to; }
uint8_t persist_last_mode_get(void) { return s_last_mode; }

void persist_boot_set(uint8_t boot_to)
{
	if (boot_to != s_boot_to) {
		s_boot_to = boot_to;
		persist_settings_touch();
	}
}

void persist_last_mode_set(uint8_t mode)
{
	if (mode != s_last_mode) {
		s_last_mode = mode;
		persist_settings_touch();
	}
}

uint8_t persist_usb_mode_get(void)
{
	uint8_t m = 0;
	size_t len = 0;

	if (ufm_store_load(UFM_ID_USB_MODE, &m, 1, &len) != 0 || len != 1 || m > 1) {
		return 0;
	}
	return m;
}

int persist_usb_mode_set(uint8_t mode)
{
	bool was = ufm_writes_armed();
	int rc;

	if (mode > 1) {
		return -EINVAL;
	}
	if (mode == persist_usb_mode_get()) {
		return 0;
	}
	ufm_arm_writes(true);
	rc = ufm_store_save(UFM_ID_USB_MODE, &mode, 1);
	ufm_arm_writes(was);
	return rc;
}

void persist_poll(void)
{
	struct persist_settings now;

	if (!s_pending || k_uptime_get() < s_deadline) {
		return;
	}
	s_pending = false;
	collect(&now);
	if (!memcmp(&now, &s_saved, sizeof(now))) {
		return;
	}
	int rc = ufm_store_save(UFM_ID_SETTINGS, (const uint8_t *)&now, sizeof(now));

	if (rc == -ENOSPC) {   /* log full: rewrite the live records into a fresh UFM */
		rc = persist_compact();
		s_save_err = rc;
		if (rc == 0) {
			return;   /* persist_compact stored the current settings */
		}
	}
	s_save_err = rc;
	if (rc) {
		LOG_ERR("persist: settings save failed: %d", rc);
		return;
	}
	s_saved = now;
	s_have |= BIT(UFM_ID_SETTINGS);
}

int persist_save_error(void) { return s_save_err; }

struct persist_cal_scope *persist_cal_scope(void) { return &s_scope; }
struct persist_cal_awg   *persist_cal_awg(void)   { return &s_awg; }
struct persist_cal_dmm   *persist_cal_dmm(void)   { return &s_dmm; }

int persist_cal_save(uint8_t id)
{
	const void *p;
	size_t n;

	switch (id) {
	case UFM_ID_CAL_SCOPE: p = &s_scope; n = sizeof(s_scope); break;
	case UFM_ID_CAL_AWG:   p = &s_awg;   n = sizeof(s_awg);   break;
	case UFM_ID_CAL_DMM:   p = &s_dmm;   n = sizeof(s_dmm);   break;
	default: return -EINVAL;
	}
	int rc = ufm_store_save(id, p, n);

	if (!rc) {
		s_have |= BIT(id);
	}
	return rc;
}

int persist_compact(void)
{
	struct ufm_blob live[7];
	uint8_t usb_mode = persist_usb_mode_get();
	struct persist_settings set;
	size_t n = 0;

	collect(&set);
	if (s_have & BIT(UFM_ID_CAL_SCOPE)) {
		live[n++] = (struct ufm_blob){ UFM_ID_CAL_SCOPE, (const uint8_t *)&s_scope, sizeof(s_scope) };
	}
	if (s_have & BIT(UFM_ID_CAL_AWG)) {
		live[n++] = (struct ufm_blob){ UFM_ID_CAL_AWG, (const uint8_t *)&s_awg, sizeof(s_awg) };
	}
	if (s_have & BIT(UFM_ID_CAL_DMM)) {
		live[n++] = (struct ufm_blob){ UFM_ID_CAL_DMM, (const uint8_t *)&s_dmm, sizeof(s_dmm) };
	}
	if (IS_ENABLED(CONFIG_AW2_SETTINGS_PERSIST)) {
		live[n++] = (struct ufm_blob){ UFM_ID_SETTINGS, (const uint8_t *)&set, sizeof(set) };
	}
	if (usb_mode) {
		live[n++] = (struct ufm_blob){ UFM_ID_USB_MODE, &usb_mode, 1 };
	}
	if (s_extra_blob && s_extra_blob(&live[n])) {
		n++;
	}
	if (unit_id_serial_valid()) {
		live[n++] = (struct ufm_blob){ UFM_ID_SERIAL, (const uint8_t *)unit_id_hantek_serial(),
					       strlen(unit_id_hantek_serial()) };
	}
	int rc = ufm_store_compact(live, n);

	if (!rc && IS_ENABLED(CONFIG_AW2_SETTINGS_PERSIST)) {
		s_saved = set;
		s_have |= BIT(UFM_ID_SETTINGS);
	}
	return rc;
}

#if defined(CONFIG_AW2_UFM_SHELL)
#include <zephyr/shell/shell.h>

static bool yes(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[argc - 1], "--yes")) {
		return true;
	}
	shell_error(sh, "refused: this programs/erases the UFM; add --yes");
	return false;
}

static int cmd_save(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t id = !strcmp(argv[1], "scope") ? UFM_ID_CAL_SCOPE :
		     !strcmp(argv[1], "awg") ? UFM_ID_CAL_AWG :
		     !strcmp(argv[1], "dmm") ? UFM_ID_CAL_DMM : 0;
	bool was = ufm_writes_armed();
	int rc = -EINVAL;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	if (id) {
		ufm_arm_writes(true);
		rc = persist_cal_save(id);
		ufm_arm_writes(was);
	}
	shell_print(sh, "persist save %s: %s (%d)", argv[1], rc ? "FAIL" : "ok", rc);
	return rc;
}

static int cmd_compact(const struct shell *sh, size_t argc, char **argv)
{
	bool was = ufm_writes_armed();
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	ufm_arm_writes(true);
	rc = persist_compact();
	ufm_arm_writes(was);
	shell_print(sh, "persist compact: %s (%d), erase %u us", rc ? "FAIL" : "ok", rc,
		    ufm_last_erase_us());
	return rc;
}

static int cmd_pinfo(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t lo, hi, n;

	ufm_prog_stats(&lo, &hi, &n);
	shell_print(sh, "have 0x%02x armed %d pending %d; scope valid %u awg valid %u dmm valid %u",
		    s_have, s_armed, s_pending, s_scope.valid, s_awg.valid, s_dmm.valid);
	shell_print(sh, "prog pages %u busy max lo %u hi %u us", n, lo, hi);
	return 0;
}

static int cmd_boot(const struct shell *sh, size_t argc, char **argv)
{
	persist_boot_set(!strcmp(argv[1], "last") ? PERSIST_BOOT_LAST : PERSIST_BOOT_COMBINED);
	shell_print(sh, "boot_to %u", persist_boot_get());
	return 0;
}

static int cmd_state(const struct shell *sh, size_t argc, char **argv)
{
	struct persist_settings now;

	collect(&now);
	shell_print(sh, "boot %u last_mode %u bl %u dim %u off %u snd_off %u awg_hz %u dmm %u",
		    now.boot_to, now.last_mode, persist_sys_backlight(&now.sys), now.sys.dim,
		    now.sys.auto_off, now.sys.key_sound_off, now.awg_hz, now.dmm_func);
	shell_print(sh, "afe1 %u mV fl %u afe2 %u mV fl %u; saved==live %d",
		    now.afe_mv[0], now.afe_flags[0], now.afe_mv[1], now.afe_flags[1],
		    !memcmp(&now, &s_saved, sizeof(now)));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_persist,
	SHELL_CMD_ARG(boot, NULL, "boot <combined|last>: boot-to setting (bench hook)", cmd_boot, 2, 0),
	SHELL_CMD(state, NULL, "live settings and whether they match the saved record", cmd_state),
	SHELL_CMD(info, NULL, "loaded blobs, armed, pending settings save", cmd_pinfo),
	SHELL_CMD_ARG(save, NULL, "save <scope|awg|dmm> --yes: append the live cal blob",
		      cmd_save, 3, 0),
	SHELL_CMD_ARG(compact, NULL, "compact --yes: ERASE whole UFM, rewrite live blobs",
		      cmd_compact, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(persist, &sub_persist, "aw2 cal + settings store", NULL);
#endif /* CONFIG_AW2_UFM_SHELL */

#endif /* CONFIG_AW2_UFM */
