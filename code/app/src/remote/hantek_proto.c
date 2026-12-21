#include "remote/hantek_proto.h"

#include "a2k/dsp/awg_wave.h"
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/unit_id.h"
#include "a2k_board/usb_scope.h"
#include "scope_acq.h"
#include "scope_autoset.h"
#include "scope_cfg.h"

LOG_MODULE_REGISTER(hantek, LOG_LEVEL_INF);

#define FW_VERSION  "aw2-0.1"
#define SERIAL_LEN  35        /* stock sends 0x27 = 4 + 32 + 3 */
#define VERSION_LEN 20
#define WAVE_MAX    6144u     /* stock capture buffer; a longer window overruns it there */
#define KEY_Q       8
#define ARB_BYTES   (2u * A2K_AWG_PTS)   /* stock: slot complete at 0x400 bytes */
#define HPOS_MID    150       /* stock trigger position, 25 per div from the left edge */
#define LEVEL_BIAS  28        /* stock level + 100 -> ADC code: 128 + level = value + 28 */

static struct ht_scope s_sc;
static struct ht_awg s_awg;
static uint8_t s_fn;
static uint8_t s_remote;
static uint8_t s_keys[KEY_Q];
static uint8_t s_nkeys;
static uint8_t s_tx[HT_PKT];   /* last reply: an unhandled read re-sends it, as stock does */
static size_t s_tx_len;
static uint16_t s_cursor;
static bool s_rearm;
static struct scope_frame s_frame;
static struct {
	uint16_t cmds, ignored, refused, waves;
} s_st;

bool hantek_proto_key(uint8_t code)
{
	if (!s_remote) {
		return false;
	}
	if (s_nkeys < KEY_Q) {
		s_keys[s_nkeys++] = code;
	}
	return true;
}

static void send(size_t len)
{
	int err;

	if (len == 0) {
		return;
	}
	s_tx_len = len;
	err = usb_scope_tx(s_tx, len);
	if (err) {
		LOG_WRN("reply %u B dropped (%d)", (unsigned int)len, err);
	}
}

static void resend(void)
{
	send(s_tx_len);
}

/* ── scope ───────────────────────────────────────────────────────────── */

static uint8_t level_code(uint8_t v)
{
	return (uint8_t)(v + LEVEL_BIAS);
}

/* Run, timebase and trigger can change from the UI or SCPI: report the live value. */
static void sync_live(void)
{
	uint8_t lvl, edge;
	const uint8_t tb = scope_acq_get_timebase();

	s_sc.run = scope_acq_running();
	if (s_sc.tb < a2k_tb_count) {
		s_sc.tb = tb;   /* a shadow beyond the table stays: the live value is its clamp */
	}
	scope_acq_get_trigger(&lvl, &edge);
	s_sc.level = (uint8_t)CLAMP((int)lvl - LEVEL_BIAS, 0, 200);
	s_sc.slope = edge;
}

static void trigger_apply(void)
{
	scope_acq_set_trigger(level_code(s_sc.level), s_sc.slope);   /* slope 0/1/2 = FPGA_EDGE_* */
}

static void wave_done(void)
{
	s_cursor = 0;
	if (s_rearm) {
		s_rearm = false;
		scope_acq_start();
	}
}

static void ch_apply(unsigned int ch, unsigned int idx)
{
	const uint8_t v = s_sc.ch[ch][idx];

	switch (idx) {
	case HT_CH_ON:
		scope_ch_set_on(ch, v);
		break;
	case HT_CH_COUPLE:
		scope_ch_set_coupling(ch, v);   /* 0 AC, 1 DC, 2 GND in both */
		break;
	case HT_CH_PROBE:
		scope_ch_set_probe(ch, v);
		break;
	case HT_CH_BW:
		scope_ch_set_bw_limit(ch, v);
		break;
	case HT_CH_VDIV:
		scope_ch_set_vdiv(ch, v);
		break;
	default:
		scope_ch_set_vpos(ch, (int)v - 100);
		break;
	}
}

