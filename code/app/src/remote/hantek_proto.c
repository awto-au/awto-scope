#include "remote/hantek_proto.h"
#include "remote/hantek_priv.h"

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
#include "fw_version.h"
#include "scope_acq.h"
#include "scope_autoset.h"
#include "scope_cfg.h"

LOG_MODULE_REGISTER(hantek, LOG_LEVEL_INF);

#define FW_VERSION  fw_ver_idn   /* VERSION_LEN bytes on the wire: a longer build id is cut */
#define SERIAL_LEN  35        /* stock sends 0x27 = 4 + 32 + 3 */
#define VERSION_LEN 20
#define KEY_Q       8
#define ARB_BYTES   (2u * A2K_AWG_PTS)   /* stock: slot complete at 0x400 bytes */

static uint8_t s_fn;
static uint8_t s_remote;
static uint8_t s_keys[KEY_Q];
static uint8_t s_nkeys;
uint8_t hantek_tx[HT_PKT];   /* last reply: an unhandled read re-sends it, as stock does */
static size_t s_tx_len;
struct hantek_stats hantek_st;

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

void hantek_send(size_t len)
{
	int err;

	if (len == 0) {
		return;
	}
	s_tx_len = len;
	err = usb_scope_tx(hantek_tx, len);
	if (err) {
		LOG_WRN("reply %u B dropped (%d)", (unsigned int)len, err);
	}
}

static void resend(void)
{
	hantek_send(s_tx_len);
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
	hantek_send(ht_dmm_pack(&m, hantek_tx));
}

/* ── AWG ─────────────────────────────────────────────────────────────── */

static uint16_t s_arb_n;   /* bytes of the slot being uploaded */

static int16_t arb_get(void *ctx, unsigned i)
{
	const uint8_t *d = ctx;

	return (int16_t)((d[2 * i] << 8) | d[2 * i + 1]);
}

/* Stock: samples are int16 big endian, packet byte 1 is the total length, data from byte 6. Scaled and streamed
 * into the FPGA table; the last packet commits it and selects the slot (#403). */
static void arb_upload(const struct ht_req *r)
{
	const unsigned int slot = ht_d8(r, 0);
	const size_t n = (r->nd > 1 && r->len > 6) ? MIN((size_t)r->len - 6, r->nd - 1) : 0;

	if (slot < 1 || slot > A2K_AWG_SLOTS) {
		s_arb_n = 0;
		return;
	}
	const size_t pairs = MIN(n / 2, (ARB_BYTES - s_arb_n) / 2);

	if (pairs) {
		const int rc = awg_arb_load(slot - 1, s_arb_n / 2, pairs, arb_get, (void *)&r->d[1]);

		if (rc) {   /* table half written: drop the upload, the PC must send it again */
			s_arb_n = 0;
			hantek_st.refused++;
			LOG_WRN("arb %u upload failed (%d)", slot, rc);
			return;
		}
		s_arb_n += 2 * pairs;
	}
	if (s_arb_n >= ARB_BYTES) {
		s_arb_n = 0;
		if (awg_arb_commit(slot - 1)) {
			hantek_st.refused++;
			LOG_WRN("arb %u upload refused: amplitude changed mid-upload", slot);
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
		hantek_st.ignored++;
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
		hantek_st.refused++;
		LOG_WRN("awg %02x rejected (%d)%s", r->cmd, err, err == -ENODATA ? ": upload from PC" : "");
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
			hantek_st.refused++;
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
		len = ht_sys_pack_byte(0, s_fn, hantek_tx);
		break;
	case 1:
		len = ht_sys_pack_uid(unit_id_uid(), hantek_tx);
		break;
	case 6:
		memset(hantek_tx, 0, HT_PKT);
		hantek_tx[0] = HT_MARK;
		hantek_tx[1] = HT_PKT;
		hantek_tx[2] = HT_BANK_SYS;
		hantek_tx[3] = 2;
		memcpy(hantek_tx + 4, s_keys, s_nkeys);
		s_nkeys = 0;
		len = HT_PKT;
		break;
	case 7:
		if (unit_id_awg_present() < 0) {   /* not determined: no answer, not a guess */
			hantek_st.unanswered++;
			return;
		}
		len = ht_sys_pack_byte(3, unit_id_awg_present() > 0, hantek_tx);
		break;
	case 9:
		len = ht_sys_pack_text(9, unit_id_hantek_serial(), SERIAL_LEN, hantek_tx);
		break;
	case 0x0a:
		len = ht_sys_pack_text(0x0a, FW_VERSION, VERSION_LEN, hantek_tx);
		break;
	case 0x0c:   /* gateware image version read back over SPI; nothing answering = no reply */
		if (fpga_ident(id, &ver)) {
			hantek_st.unanswered++;
			return;
		}
		len = ht_sys_pack_byte(0x0c, ver, hantek_tx);
		break;
	default:
		break;   /* 0x0b cal table (no API), 2-5, 8, >= 0x0d: stale re-send */
	}
	if (len > 0) {
		hantek_send(len);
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
	hantek_st.cmds++;
	switch (r.bank) {
	case HT_BANK_SCOPE:
		if (r.flag == HT_FLAG_SET) {
			hantek_scope_set(&r);
		} else {
			hantek_scope_read(&r);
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
				memcpy(hantek_tx, tmp, len);
				hantek_send(len);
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
	hantek_scope_init();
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
		    hantek_st.cmds, hantek_st.ignored, hantek_st.refused, hantek_st.unanswered, hantek_st.waves, t->rx, t->tx_pkts, t->tx_timeouts,
		    t->rx_dropped);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_hantek, SHELL_CMD(stats, NULL, "Hantek PC protocol counters", cmd_stats),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(hantek, &sub_hantek, "Hantek PC protocol", NULL);
