#include "remote/hantek_proto.h"

#include "a2k/dsp/awg_wave.h"
#include <errno.h>
#include <stdlib.h>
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

#ifndef AW2_FW_VER
#define AW2_FW_VER "unknown"
#endif
#define FW_VERSION  "aw2-" AW2_FW_VER   /* VERSION_LEN bytes on the wire: a longer build id is cut */
#define SERIAL_LEN  35        /* stock sends 0x27 = 4 + 32 + 3 */
#define VERSION_LEN 20
#define WAVE_MAX    6144u     /* stock capture buffer; a longer window overruns it there */
#define KEY_Q       8
#define ARB_BYTES   (2u * A2K_AWG_PTS)   /* stock: slot complete at 0x400 bytes */
#define HPOS_MID    150       /* stock trigger position, 25 per div from the left edge */
#define LEVEL_BIAS  28        /* stock level + 100 -> ADC code: 128 + level = value + 28 */

static struct ht_scope s_sc;   /* scratch for set parsing and init_flag; reads are rebuilt from live state */
static uint8_t s_fn;
static uint8_t s_remote;
static uint8_t s_keys[KEY_Q];
static uint8_t s_nkeys;
static uint8_t s_tx[HT_PKT];   /* last reply: an unhandled read re-sends it, as stock does */
static size_t s_tx_len;
static uint16_t s_cursor;
static bool s_rearm;
static bool s_eor;   /* a read cut short at the record ended on a full packet: the next request gets a zero length one */
static struct scope_frame s_frame;
static struct {
	uint16_t cmds, ignored, refused, waves, unanswered;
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

/* Everything a read reports comes from the live scope state (front panel and SCPI changes show; a value
 * the scope clamped or refused is not echoed). Only init_flag is ours. */
static void sync_live(void)
{
	struct scope_cfg c;
	uint8_t lvl, edge;

	scope_cfg_get(&c);
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		const struct scope_ch_cfg *h = &c.ch[ch];

		s_sc.ch[ch][HT_CH_ON] = h->on;
		s_sc.ch[ch][HT_CH_COUPLE] = h->coupling;
		s_sc.ch[ch][HT_CH_PROBE] = h->probe;
		s_sc.ch[ch][HT_CH_BW] = h->bw_limit;
		s_sc.ch[ch][HT_CH_VDIV] = h->vdiv;
		s_sc.ch[ch][HT_CH_POS] = (uint8_t)CLAMP(h->vpos + 100, 0, 200);
	}
	s_sc.run = scope_acq_running();
	s_sc.tb = scope_acq_get_timebase();
	s_sc.hpos = (int16_t)(HPOS_MID - c.hpos / 2);
	s_sc.src = c.trig_src;
	s_sc.sweep = c.sweep;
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
	s_eor = false;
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