static void scope_set(const struct ht_req *r)
{
	const bool action = r->cmd == HT_SC_RESET || r->cmd == HT_SC_AUTO;

	if (!ht_scope_set(&s_sc, r) && !action) {
		s_st.ignored++;
		LOG_WRN("scope set %02x = %02x ignored", r->cmd, ht_d8(r, 0));
		return;
	}
	switch (r->cmd) {
	case HT_SC_RUN:
		if (s_sc.run) {
			scope_acq_start();
		} else {
			scope_acq_stop();
		}
		break;
	case HT_SC_RESET:
		wave_done();
		break;
	case HT_SC_TB:
		scope_acq_set_timebase(s_sc.tb);
		break;
	case HT_SC_SLOPE:
	case HT_SC_LEVEL:
	case HT_SC_LEVEL_H:
		trigger_apply();
		break;
	case HT_SC_HPOS:
		scope_set_hpos(CLAMP((HPOS_MID - s_sc.hpos) * 2, -SCOPE_HPOS_MAX, SCOPE_HPOS_MAX));
		break;
	case HT_SC_SRC:
		if (s_sc.src < SCOPE_CHANNELS) {
			scope_set_trig_src(s_sc.src);
		}
		break;
	case HT_SC_SWEEP:
		scope_set_sweep(s_sc.sweep);
		break;
	case HT_SC_AUTO:
		scope_autoset_start();
		break;
	default:
		if (r->cmd < 12) {
			ch_apply(r->cmd / 6u, r->cmd % 6u);
		}
		break;
	}
}

static const uint8_t NOT_READY[12] = { 0, 0, 0xff, 0xff, 0, 0, 0xff, 0xff, 0, 0, 0xff, 0xff };

/* Enabled channels' sample sources, 0 V for a channel the capture does not hold. */
static unsigned int wave_src(const uint8_t *src[2])
{
	const bool c1 = s_sc.ch[0][HT_CH_ON], c2 = s_sc.ch[1][HT_CH_ON];
	const uint8_t *const have2 = s_frame.mv_per_div2 ? s_frame.s2 : NULL;

	if (c1 && c2) {
		src[0] = s_frame.s;
		src[1] = have2;
		return 2;
	}
	src[0] = c2 ? have2 : s_frame.s;
	src[1] = NULL;
	return 1;
}

static void wave_read(const struct ht_req *r)
{
	const uint32_t want = ht_d16(r, 0) + ht_d16(r, 2);
	const uint16_t end = (uint16_t)MIN(want, WAVE_MAX);
	const uint8_t *src[2];
	size_t n;

	if (s_cursor >= end) {
		s_cursor = 0;   /* stock underflows here; start over */
	}
	if (s_cursor == 0) {
		/* Captures run on demand while running: wait for one under the current settings, then freeze. */
		const bool was_running = scope_acq_running();
		const bool ok = end != 0 && scope_acq_fresh(&s_frame);

		if (was_running) {
			s_rearm = true;
			scope_acq_stop();
		}
		if (!ok) {
			memcpy(s_tx, NOT_READY, sizeof(NOT_READY));
			send(sizeof(NOT_READY));
			wave_done();
			return;
		}
		s_st.waves++;
	}
	n = MIN((size_t)(end - s_cursor), (size_t)HT_PKT);
	ht_wave_fill(s_tx, s_cursor, n, end, wave_src(src), src, FPGA_CAPTURE_DEPTH);
	s_cursor += n;
	send(n);
	if (s_cursor >= end) {
		wave_done();
	}
}

/* 0x17: both rings back to back, 64 B packets without a request each. Ends with a zero
 * length packet when the total is a multiple of 64, so a read-until-short host terminates. */
static void raw_read(void)
{
	const bool en[2] = { s_sc.ch[0][HT_CH_ON], s_sc.ch[1][HT_CH_ON] };
	uint32_t seen = 0;
	size_t total = 0;

	if ((!en[0] && !en[1]) || !scope_acq_latest(&s_frame, &seen)) {
		s_tx[0] = HT_MARK;
		send(1);
		return;
	}
	for (unsigned int ch = 0; ch < 2; ch++) {
		const uint8_t *s = ch == 0 ? s_frame.s : (s_frame.mv_per_div2 ? s_frame.s2 : NULL);

		for (size_t off = 0; en[ch] && off < FPGA_CAPTURE_DEPTH; off += HT_PKT) {
			const size_t n = MIN((size_t)HT_PKT, (size_t)FPGA_CAPTURE_DEPTH - off);

			if (s == NULL) {
				memset(s_tx, 0x80, n);
			}
			if (usb_scope_tx(s != NULL ? s + off : s_tx, n)) {
				return;
			}
			total += n;
		}
	}
	if (total % HT_PKT == 0) {
		usb_scope_tx_zlp();
	}
}

static void scope_read(const struct ht_req *r)
{
	sync_live();
	if (r->cmd == HT_SC_ALL) {
		send(ht_scope_pack_all(&s_sc, s_tx));
	} else if (r->cmd == HT_SC_WAVE) {
		wave_read(r);
	} else if (r->cmd == HT_SC_RAW) {
		raw_read();
	} else {
		send(ht_scope_pack(&s_sc, r->cmd, s_tx));   /* 0x13 and >= 0x18: no reply */
	}
}

/* ── DMM ─────────────────────────────────────────────────────────────── */

