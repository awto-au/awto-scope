/* Stock Hantek PC protocol, scope bank: set/read of the channel, timebase, trigger and waveform commands. */
#include "remote/hantek_priv.h"

#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include "a2k_board/fpga.h"
#include "a2k_board/usb_scope.h"
#include "scope_acq.h"
#include "scope_autoset.h"
#include "scope_cfg.h"

LOG_MODULE_DECLARE(hantek, LOG_LEVEL_INF);

#define WAVE_MAX    6144u     /* stock capture buffer; a longer window overruns it there */
#define HPOS_MID    150       /* stock trigger position, 25 per div from the left edge */
#define LEVEL_BIAS  28        /* stock level + 100 -> ADC code: 128 + level = value + 28 */

static struct ht_scope s_sc;   /* scratch for set parsing and init_flag; reads are rebuilt from live state */
static uint16_t s_cursor;
static bool s_rearm;
static bool s_eor;   /* a read cut short at the record ended on a full packet: the next request gets a zero length one */
static struct scope_frame s_frame;

void hantek_scope_init(void)
{
	ht_scope_defaults(&s_sc);
}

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

void hantek_scope_set(const struct ht_req *r)
{
	const bool action = r->cmd == HT_SC_RESET || r->cmd == HT_SC_AUTO;

	sync_live();   /* a partial set (slope, level) applies on top of the live value, not a stale one */
	if (!ht_scope_set(&s_sc, r) && !action) {
		hantek_st.ignored++;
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
			hantek_st.ignored++;   /* EXT: no such trigger source */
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
	memcpy(hantek_tx, NOT_READY, sizeof(NOT_READY));
	hantek_send(sizeof(NOT_READY));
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
		hantek_st.waves++;
	}
	if (!wave_src(src, &nch)) {
		not_ready();
		return;
	}
	n = MIN((size_t)(end - s_cursor), (size_t)HT_PKT);
	if (!ht_wave_fill(hantek_tx, s_cursor, n, end, nch, src, FPGA_CAPTURE_DEPTH)) {
		not_ready();
		return;
	}
	s_cursor += n;
	hantek_send(n);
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
		hantek_tx[0] = HT_MARK;
		hantek_send(1);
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

void hantek_scope_read(const struct ht_req *r)
{
	sync_live();
	if (r->cmd == HT_SC_ALL) {
		hantek_send(ht_scope_pack_all(&s_sc, hantek_tx));
	} else if (r->cmd == HT_SC_WAVE) {
		wave_read(r);
	} else if (r->cmd == HT_SC_RAW) {
		raw_read();
	} else {
		hantek_send(ht_scope_pack(&s_sc, r->cmd, hantek_tx));   /* 0x13 and >= 0x18: no reply */
	}
}
