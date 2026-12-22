#include "screens/scope_menus.h"
#include "screens/scope_menus_priv.h"
#include "screens/keys.h"
#include "scope_autoset.h"
#include "scope_cfg.h"
#include "scope_store.h"
#include "scope_view.h"
#include "a2k/dsp/meas_all.h"
#include "a2k/dsp/scale.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#define CELLS 4
/* Menu hides after this long without a key, like the stock softkey bar: the bar is the measurement area. */
#define IDLE_MS 8000

enum menu_page { P_NONE, P_CH_A, P_CH_B, P_TIME, P_TRIG_A, P_TRIG_B, P_ROOT, P_ROOT_B, P_MEAS, P_CUR, P_SAVE_A, P_SAVE_B, P_DIG,
	    P_COUNT };

struct item {
	const char *label;
	void (*val)(char *b, size_t n);   /* NULL: label only */
	void (*act)(void);                /* NULL: inert */
};

struct page {
	struct item it[CELLS];
	bool (*arrow)(uint8_t key);
};

static lv_obj_t *s_cell[CELLS];
static enum menu_page s_page;
static unsigned int s_ch;            /* channel the CH menu edits */
static int64_t s_last_key;
static bool s_dirty;

static struct scope_ch_cfg chcfg(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	return c.ch[s_ch];
}

static struct scope_cfg cfg(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	return c;
}

static void close_menu(void)
{
	s_page = P_NONE;
}

/* ---- CHANNEL ---- */
static void v_cpl(char *b, size_t n) { snprintf(b, n, "%s", scope_coupling_name(chcfg().coupling)); }
static void a_cpl(void) { scope_ch_set_coupling(s_ch, (chcfg().coupling + 1) % SCOPE_CPL_COUNT); }
static void v_bw(char *b, size_t n) { snprintf(b, n, "%s", chcfg().bw_limit ? "On" : "Off"); }
static void a_bw(void) { scope_ch_set_bw_limit(s_ch, !chcfg().bw_limit); }
static void v_probe(char *b, size_t n) { snprintf(b, n, "%ux", scope_probe_x(chcfg().probe)); }
static void a_probe(void) { scope_ch_set_probe(s_ch, (chcfg().probe + 1) % SCOPE_PROBE_COUNT); }
static void v_on(char *b, size_t n) { snprintf(b, n, "%s", chcfg().on ? "On" : "Off"); }
static void a_on(void) { scope_ch_set_on(s_ch, !chcfg().on); }
static void v_inv(char *b, size_t n) { snprintf(b, n, "%s", chcfg().invert ? "On" : "Off"); }
static void a_inv(void) { scope_ch_set_invert(s_ch, !chcfg().invert); }
static void v_chn(char *b, size_t n) { snprintf(b, n, "CH%u", s_ch + 1); }
static void a_chn(void) { s_ch ^= 1; }
static void a_ch_b(void) { s_page = P_CH_B; }
static void a_ch_a(void) { s_page = P_CH_A; }

/* Left / Right: V/div; Up / Down: vertical position (4 codes = 0.16 div) */
static bool arrow_ch(uint8_t key)
{
	struct scope_ch_cfg c = chcfg();

	switch (key) {
	case KEY_LEFT:  scope_ch_set_vdiv(s_ch, c.vdiv > 0 ? c.vdiv - 1 : 0); return true;
	case KEY_RIGHT: scope_ch_set_vdiv(s_ch, MIN(c.vdiv + 1, SCOPE_VDIV_STEPS - 1)); return true;
	case KEY_UP:    scope_ch_set_vpos(s_ch, c.vpos + 4); return true;
	case KEY_DOWN:  scope_ch_set_vpos(s_ch, c.vpos - 4); return true;
	default:        return false;
	}
}