/* Stock mode number -> meter function. */
static const enum dmm_func DMM_MODE[11] = {
	DMM_FN_ACA, DMM_FN_DCA, DMM_FN_ACMA, DMM_FN_DCMA, DMM_FN_MV, DMM_FN_DCV,
	DMM_FN_ACV, DMM_FN_CAP, DMM_FN_OHM, DMM_FN_CONT, DMM_FN_DIODE,
};

static void dmm_set(const struct ht_req *r)
{
	int err;

	if (r->cmd >= ARRAY_SIZE(DMM_MODE)) {
		return;
	}
	err = dmm_func_set(DMM_MODE[r->cmd]);
	if (err) {
		LOG_WRN("dmm mode %u rejected (%d)", r->cmd, err);
	}
}

static uint8_t dmm_prefix(int8_t exp10)
{
	switch (exp10) {
	case -9: return 0;
	case -6: return 1;
	case -3: return 2;
	case 3: return 3;
	case 6: return 4;
	default: return HT_DMM_PFX_NONE;
	}
}

static uint8_t dmm_unit(enum dmm_unit u)
{
	switch (u) {
	case DMM_UNIT_AMPERE: return 0;
	case DMM_UNIT_VOLT: return 1;
	case DMM_UNIT_OHM: return 2;
	case DMM_UNIT_FARAD: return 3;
	default: return HT_DMM_UNIT_NONE;
	}
}

static void dmm_read(void)
{
	struct ht_dmm m = { .prefix = HT_DMM_PFX_NONE, .unit = HT_DMM_UNIT_NONE,
			    .digit = { 0x0f, 0x0f, 0x0f, 0x0f } };
	struct dmm_reading rd;
	uint32_t seq;
	const enum dmm_func f = dmm_func_get();
	int rc;

	for (unsigned int i = 0; i < ARRAY_SIZE(DMM_MODE); i++) {
		if (DMM_MODE[i] == f) {
			m.mode = i;
		}
	}
	rc = dmm_reading_get(&rd, &seq);
	if (rc == 0 || rc == -EOVERFLOW) {
		m.acdc = (rd.flags & DMM_FLAG_DC) ? 1 : (rd.flags & DMM_FLAG_AC) ? 2 : 0;
		m.neg = rd.count < 0;
		m.dp = rd.frac_digits;
		m.prefix = dmm_prefix(rd.prefix_exp10);
		m.unit = dmm_unit(rd.unit);
		for (unsigned int i = 0; i < DMM_DIGITS; i++) {
			m.digit[i] = rd.digits[i] == DMM_DIGIT_BLANK ? 0x0f : rd.digits[i];
		}
		if (rc == -EOVERFLOW) {
			m.digit[3] = 'L';   /* overload shows as "L" in the last digit */
		}
	}
	send(ht_dmm_pack(&m, s_tx));
}

/* ── AWG ─────────────────────────────────────────────────────────────── */

static uint16_t s_arb_n;   /* bytes of the slot being uploaded */

/* Stock: samples are int16 big endian, packet byte 1 is the total length, data from byte 6. */
static void arb_upload(const struct ht_req *r)
{
	static int16_t s_arb[A2K_AWG_PTS];
	const unsigned int slot = ht_d8(r, 0);
	const size_t n = (r->nd > 1 && r->len > 6) ? MIN((size_t)r->len - 6, r->nd - 1) : 0;

	if (slot < 1 || slot > A2K_AWG_SLOTS) {
		s_arb_n = 0;
		return;
	}
	for (size_t i = 0; i + 1 < n && s_arb_n < ARB_BYTES; i += 2, s_arb_n += 2) {
		s_arb[s_arb_n / 2] = (int16_t)((r->d[1 + i] << 8) | r->d[2 + i]);
	}
	if (s_arb_n >= ARB_BYTES) {
		s_arb_n = 0;
		if (awg_arb_store(slot - 1, s_arb) == 0 && slot == 1) {
			awg_set_type(A2K_AWG_ARB1);
			s_awg.type = HT_AWG_ARB_FIRST;
		}
	}
}

static void awg_set(const struct ht_req *r)
{
	int err = 0;

	if (r->cmd == 7) {
		arb_upload(r);
		return;
	}
	if (!ht_awg_set(&s_awg, r)) {
		s_st.ignored++;
		LOG_WRN("awg set %02x = %02x ignored", r->cmd, ht_d8(r, 0));
		return;
	}
	switch (r->cmd) {
	case 0:
		err = awg_set_type(s_awg.type);
		break;
	case 1:
		err = awg_set_freq(s_awg.freq);
		break;
	case 2:
		err = awg_set_peak_mv(s_awg.amp_mv);
		break;
	case 3:
		err = awg_set_offset_mv(s_awg.off_neg ? -(int32_t)s_awg.off_mv : (int32_t)s_awg.off_mv);
		break;
	case 4:
		err = awg_set_square_duty(s_awg.square);
		break;
	case 5:
		err = awg_set_ramp_sym(s_awg.ramp);
		break;
	case 6:
		err = awg_set_trap(s_awg.rise, s_awg.flat, s_awg.fall);
		break;
	default:
		err = awg_enable(s_awg.out);
		break;
	}
	if (err) {
		LOG_WRN("awg %02x rejected (%d)", r->cmd, err);
	}
}