	sync_live();   /* a partial set (slope, level) applies on top of the live value, not a stale one */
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
		} else {
			s_st.ignored++;   /* EXT: no such trigger source */
			LOG_WRN("trigger source %u not supported", s_sc.src);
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

/* Enabled channels' sample sources; false if an enabled channel has no capture in the frame. */
static bool wave_src(const uint8_t *src[2], unsigned int *nch)
{
	const bool en[2] = { s_sc.ch[0][HT_CH_ON], s_sc.ch[1][HT_CH_ON] };
	const uint8_t *const data[2] = { scope_frame_has(&s_frame, 0) ? s_frame.s : NULL, scope_frame_has(&s_frame, 1) ? s_frame.s2 : NULL };
	bool ok = true;

	*nch = 0;
	src[0] = src[1] = NULL;
	for (unsigned int ch = 0; ch < 2; ch++) {
		if (en[ch]) {
			src[(*nch)++] = data[ch];
			ok = ok && data[ch] != NULL;
		}
	}
	return ok && *nch > 0;
}

static void not_ready(void)
{
	memcpy(s_tx, NOT_READY, sizeof(NOT_READY));
	send(sizeof(NOT_READY));
	wave_done();
}

/* A window longer than the capture record ends at the record (a short read, as for a short stock buffer):
 * the last packet is short, or the request after a full last packet is answered with a zero length one.
 * No sample is repeated or invented. */
static void wave_read(const struct ht_req *r)
{
	const uint32_t want = ht_d16(r, 0) + ht_d16(r, 2);
	const unsigned int nen = s_sc.ch[0][HT_CH_ON] + s_sc.ch[1][HT_CH_ON];
	const uint16_t end = (uint16_t)ht_wave_end(want, nen, FPGA_CAPTURE_DEPTH, WAVE_MAX);
	const uint8_t *src[2];
	unsigned int nch;
	size_t n;

	if (s_eor) {
		s_eor = false;
		usb_scope_tx_zlp();   /* short read, as for a short stock buffer: the host stops here */
		return;
	}
	if (s_cursor >= end) {
		s_cursor = 0;   /* stock underflows here; start over */
	}
	if (s_cursor == 0) {
		/* Captures run on demand while running: wait for one under the current settings, then freeze. */
		const bool was_running = scope_acq_running();
		const uint32_t before = scope_acq_started();
		bool ok = end != 0 && scope_acq_fresh(&s_frame);

		ok = ok && (!was_running || s_frame.start > before);   /* fresh falls back to the newest on timeout */
		if (was_running) {
			s_rearm = true;
			scope_acq_stop();
		}
		if (!ok || !wave_src(src, &nch)) {
			not_ready();
			return;
		}
		s_st.waves++;
	}
	if (!wave_src(src, &nch)) {
		not_ready();
		return;
	}
	n = MIN((size_t)(end - s_cursor), (size_t)HT_PKT);
	if (!ht_wave_fill(s_tx, s_cursor, n, end, nch, src, FPGA_CAPTURE_DEPTH)) {
		not_ready();
		return;
	}
	s_cursor += n;
	send(n);
	if (s_cursor >= end) {
		wave_done();
		s_eor = want > end && end % HT_PKT == 0;
	}
}

/* 0x17: both rings back to back, 64 B packets without a request each. Ends with a zero
 * length packet when the total is a multiple of 64, so a read-until-short host terminates.
 * An enabled channel without a capture gives the one byte reply, as for no channel on. */
static void raw_read(void)
{
	const bool en[2] = { s_sc.ch[0][HT_CH_ON], s_sc.ch[1][HT_CH_ON] };
	uint32_t seen = 0;
	size_t total = 0;

	if ((!en[0] && !en[1]) || !scope_acq_latest(&s_frame, &seen) || (en[0] && !scope_frame_has(&s_frame, 0)) || (en[1] && !scope_frame_has(&s_frame, 1))) {
		s_tx[0] = HT_MARK;
		send(1);
		return;
	}
	for (unsigned int ch = 0; ch < 2; ch++) {
		const uint8_t *s = ch == 0 ? s_frame.s : s_frame.s2;

		for (size_t off = 0; en[ch] && off < FPGA_CAPTURE_DEPTH; off += HT_PKT) {
			const size_t n = MIN((size_t)HT_PKT, (size_t)FPGA_CAPTURE_DEPTH - off);

			if (usb_scope_tx(s + off, n)) {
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
	rc = dmm_reading_fresh(&rd, &seq);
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
		}
	}
}

/* Readback is the live AWG state: a value the AWG refused or clamped is not echoed. */
static void awg_live(struct ht_awg *a)
{
	const struct awg_cfg *c = awg_cfg();

	*a = (struct ht_awg){
		.type = c->type, .out = c->on, .square = c->sq_duty, .ramp = c->ramp_sym,
		.rise = c->trap_rise, .flat = c->trap_high, .fall = c->trap_fall,
		.amp_mv = (uint16_t)c->peak_mv, .off_mv = (uint16_t)abs(c->off_mv), .off_neg = c->off_mv < 0,
		.freq = c->freq_hz,
	};
}

static void awg_set(const struct ht_req *r)
{
	struct ht_awg want;
	int err = 0;

	if (r->cmd == 7) {
		arb_upload(r);
		return;
	}
	awg_live(&want);
	if (!ht_awg_set(&want, r)) {
		s_st.ignored++;
		LOG_WRN("awg set %02x = %02x ignored", r->cmd, ht_d8(r, 0));
		return;
	}
	switch (r->cmd) {
	case 0:
		err = awg_set_type(want.type);
		break;
	case 1:
		err = awg_set_freq(want.freq);
		break;
	case 2:
		err = awg_set_peak_mv(want.amp_mv);
		break;
	case 3:
		err = awg_set_offset_mv(want.off_neg ? -(int32_t)want.off_mv : (int32_t)want.off_mv);
		break;
	case 4:
		err = awg_set_square_duty(want.square);
		break;
	case 5:
		err = awg_set_ramp_sym(want.ramp);
		break;
	case 6:
		err = awg_set_trap(want.rise, want.flat, want.fall);
		break;
	default:
		err = awg_enable(want.out);
		break;
	}
	if (err) {
		s_st.refused++;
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
	char id[FPGA_IDENT_LEN + 1];
	uint8_t ver;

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
		if (unit_id_awg_present() < 0) {   /* not determined: no answer, not a guess */
			s_st.unanswered++;
			return;
		}
		len = ht_sys_pack_byte(3, unit_id_awg_present() > 0, s_tx);
		break;
	case 9:
		len = ht_sys_pack_text(9, unit_id_hantek_serial(), SERIAL_LEN, s_tx);
		break;
	case 0x0a:
		len = ht_sys_pack_text(0x0a, FW_VERSION, VERSION_LEN, s_tx);
		break;
	case 0x0c:   /* gateware image version read back over SPI; nothing answering = no reply */
		if (fpga_ident(id, &ver)) {
			s_st.unanswered++;
			return;
		}
		len = ht_sys_pack_byte(0x0c, ver, s_tx);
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
			struct ht_awg live;
			size_t len;

			awg_live(&live);
			len = ht_awg_pack(&live, r.cmd, tmp);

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
	usb_scope_set_handler(on_packet);
	return 0;
}

SYS_INIT(hantek_proto_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	const struct usb_scope_stats *t = usb_scope_stats();

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "cmds=%u ignored=%u refused=%u unanswered=%u waves=%u rx=%u tx_pkts=%u tx_timeouts=%u rx_dropped=%u",
		    s_st.cmds, s_st.ignored, s_st.refused, s_st.unanswered, s_st.waves, t->rx, t->tx_pkts, t->tx_timeouts,
		    t->rx_dropped);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_hantek, SHELL_CMD(stats, NULL, "Hantek PC protocol counters", cmd_stats),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(hantek, &sub_hantek, "Hantek PC protocol", NULL);
