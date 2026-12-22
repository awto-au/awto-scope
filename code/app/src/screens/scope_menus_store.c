#include "screens/scope_menus_priv.h"
#include "scope_store.h"
#include <errno.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(wload, LOG_LEVEL_INF);

static unsigned int s_slot;          /* wave slot being edited */
static struct scope_frame *s_frame;   /* the screen's frame; a recall loads straight into it, on the UI thread only */
static bool s_recall_pending;
static k_tid_t s_ui;                  /* the thread that renders: set by scope_menus_take_recall */
static volatile bool s_wload_req;     /* a shell-thread recall waiting for the UI thread */
static K_SEM_DEFINE(s_wload_done, 0, 1);
static uint32_t s_wl_n, s_wl_max_us, s_wl_exp;   /* shell-thread recall latency, for the bench (`menu wstat`) */
/* The UI thread reaches take_recall once per supervisor loop: 1.25 x worst, bench/results/waits_bench/20261223-021457.json.
 * Expiry: the recall reports -ETIMEDOUT (the scope screen is not the active one) and logs limit and elapsed time. */
#define WLOAD_WAIT_US 21640

void scope_menus_set_frame(struct scope_frame *f)
{
	s_frame = f;
}

static void wload_do(void);

bool scope_menus_take_recall(void)
{
	s_ui = k_current_get();
	if (s_wload_req) {
		s_wload_req = false;
		wload_do();
		k_sem_give(&s_wload_done);
	}
	bool p = s_recall_pending;

	s_recall_pending = false;
	return p;
}

/* ---- save / recall ---- */
void mn_v_slot(char *b, size_t n) { snprintf(b, n, "W%u%s", s_slot + 1, scope_store_wave_used(s_slot) ? "*" : ""); }
void mn_a_slot(void) { s_slot = (s_slot + 1) % SCOPE_STORE_WAVES; }
/* Result of the last save / recall shown in its own cell for FB_MS. The message is read for ~2 s, then the cell
 * returns to its idle text. */
#define FB_MS 2000
static void (*s_fb_act)(void);
static int s_fb_rc;
static int64_t s_fb_until;

static void fb_set(void (*act)(void), int rc)
{
	s_fb_act = act;
	s_fb_rc = rc;
	s_fb_until = k_uptime_get() + FB_MS;
}

static void fb_val(void (*act)(void), char *b, size_t n, const char *idle, const char *ok)
{
	if (s_fb_act == act && k_uptime_get() < s_fb_until) {
		if (s_fb_rc == 0) {
			snprintf(b, n, "%s", ok);
		} else if (s_fb_rc == -ENOENT) {
			snprintf(b, n, "empty");
		} else if (s_fb_rc == -ENODATA) {
			snprintf(b, n, "no frame");
		} else {
			snprintf(b, n, "err %d", s_fb_rc);
		}
	} else {
		snprintf(b, n, "%s", idle);
	}
}
void mn_a_wsave(void);
void mn_a_wload(void);
void mn_v_wsave(char *b, size_t n) { fb_val(mn_a_wsave, b, n, "RAM only", "kept (RAM)"); }
void mn_v_wload(char *b, size_t n) { fb_val(mn_a_wload, b, n, "", ""); }
void mn_a_wsave(void)
{
	if (s_frame && s_frame->seq) {
		fb_set(mn_a_wsave, scope_store_save_wave(s_slot, s_frame));
	} else {
		fb_set(mn_a_wsave, -ENODATA);
	}
}
static void wload_do(void)
{
	int rc = s_frame ? scope_store_load_wave(s_slot, s_frame) : -ENODATA;

	fb_set(mn_a_wload, rc);
	if (rc == 0) {
		scope_acq_stop();
		s_recall_pending = true;
	}
}

void mn_a_wload(void)
{
	if (k_current_get() == s_ui) {
		wload_do();
		return;
	}
	k_sem_reset(&s_wload_done);
	s_wload_req = true;   /* the frame is the UI thread's: it loads on its next render */
	const uint32_t c0 = k_cycle_get_32();
	const int rc = k_sem_take(&s_wload_done, K_USEC(WLOAD_WAIT_US));
	const uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - c0);

	if (rc != 0) {
		s_wload_req = false;
		s_wl_exp++;
		LOG_WRN("wload: UI thread did not take the recall: limit %d us, elapsed %u us", WLOAD_WAIT_US, us);
		fb_set(mn_a_wload, -ETIMEDOUT);
	} else {
		s_wl_n++;
		s_wl_max_us = MAX(s_wl_max_us, us);
	}
}
void mn_wload_stat(uint32_t *n, uint32_t *max_us, uint32_t *expired)
{
	*n = s_wl_n;
	*max_us = s_wl_max_us;
	*expired = s_wl_exp;
}
void mn_a_s1(void);
void mn_a_l1(void);
void mn_a_s2(void);
void mn_a_l2(void);
static void save_setup(unsigned int n)
{
	struct scope_setup s;

	scope_setup_get(&s);
	fb_set(n ? mn_a_s2 : mn_a_s1, scope_store_save_setup(n, &s));
}
static void load_setup(unsigned int n)
{
	struct scope_setup s;
	int rc = scope_store_load_setup(n, &s);

	fb_set(n ? mn_a_l2 : mn_a_l1, rc);
	if (rc == 0) {
		scope_setup_apply(&s);
	}
}
void mn_a_s1(void) { save_setup(0); }
void mn_a_l1(void) { load_setup(0); }
void mn_a_s2(void) { save_setup(1); }
void mn_a_l2(void) { load_setup(1); }
void mn_v_s1(char *b, size_t n) { fb_val(mn_a_s1, b, n, "", "saved"); }
void mn_v_l1(char *b, size_t n) { fb_val(mn_a_l1, b, n, "", "loaded"); }
void mn_v_s2(char *b, size_t n) { fb_val(mn_a_s2, b, n, "", "saved"); }
void mn_v_l2(char *b, size_t n) { fb_val(mn_a_l2, b, n, "", "loaded"); }

int mn_fb_rc(void)
{
	return s_fb_rc;
}