/* ── system ──────────────────────────────────────────────────────────── */

static void sys_set(const struct ht_req *r)
{
	switch (r->cmd) {
	case 0:
		if (ht_d8(r, 0) <= 2) {
			s_fn = ht_d8(r, 0);
		}
		break;
	case 5:
		s_remote = ht_d8(r, 0) == 1;
		s_nkeys = 0;
		break;
	case 1:
	case 0x0d:
		break;   /* stock: no case */
	default:
		if (r->cmd < 0x10) {
			/* FPGA reprogram 2-4, cal / serial / name table / factory setup: destructive */
			s_st.refused++;
			LOG_WRN("bank 3 write %02x refused", r->cmd);
		}
		break;
	}
}

static void sys_read(const struct ht_req *r)
{
	size_t len = 0;
	uint8_t id[8] = { 0 };   /* ident byte 6: no stock V07 design, reports 0 */

	switch (r->cmd) {
	case 0:
		len = ht_sys_pack_byte(0, s_fn, s_tx);
		break;
	case 1:
		len = ht_sys_pack_uid(unit_id_uid(), s_tx);
		break;
	case 6:
		memset(s_tx, 0, HT_PKT);
		s_tx[0] = HT_MARK;
		s_tx[1] = HT_PKT;
		s_tx[2] = HT_BANK_SYS;
		s_tx[3] = 2;
		memcpy(s_tx + 4, s_keys, s_nkeys);
		s_nkeys = 0;
		len = HT_PKT;
		break;
	case 7:
		len = ht_sys_pack_byte(3, awg_status()->ok, s_tx);
		break;
	case 9:
		len = ht_sys_pack_text(9, unit_id_hantek_serial(), SERIAL_LEN, s_tx);
		break;
	case 0x0a:
		len = ht_sys_pack_text(0x0a, FW_VERSION, VERSION_LEN, s_tx);
		break;
	case 0x0c:
		len = ht_sys_pack_byte(0x0c, id[6], s_tx);
		break;
	default:
		break;   /* 0x0b cal table (no API), 2-5, 8, >= 0x0d: stale re-send */
	}
	if (len > 0) {
		send(len);
	} else {
		resend();
	}
}

/* ── entry ───────────────────────────────────────────────────────────── */

static void on_packet(const uint8_t *pkt, size_t n)
{
	struct ht_req r;

	if (!ht_req_parse(pkt, n, &r)) {
		return;   /* bank > 3, flag > 1: stock ignores */
	}
	s_st.cmds++;
	switch (r.bank) {
	case HT_BANK_SCOPE:
		if (r.flag == HT_FLAG_SET) {
			scope_set(&r);
		} else {
			scope_read(&r);
		}
		break;
	case HT_BANK_DMM:
		if (r.flag == HT_FLAG_SET) {
			dmm_set(&r);
		} else {
			dmm_read();
		}
		break;
	case HT_BANK_AWG:
		if (r.flag == HT_FLAG_SET) {
			awg_set(&r);
		} else {
			uint8_t tmp[10];
			const size_t len = ht_awg_pack(&s_awg, r.cmd, tmp);

			if (len > 0) {
				memcpy(s_tx, tmp, len);
				send(len);
			} else {
				resend();
			}
		}
		break;
	default:
		if (r.flag == HT_FLAG_SET) {
			sys_set(&r);
		} else {
			sys_read(&r);
		}
		break;
	}
}

static int hantek_proto_init(void)
{
	ht_scope_defaults(&s_sc);
	ht_awg_defaults(&s_awg);
	usb_scope_set_handler(on_packet);
	return 0;
}

SYS_INIT(hantek_proto_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	const struct usb_scope_stats *t = usb_scope_stats();

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "cmds=%u ignored=%u refused=%u waves=%u rx=%u tx_pkts=%u tx_timeouts=%u rx_dropped=%u",
		    s_st.cmds, s_st.ignored, s_st.refused, s_st.waves, t->rx, t->tx_pkts, t->tx_timeouts,
		    t->rx_dropped);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_hantek, SHELL_CMD(stats, NULL, "Hantek PC protocol counters", cmd_stats),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(hantek, &sub_hantek, "Hantek PC protocol", NULL);
