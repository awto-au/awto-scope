/* Vehicle diagnosis: apply a preset through the public scope_acq / fpga API, plus bench shell `auto`.
 */
#include "screens/screen_auto.h"
#include "scope_acq.h"
#include "scope_cfg.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/fpga.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

LOG_MODULE_REGISTER(aw2_auto, LOG_LEVEL_INF);

#define MAX_TB_NS 2000000u   /* a2k_tb_ns[] last step; 500 s/div needs WS-S */

/* Relays of both channels: 2 x (pulse + settle), one acquisition poll to see the change, x1.25. */
#define AFE_VERIFY_MS ((2 * (FPGA_AFE_PULSE_MS + FPGA_AFE_SETTLE_MS) + CONFIG_LV_DEF_REFR_PERIOD) * 5 / 4)

static bool afe_applied(unsigned int ch)
{
	struct fpga_afe want, have;

	scope_cfg_afe(ch, &want);
	return fpga_afe_get(ch, &have) == 0 && have.mv_per_div == want.mv_per_div && have.dc == want.dc &&
	       have.bw_limit == want.bw_limit && have.gnd == want.gnd && have.off == want.off;
}

/* The capture thread writes the relays: wait for them while the scope runs. A stopped scope applies at the
 * next start, nothing to verify. */
static int afe_verify(bool ch2)
{
	const int64_t t0 = k_uptime_get();

	while (scope_acq_running()) {
		if (afe_applied(0) && (!ch2 || afe_applied(1)) && scope_acq_cfg_applied()) {
			return 0;
		}
		if (k_uptime_get() - t0 > AFE_VERIFY_MS) {
			LOG_WRN("auto: front end not applied after %lld ms (limit %d ms)", k_uptime_get() - t0,
				(int)AFE_VERIFY_MS);
			return -EIO;
		}
		k_sleep(K_MSEC(5));
	}
	return 0;
}

/* Trigger position (% of the screen from the left) and sweep, each read back from the live state;
 * -ERANGE when the position can't be placed at this timebase (roll, digital), -EIO when the sweep didn't take. */
static int hpos_sweep_apply(const struct auto_preset *p)
{
	const int want = CLAMP(((50 - (int)p->hpos_pct) * SCOPE_HPOS_UNIT * A2K_HDIV) / 100, -SCOPE_HPOS_MAX,
			       SCOPE_HPOS_MAX);
	struct scope_cfg c;

	scope_set_hpos(want);
	if (p->flags & AUTO_F_AUTO) {
		scope_set_sweep(SCOPE_SWEEP_AUTO);
	}
	scope_cfg_get(&c);
	if (scope_acq_hpos_effective() != want) {
		return -ERANGE;
	}
	return (p->flags & AUTO_F_AUTO) && c.sweep != SCOPE_SWEEP_AUTO ? -EIO : 0;
}

static unsigned int probe_index(uint8_t x)
{
	for (unsigned int i = 0; i < SCOPE_PROBE_COUNT; i++) {
		if (scope_probe_x(i) == x) {
			return i;
		}
	}
	return 0;
}

/* Preset channel into scope_cfg: V/div, coupling and probe are read back from there (afe_sync applies them). */
static uint16_t set_channel(struct scope_cfg *c, unsigned int ch, uint32_t shown_mv, uint8_t probe,
			    bool ac, bool *clipped)
{
	struct scope_ch_cfg *h = &c->ch[ch];
	uint32_t want = shown_mv / probe;

	h->on = true;
	h->vdiv = scope_vdiv_step_ceil(want);
	*clipped |= want > scope_vdiv_mv(h->vdiv);
	h->coupling = ac ? SCOPE_CPL_AC : SCOPE_CPL_DC;
	h->probe = probe_index(probe);
	return scope_vdiv_mv(h->vdiv);
}

