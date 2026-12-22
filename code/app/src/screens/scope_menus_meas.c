#include "screens/scope_menus_priv.h"
#include "screens/keys.h"
#include "scope_view.h"
#include "a2k/dsp/meas_all.h"
#include <stdio.h>
#include <zephyr/sys/util.h>

static unsigned int s_meas_sel;

/* ---- measurements ---- */
static void v_m(char *b, size_t n, unsigned int i)
{
	const struct scope_meas_slot *m = &scope_view()->meas[i];

	snprintf(b, n, "%s%s", a2k_meas_name(m->item), m->src ? "/2" : "/1");
}
void mn_v_m0(char *b, size_t n) { v_m(b, n, 0); }
void mn_v_m1(char *b, size_t n) { v_m(b, n, 1); }
void mn_v_m2(char *b, size_t n) { v_m(b, n, 2); }
void mn_v_m3(char *b, size_t n) { v_m(b, n, 3); }
/* First press selects the slot, a second press on the selected slot flips its source */
static void a_m(unsigned int i)
{
	if (s_meas_sel == i) {
		scope_view()->meas[i].src ^= 1;
	}
	s_meas_sel = i;
}
void mn_a_m0(void) { a_m(0); }
void mn_a_m1(void) { a_m(1); }
void mn_a_m2(void) { a_m(2); }
void mn_a_m3(void) { a_m(3); }
bool mn_arrow_meas(uint8_t key)
{
	struct scope_meas_slot *m = &scope_view()->meas[s_meas_sel];

	if (key == KEY_LEFT || key == KEY_UP) {
		m->item = (m->item + A2K_M_COUNT - 1) % A2K_M_COUNT;
	} else if (key == KEY_RIGHT || key == KEY_DOWN) {
		m->item = (m->item + 1) % A2K_M_COUNT;
	} else {
		return false;
	}
	return true;
}

/* ---- cursors ---- */
void mn_v_cmode(char *b, size_t n)
{
	static const char * const nm[] = { "Off", "Volt", "Time" };

	snprintf(b, n, "%s", nm[scope_view()->cur_mode % SCOPE_CUR_MODES]);
}
void mn_a_cmode(void) { scope_view()->cur_mode = (scope_view()->cur_mode + 1) % SCOPE_CUR_MODES; }
void mn_v_csrc(char *b, size_t n) { snprintf(b, n, "CH%u", scope_view()->cur_src + 1); }
void mn_a_csrc(void) { scope_view()->cur_src ^= 1; }
void mn_v_csel(char *b, size_t n) { snprintf(b, n, "%c", scope_view()->cur_sel ? 'B' : 'A'); }
void mn_a_csel(void) { scope_view()->cur_sel ^= 1; }
bool mn_arrow_cur(uint8_t key)
{
	struct scope_view *v = scope_view();
	uint8_t *p = &v->cur_pos[v->cur_mode == SCOPE_CUR_TIME][v->cur_sel];
	int d = key == KEY_UP || key == KEY_LEFT ? -2 : key == KEY_DOWN || key == KEY_RIGHT ? 2 : 0;

	if (!d || v->cur_mode == SCOPE_CUR_OFF) {
		return d != 0;
	}
	*p = (uint8_t)CLAMP((int)*p + d, 0, 255);
	return true;
}

