#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_UFM)

#include <string.h>
#include <zephyr/logging/log.h>
#include "a2k_board/persist.h"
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
static struct a2k_cal           s_stock;   /* stock volt-cal gains */
static bool                     s_stock_ok;
static struct persist_settings  s_saved;   /* last loaded or saved; skips saves that change nothing */
static uint8_t  s_have;                    /* bit per ufm_id: a record exists */
static bool     s_armed, s_pending;
static int64_t  s_deadline;
static uint8_t  s_boot_to, s_last_mode;   /* live copies of the settings fields */
static struct persist_sys s_sys;
static struct persist_scope_settings s_scope_set;
static float s_ma_factor[2] = { 1.0f, 1.0f };   /* stock DC, AC mA */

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

/* Stock image offsets, docs/hantek/firmware-calibration.md: volt block at 0x1f8, flag at 0x2f4. */
#define STOCK_VOLT_OFS  0x1F8
#define STOCK_FLAG_OFS  0x2F4
#define STOCK_GAIN_OFS  (STOCK_VOLT_OFS + 4)
#define STOCK_GAIN_N    (A2K_CAL_MODES * A2K_CAL_CHANNELS * A2K_CAL_STEPS)

static bool stock_cal_load(void)
{
	uint8_t pg[UFM_PAGE_BYTES];

	a2k_cal_unity(&s_stock);
	if (ufm_read(STOCK_FLAG_OFS / UFM_PAGE_BYTES, 1, pg) ||
	    pg[STOCK_FLAG_OFS % UFM_PAGE_BYTES] != 1) {
		return false;
	}
	if (ufm_read(STOCK_VOLT_OFS / UFM_PAGE_BYTES, 1, pg) ||
	    pg[STOCK_VOLT_OFS % UFM_PAGE_BYTES] != 1) {
		return false;
	}
	for (unsigned int ofs = STOCK_VOLT_OFS & ~(UFM_PAGE_BYTES - 1u);
	     ofs < STOCK_GAIN_OFS + 4 * STOCK_GAIN_N; ofs += UFM_PAGE_BYTES) {
		if (ufm_read(ofs / UFM_PAGE_BYTES, 1, pg)) {
			return false;
		}
		for (unsigned int i = 0; i < UFM_PAGE_BYTES; i += 4) {
			unsigned int rel = ofs + i - STOCK_GAIN_OFS;
			float g;

			if (ofs + i >= STOCK_GAIN_OFS && rel / 4 < STOCK_GAIN_N) {
				memcpy(&g, &pg[i], sizeof(g));
				a2k_cal_set_gain(&s_stock, rel / 4, g);
			}
		}
	}
	return true;
}

/* Stock AWG volt-cal: flag at 0x29C, float cal at 0x2A0, float trim at 0x2A4 (awto-2000#245). */
#define STOCK_AWG_FLAG_OFS 0x29C
#define STOCK_AWG_CAL_OFS  0x2A0

bool persist_stock_awg_cal(float *cal, float *trim)
{
	uint8_t pg[UFM_PAGE_BYTES];
	uint8_t flag;

	if (ufm_read(STOCK_AWG_FLAG_OFS / UFM_PAGE_BYTES, 1, pg)) {
		return false;
	}
	flag = pg[STOCK_AWG_FLAG_OFS % UFM_PAGE_BYTES];
	if (flag != 1 || ufm_read(STOCK_AWG_CAL_OFS / UFM_PAGE_BYTES, 1, pg)) {
		return false;
	}
	memcpy(cal, &pg[STOCK_AWG_CAL_OFS % UFM_PAGE_BYTES], sizeof(float));
	memcpy(trim, &pg[(STOCK_AWG_CAL_OFS + 4) % UFM_PAGE_BYTES], sizeof(float));
	return true;
}

/* Stock DMM current block: UFM 0x2e4 {u32 dcma_en, f32 dcma, u32 acma_en, f32 acma}, valid flag 0x2f6. */
#define STOCK_DMM_OFS  0x2E4
#define STOCK_DMM_FLAG 0x2F6
#define MA_FACTOR_MIN  0.5f
#define MA_FACTOR_MAX  2.0f

static void stock_dmm_load(void)
{
	uint8_t pg[2 * UFM_PAGE_BYTES];

	if (ufm_read(STOCK_DMM_OFS / UFM_PAGE_BYTES, 2, pg)) {
		return;
	}
	const uint8_t *b = &pg[STOCK_DMM_OFS % UFM_PAGE_BYTES];

	if (pg[STOCK_DMM_FLAG - STOCK_DMM_OFS / UFM_PAGE_BYTES * UFM_PAGE_BYTES] != 1) {
		return;
	}
	for (int i = 0; i < 2; i++) {
		uint32_t en;
		float f;

		memcpy(&en, b + 8 * i, 4);
		memcpy(&f, b + 8 * i + 4, 4);
		if (en == 1 && f >= MA_FACTOR_MIN && f <= MA_FACTOR_MAX) {   /* also rejects NaN */
			s_ma_factor[i] = f;
		}
	}
}

float persist_dmm_ma_factor(bool ac) { return s_ma_factor[ac ? 1 : 0]; }

const struct a2k_cal *persist_stock_cal(void)
{
	return s_stock_ok ? &s_stock : NULL;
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
	s_stock_ok = stock_cal_load();
	stock_dmm_load();
	LOG_INF("persist: %u records, free page %u, have 0x%02x, stock cal %s", st.records,
		st.free_page, s_have, s_stock_ok ? "ok" : "absent");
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

	if (rc) {
		LOG_ERR("persist: settings save failed: %d", rc);   /* -ENOSPC: needs an explicit compact */
		return;
	}
	s_saved = now;
	s_have |= BIT(UFM_ID_SETTINGS);
}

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

int persist_compact(uint8_t *scratch)
{
	struct ufm_blob live[4];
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
	int rc = ufm_store_compact(live, n, scratch);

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
	rc = persist_compact(ufm_shell_scratch());
	ufm_arm_writes(was);
	shell_print(sh, "persist compact: %s (%d), erase %u us", rc ? "FAIL" : "ok", rc,
		    ufm_last_erase_us());
	return rc;
}

static int cmd_pinfo(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "have 0x%02x armed %d pending %d; scope valid %u awg valid %u dmm valid %u",
		    s_have, s_armed, s_pending, s_scope.valid, s_awg.valid, s_dmm.valid);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_persist,
	SHELL_CMD(info, NULL, "loaded blobs, armed, pending settings save", cmd_pinfo),
	SHELL_CMD_ARG(save, NULL, "save <scope|awg|dmm> --yes: append the live cal blob",
		      cmd_save, 3, 0),
	SHELL_CMD_ARG(compact, NULL, "compact --yes: ERASE whole UFM, restore stock + live blobs",
		      cmd_compact, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(persist, &sub_persist, "aw2 cal + settings store", NULL);
#endif /* CONFIG_AW2_UFM_SHELL */

#endif /* CONFIG_AW2_UFM */