int screen_auto_apply(uint16_t id, struct auto_result *r)
{
	struct auto_result local;
	struct scope_cfg c;

	if (!r) {
		r = &local;
	}
	*r = (struct auto_result){ 0 };
	if (id >= auto_preset_count) {
		return -EINVAL;
	}
	const struct auto_preset *p = &auto_presets[id];

	scope_cfg_get(&c);
	uint16_t mv1 = set_channel(&c, 0, p->c1_mv, p->probe1, p->flags & AUTO_F_AC1, &r->range_clipped);

	if (p->c2_mv) {
		set_channel(&c, 1, p->c2_mv, p->probe2, p->flags & AUTO_F_AC2, &r->range_clipped);
	}
	scope_cfg_set(&c);

	int tb = a2k_tb_ceil((float)p->tb_ns);

	if (tb < 0) {
		tb = a2k_tb_count - 1;
		r->tb_clamped = true;
	}
	scope_acq_set_timebase((uint8_t)tb);
	r->tb_ns = a2k_tb_ns[tb];

	scope_set_trig_src(0);   /* the preset level is CH1's */
	r->rc = afe_verify(p->c2_mv != 0);
	uint8_t code = 0;

	if (r->rc == 0) {   /* the level code needs the applied relays, gain and position */
		r->rc = scope_acq_level_from_volts((float)p->trig_mv / 1000.0f, &code);
		if (r->rc == 0) {
			scope_acq_set_trigger(code, (p->flags & AUTO_F_FALL) ? FPGA_EDGE_FALLING : FPGA_EDGE_RISING);
		}
	}
	if (r->rc == 0) {
		r->rc = hpos_sweep_apply(p);
	}
	LOG_INF("auto %u '%s': %u mV/div, tb %u ns, trig code %u rc %d", id, p->name, mv1, r->tb_ns, code, r->rc);
	return r->rc;
}

void screen_auto_hint_text(uint16_t id, const struct auto_result *r, char *buf, size_t n)
{
	if (r && r->tb_clamped) {
		snprintf(buf, n, "Slower timebase wanted; limit reached");
	} else if (r && r->rc == -ERANGE) {
		snprintf(buf, n, "Trigger level/position not applied");
	} else if (r && r->rc) {
		snprintf(buf, n, "Front end error %d", r->rc);
	} else {
		snprintf(buf, n, "%s", auto_presets[id].hint);
	}
}

#if defined(CONFIG_SHELL)
static int cmd_list(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	for (unsigned int g = 0; g < auto_group_count; g++) {
		shell_print(sh, "%s", auto_groups[g].name);
		for (unsigned int i = 0; i < auto_groups[g].count; i++) {
			shell_print(sh, "  %2u %s", auto_groups[g].first + i,
				    auto_presets[auto_groups[g].first + i].name);
		}
	}
	return 0;
}

static int parse_id(const struct shell *sh, char *s, unsigned long *id)
{
	char *end;

	*id = strtoul(s, &end, 10);
	if (*end || *id >= auto_preset_count) {
		shell_error(sh, "id 0..%u", auto_preset_count - 1);
		return -EINVAL;
	}
	return 0;
}

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long id;

	ARG_UNUSED(argc);
	if (parse_id(sh, argv[1], &id)) {
		return -EINVAL;
	}
	const struct auto_preset *p = &auto_presets[id];

	shell_print(sh, "%s | %s", p->name, p->hint);
	shell_print(sh, "CH1 %u mV/div %u:1, CH2 %u mV/div %u:1, %u ns/div, trig %d mV flags 0x%x hpos %u%%",
		    p->c1_mv, p->probe1, p->c2_mv, p->probe2, p->tb_ns, (int)p->trig_mv, p->flags,
		    p->hpos_pct);
	return 0;
}

static int cmd_apply(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long id;
	struct auto_result r;

	ARG_UNUSED(argc);
	if (parse_id(sh, argv[1], &id)) {
		return -EINVAL;
	}
	int rc = screen_auto_apply((uint16_t)id, &r);

	shell_print(sh, "applied %lu '%s': tb %u ns%s%s rc %d (press SCOPE to view)", id,
		    auto_presets[id].name, r.tb_ns, r.tb_clamped ? " CLAMPED" : "",
		    r.range_clipped ? " RANGE-CLIPPED" : "", rc);
	return rc;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_auto,
	SHELL_CMD(list, NULL, "list presets by group", cmd_list),
	SHELL_CMD_ARG(info, NULL, "info <id>: preset values", cmd_info, 2, 0),
	SHELL_CMD_ARG(apply, NULL, "apply <id>: set front end, timebase, trigger (no screen change)",
		      cmd_apply, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(auto, &sub_auto, "Vehicle diagnosis presets", NULL);
#endif