/* ---- TIME ---- */
static void v_disp(char *b, size_t n) { snprintf(b, n, "%s", cfg().disp == SCOPE_DISP_XY ? "X-Y" : "Y-T"); }
static void a_disp(void) { scope_set_disp(cfg().disp == SCOPE_DISP_XY ? SCOPE_DISP_YT : SCOPE_DISP_XY); }
static void a_hpos0(void) { scope_set_hpos(0); }
static void v_dig(char *b, size_t n) { snprintf(b, n, "%s", cfg().digital ? "On" : "Off"); }
static void v_fam(char *b, size_t n) { snprintf(b, n, "%s", scope_dig_family_name(cfg().dig_family)); }
static void a_fam(void) { scope_set_dig_family((cfg().dig_family + 1) % SCOPE_DIG_COUNT); }
/* Digital page: Low / High select the threshold Up / Down edit (volts, a tenth of the V/div per press); editing sets Custom. */
static unsigned int s_dig_sel;   /* 0 low, 1 high */
static void v_dlo(char *b, size_t n)
{
	int lo, hi;
	char t[12];
	struct scope_cfg c = cfg();

	scope_dig_mv(&c, &lo, &hi);
	a2k_fmt_si(t, sizeof(t), (float)lo / 1000.0f, "V");
	snprintf(b, n, "%s%s", s_dig_sel ? "" : ">", t);
}
static void v_dhi(char *b, size_t n)
{
	int lo, hi;
	char t[12];
	struct scope_cfg c = cfg();

	scope_dig_mv(&c, &lo, &hi);
	a2k_fmt_si(t, sizeof(t), (float)hi / 1000.0f, "V");
	snprintf(b, n, "%s%s", s_dig_sel ? ">" : "", t);
}
static void a_dlo(void) { s_dig_sel = 0; }
static void a_dhi(void) { s_dig_sel = 1; }
static bool arrow_dig(uint8_t key);
static void a_dup(void) { arrow_dig(KEY_UP); }
static void a_ddn(void) { arrow_dig(KEY_DOWN); }
static void a_to_dig(void) { s_page = P_DIG; }
static void a_to_time(void) { s_page = P_TIME; }
static bool arrow_dig(uint8_t key)
{
	struct scope_cfg c = cfg();
	int lo, hi;
	const int step = MAX(1, (int)scope_vdiv_mv(c.ch[0].vdiv) / 10);

	if (key != KEY_UP && key != KEY_DOWN) {
		return false;
	}
	scope_dig_mv(&c, &lo, &hi);
	int *t = s_dig_sel ? &hi : &lo;

	*t += key == KEY_UP ? step : -step;
	if (lo < hi) {
		scope_set_dig_custom(lo, hi);
	}
	return true;
}
static void a_dig(void) { scope_set_digital(!cfg().digital && fpga_has_digital()); }
static void v_tbpos(char *b, size_t n)
{
	char t[12];

	a2k_fmt_si(t, sizeof(t), (float)scope_acq_hpos_effective() / SCOPE_HPOS_UNIT * (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f, "s");
	snprintf(b, n, "%s", t);
}

/* Left / Right: trigger position; Up / Down: time per div (up = faster) */
static bool arrow_time(uint8_t key)
{
	uint8_t tb = scope_acq_get_timebase();
	int h = scope_acq_hpos_effective();
	int lo, hi;

	scope_acq_hpos_range(&lo, &hi);
	switch (key) {
	case KEY_UP:    scope_acq_set_timebase(tb > 0 ? tb - 1 : 0); return true;
	case KEY_DOWN:  scope_acq_set_timebase(MIN(tb + 1, a2k_tb_count - 1)); return true;
	case KEY_LEFT:  scope_set_hpos(CLAMP(h + 10, lo, hi)); return true;   /* trigger moves left: later part shown */
	case KEY_RIGHT: scope_set_hpos(CLAMP(h - 10, lo, hi)); return true;
	default:        return false;
	}
}

/* ---- TRIG ---- */
static void v_src(char *b, size_t n) { snprintf(b, n, "CH%u", scope_acq_trig_src() + 1); }
static void a_src(void) { scope_set_trig_src(cfg().trig_src ^ 1); }
static void v_slope(char *b, size_t n)
{
	static const char * const nm[] = { "Rise", "Fall", "Both" };
	uint8_t l, e;

	scope_acq_get_trigger(&l, &e);
	snprintf(b, n, "%s", nm[MIN(e, 2)]);
}
static void a_slope(void)
{
	uint8_t l, e;

	scope_acq_get_trigger(&l, &e);
	scope_acq_set_trigger(l, (e + 1) % (FPGA_EDGE_ANY + 1));
}
static void v_sweep(char *b, size_t n) { snprintf(b, n, "%s", scope_sweep_name(cfg().sweep)); }
static void a_sweep(void)
{
	scope_set_sweep((cfg().sweep + 1) % SCOPE_SWEEP_COUNT);
	if (!scope_acq_running()) {
		scope_acq_start();   /* re-arm, like stock after changing the sweep */
	}
}
static void a_trig_b(void) { s_page = P_TRIG_B; }
static void a_trig_a(void) { s_page = P_TRIG_A; }
static void a_force(void) { scope_acq_force(); }
static void a_50(void) { scope_acq_trigger_50(); }
static void v_run(char *b, size_t n) { snprintf(b, n, "%s", scope_status_name(scope_acq_status())); }

/* Up / Down: trigger level */
static bool arrow_trig(uint8_t key)
{
	uint8_t l, e;

	scope_acq_get_trigger(&l, &e);
	if (key == KEY_UP) {
		scope_acq_set_trigger(MIN(l + 4, SCOPE_ACQ_LEVEL_MAX), e);
	} else if (key == KEY_DOWN) {
		scope_acq_set_trigger(MAX(l - 4, SCOPE_ACQ_LEVEL_MIN), e);
	} else {
		return false;
	}
	return true;
}

/* ---- Enter / scope menu ---- */
static void a_to_meas(void) { s_page = P_MEAS; }
static void a_to_cur(void) { s_page = P_CUR; }
static void a_to_save(void) { s_page = P_SAVE_A; }
static void a_root_b(void) { s_page = P_ROOT_B; }
static void a_root_a(void) { s_page = P_ROOT; }
static void a_sv_b(void) { s_page = P_SAVE_B; }
static void a_default(void)
{
	struct scope_setup d;

	scope_setup_default(&d);
	scope_setup_apply(&d);
	scope_view_defaults();
}
static void v_mfn(char *b, size_t n) { snprintf(b, n, "%s", scope_mfn_name(scope_view()->mfn)); }
static void a_mfn(void) { scope_view()->mfn = (scope_view()->mfn + 1) % SCOPE_MFN_COUNT; }
static void a_autoset(void) { scope_autoset_start(); close_menu(); }


static const struct page pages[P_COUNT] = {
	[P_CH_A] = { { { "Coupl", v_cpl, a_cpl }, { "BW lim", v_bw, a_bw }, { "Probe", v_probe, a_probe },
		       { "More", v_chn, a_ch_b } }, arrow_ch },
	[P_CH_B] = { { { "Channel", v_on, a_on }, { "Invert", v_inv, a_inv }, { "Select", v_chn, a_chn },
		       { "Back", NULL, a_ch_a } }, arrow_ch },
	[P_TIME] = { { { "Mode", v_disp, a_disp }, { "Pos 0", v_tbpos, a_hpos0 }, { "Digital", v_dig, a_dig },
		       { "Logic >", v_fam, a_to_dig } }, arrow_time },
	[P_DIG] = { { { "Logic", v_fam, a_fam }, { "Low", v_dlo, a_dlo }, { "High", v_dhi, a_dhi },
		      { "Back", NULL, a_to_time } }, arrow_dig },
	[P_TRIG_A] = { { { "Source", v_src, a_src }, { "Slope", v_slope, a_slope }, { "Sweep", v_sweep, a_sweep },
			 { "More", v_run, a_trig_b } }, arrow_trig },
	[P_TRIG_B] = { { { "Force", NULL, a_force }, { "Level 50%", NULL, a_50 }, { NULL, NULL, NULL },
			 { "Back", NULL, a_trig_a } }, arrow_trig },
	[P_ROOT] = { { { "Measure", NULL, a_to_meas }, { "Cursor", NULL, a_to_cur }, { "Save", NULL, a_to_save },
		       { "More", NULL, a_root_b } }, NULL },
	[P_ROOT_B] = { { { "Autoset", NULL, a_autoset }, { "Default", NULL, a_default }, { "Enter key", v_mfn, a_mfn },
			 { "Back", NULL, a_root_a } }, NULL },
	[P_MEAS] = { { { "M1", mn_v_m0, mn_a_m0 }, { "M2", mn_v_m1, mn_a_m1 }, { "M3", mn_v_m2, mn_a_m2 }, { "M4", mn_v_m3, mn_a_m3 } },
		     mn_arrow_meas },
	[P_CUR] = { { { "Mode", mn_v_cmode, mn_a_cmode }, { "Source", mn_v_csrc, mn_a_csrc }, { "Cursor", mn_v_csel, mn_a_csel },
		      { NULL, NULL, NULL } }, mn_arrow_cur },
	[P_SAVE_A] = { { { "Slot", mn_v_slot, mn_a_slot }, { "Save wave", mn_v_wsave, mn_a_wsave }, { "Recall", mn_v_wload, mn_a_wload },
			 { "Setups", NULL, a_sv_b } }, NULL },
	[P_SAVE_B] = { { { "Save C1", mn_v_s1, mn_a_s1 }, { "Recall C1", mn_v_l1, mn_a_l1 }, { "Save C2", mn_v_s2, mn_a_s2 },
			 { "Recall C2", mn_v_l2, mn_a_l2 } }, NULL },
};

void scope_menus_create(lv_obj_t *parent, int y, int h)
{
	for (int i = 0; i < CELLS; i++) {
		lv_obj_t *c = lv_obj_create(parent);

		lv_obj_set_pos(c, i * 80, y);
		lv_obj_set_size(c, 80, h);
		lv_obj_set_style_bg_color(c, lv_color_make(0x20, 0x30, 0x50), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(c, LV_OPA_COVER, LV_PART_MAIN);
		lv_obj_set_style_border_color(c, lv_color_make(0x60, 0x60, 0x60), LV_PART_MAIN);
		lv_obj_set_style_border_width(c, 1, LV_PART_MAIN);
		lv_obj_set_style_radius(c, 0, LV_PART_MAIN);
		lv_obj_set_style_pad_all(c, 0, LV_PART_MAIN);
		lv_obj_set_scrollable(c, false);
		lv_obj_t *l = lv_label_create(c);

		lv_obj_set_style_text_font(l, &aw_s12, LV_PART_MAIN);
		lv_obj_set_style_text_color(l, lv_color_white(), LV_PART_MAIN);
		lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
		lv_obj_set_width(l, 78);
		lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
		lv_label_set_text(l, "");
		lv_obj_set_hidden(c, true);
		s_cell[i] = c;
	}
	s_page = P_NONE;
	s_dirty = true;
}

void scope_menus_destroy(void)
{
	memset((void *)s_cell, 0, sizeof(s_cell));   /* the screen delete took the objects */
	s_page = P_NONE;
	scope_menus_set_frame(NULL);
}

bool scope_menus_visible(void)
{
	return s_page != P_NONE;
}

static void open(enum menu_page p)
{
	s_page = s_page == p ? P_NONE : p;
}

static void multifn(void)
{
	switch (scope_view()->mfn) {
	case SCOPE_MFN_SAVE_WAVE: mn_a_wsave(); break;
	case SCOPE_MFN_CURSORS:   mn_a_cmode(); break;
	case SCOPE_MFN_FORCE:     scope_acq_force(); break;
	case SCOPE_MFN_TRIG50:    scope_acq_trigger_50(); break;
	default:                  open(P_ROOT); break;
	}
}

bool scope_menus_key(uint8_t key)
{
	s_last_key = k_uptime_get();
	s_dirty = true;
	switch (key) {
	case KEY_CHANNEL:
		if (s_page == P_CH_A || s_page == P_CH_B) {
			if (s_ch == 0) {
				s_ch = 1;
				s_page = P_CH_A;
			} else {
				s_ch = 0;
				close_menu();
			}
		} else {
			s_page = P_CH_A;
		}
		return true;
	case KEY_TIME:
		open(P_TIME);
		return true;
	case KEY_TRIG:
		open(P_TRIG_A);
		return true;
	case KEY_AUTO:
		scope_autoset_start();
		close_menu();
		return true;
	case KEY_ENTER:
		if (s_page == P_NONE) {
			multifn();
		} else if (s_page == P_ROOT || s_page == P_CH_A || s_page == P_TIME || s_page == P_TRIG_A) {
			close_menu();
		} else {
			s_page = P_ROOT;
		}
		return true;
	default:
		break;
	}
	if (s_page == P_NONE) {
		return false;
	}
	const struct page *p = &pages[s_page];

	if (key >= KEY_F1 && key <= KEY_F4) {
		const struct item *it = &p->it[key - KEY_F1];

		if (it->act) {
			it->act();
		}
		return true;
	}
	return p->arrow ? p->arrow(key) : false;
}

void scope_menus_tick(void)
{
	if (!s_cell[0]) {
		return;
	}
	if (s_page != P_NONE && k_uptime_get() - s_last_key > IDLE_MS) {
		close_menu();
		s_dirty = true;
	}
	if (s_page == P_NONE) {
		if (s_dirty) {
			for (int i = 0; i < CELLS; i++) {
				lv_obj_set_hidden(s_cell[i], true);
			}
			s_dirty = false;
		}
		return;
	}
	const struct page *p = &pages[s_page];

	for (int i = 0; i < CELLS; i++) {
		char v[16] = "", t[40];
		const struct item *it = &p->it[i];

		if (it->val) {
			it->val(v, sizeof(v));
		}
		snprintf(t, sizeof(t), "%s\n%s", it->label ? it->label : "", v);
		lv_obj_t *lb = lv_obj_get_child(s_cell[i], 0);

		if (strcmp(lv_label_get_text(lb), t)) {   /* setter invalidates on equal text (awto-2000#289) */
			lv_label_set_text(lb, t);
		}
		lv_obj_set_hidden(s_cell[i], false);
	}
}

#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>

/* `menu <s1|l1|s2|l2|wsave|wload>`: run the Save/Recall action the softkey runs and print its result cell (bench path, no keypad). */
static int cmd_menu(const struct shell *sh, size_t argc, char **argv)
{
	static const struct { const char *n; void (*act)(void); void (*val)(char *, size_t); } t[] = {
		{ "s1", mn_a_s1, mn_v_s1 }, { "l1", mn_a_l1, mn_v_l1 }, { "s2", mn_a_s2, mn_v_s2 }, { "l2", mn_a_l2, mn_v_l2 },
		{ "wsave", mn_a_wsave, mn_v_wsave }, { "wload", mn_a_wload, mn_v_wload }, { "dig", a_dig, v_dig }, { "fam", a_fam, v_fam }, { "lo", a_dlo, v_dlo }, { "hi", a_dhi, v_dhi }, { "up", a_dup, v_dlo }, { "dn", a_ddn, v_dhi },
	};

	if (argc > 1 && !strcmp(argv[1], "wstat")) {
		uint32_t n, max_us, exp;

		mn_wload_stat(&n, &max_us, &exp);
		shell_print(sh, "menu wload n %u max %u us expired %u", n, max_us, exp);
		return 0;
	}
	for (size_t i = 0; argc > 1 && i < ARRAY_SIZE(t); i++) {
		if (!strcmp(argv[1], t[i].n)) {
			char v[16];

			t[i].act();
			t[i].val(v, sizeof(v));
			shell_print(sh, "menu %s: cell '%s' (rc %d)", t[i].n, v, mn_fb_rc());
			return 0;
		}
	}
	shell_error(sh, "menu s1|l1|s2|l2|wsave|wload|dig");
	return -EINVAL;
}
SHELL_CMD_ARG_REGISTER(menu, NULL, "menu <s1|l1|s2|l2|wsave|wload|dig|fam|lo|hi|up|dn>: softkey action (Save/Recall, Time > Digital), prints the cell text", cmd_menu, 2, 0);
#endif
