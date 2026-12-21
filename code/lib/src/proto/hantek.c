#include "a2k/proto/hantek.h"

#include <string.h>

bool ht_req_parse(const uint8_t *pkt, size_t n, struct ht_req *r)
{
	if (pkt == NULL || n < 5 || pkt[2] > HT_BANK_SYS || pkt[3] > HT_FLAG_READ) {
		return false;
	}
	r->len = pkt[1];
	r->bank = pkt[2];
	r->flag = pkt[3];
	r->cmd = pkt[4];
	r->d = pkt + 5;
	r->nd = n - 5;
	return true;
}

uint8_t ht_d8(const struct ht_req *r, size_t i)
{
	return i < r->nd ? r->d[i] : 0;
}

uint32_t ht_d16(const struct ht_req *r, size_t i)
{
	return ht_d8(r, i) | ((uint32_t)ht_d8(r, i + 1) << 8);
}

uint32_t ht_d32(const struct ht_req *r, size_t i)
{
	return ht_d16(r, i) | (ht_d16(r, i + 2) << 16);
}

/* ── scope ───────────────────────────────────────────────────────────── */

void ht_scope_defaults(struct ht_scope *s)
{
	memset(s, 0, sizeof(*s));
	for (unsigned int c = 0; c < 2; c++) {
		s->ch[c][HT_CH_ON] = (c == 0);
		s->ch[c][HT_CH_COUPLE] = 1;
		s->ch[c][HT_CH_VDIV] = 6;
		s->ch[c][HT_CH_POS] = 100;
	}
	s->run = 1;
	s->tb = 7;
	s->hpos = 150;
	s->level = 100;
}

static bool ch_set(struct ht_scope *s, unsigned int ch, unsigned int idx, uint8_t v)
{
	static const uint8_t max[6] = { 1, 2, 3, 1, 9, 200 };

	if (v > max[idx]) {
		return false;
	}
	s->ch[ch][idx] = v;
	return true;
}

bool ht_scope_set(struct ht_scope *s, const struct ht_req *r)
{
	const uint8_t v = ht_d8(r, 0);

	if (r->cmd < 12) {
		return ch_set(s, r->cmd / 6u, r->cmd % 6u, v);
	}
	switch (r->cmd) {
	case HT_SC_RUN:
		s->run = v != 0;
		return true;
	case HT_SC_TB:
		if (v > HT_TB_MAX) {
			return false;
		}
		s->tb = v;
		return true;
	case HT_SC_HPOS: {
		const int32_t mag = (int32_t)ht_d16(r, 0);

		s->hpos = (int16_t)(ht_d8(r, 2) == 1 ? -mag : mag);
		return true;
	}
	case HT_SC_SRC:
		s->src = v;
		return true;
	case HT_SC_SLOPE:
		if (v > 2) {
			return false;
		}
		s->slope = v;
		return true;
	case HT_SC_SWEEP:
		if (v > 2) {
			return false;
		}
		s->sweep = v;
		return true;
	case HT_SC_LEVEL:
	case HT_SC_LEVEL_H:
		if (v > 200) {
			return false;
		}
		s->level = v;
		return true;
	default:
		return false;   /* 0x0d reset, 0x13 autoset: actions, nothing to store */
	}
}

static size_t pack_head(uint8_t *o, uint8_t len, uint8_t sel)
{
	o[0] = HT_MARK;
	o[1] = len;
	o[2] = HT_BANK_SCOPE;
	o[3] = sel;
	return len;
}

size_t ht_scope_pack(const struct ht_scope *s, uint8_t sel, uint8_t *o)
{
	uint16_t mag;

	if (sel == HT_SC_HPOS) {
		pack_head(o, 6, sel);
		mag = (uint16_t)(s->hpos < 0 ? -s->hpos : s->hpos);
		o[4] = (uint8_t)mag;
		o[5] = (uint8_t)(mag >> 8);
		o[6] = s->hpos < 0;
		return 7;
	}
	if (sel == HT_SC_AUTO || sel > HT_SC_LEVEL) {
		return 0;
	}
	pack_head(o, 5, sel);
	switch (sel) {
	case HT_SC_RUN:
		o[4] = s->run;
		break;
	case HT_SC_RESET:
		o[4] = s->init_flag;
		break;
	case HT_SC_TB:
		o[4] = s->tb;
		break;
	case HT_SC_SRC:
		o[4] = s->src;
		break;
	case HT_SC_SLOPE:
		o[4] = s->slope;
		break;
	case HT_SC_SWEEP:
		o[4] = s->sweep;
		break;
	case HT_SC_LEVEL:
		o[4] = s->level;
		break;
	default:
		o[4] = s->ch[sel / 6u][sel % 6u];
		break;
	}
	return 5;
}

size_t ht_scope_pack_all(const struct ht_scope *s, uint8_t *o)
{
	pack_head(o, 0x19, HT_SC_ALL);
	memcpy(o + 4, s->ch[0], 6);
	memcpy(o + 10, s->ch[1], 6);
	o[16] = s->run;
	o[17] = s->init_flag;
	o[18] = s->tb;
	o[19] = (uint8_t)s->hpos;
	o[20] = (uint8_t)((uint16_t)s->hpos >> 8);
	o[21] = s->src;
	o[22] = s->slope;
	o[23] = s->sweep;
	o[24] = s->level;
	return 25;
}

/* ── AWG ─────────────────────────────────────────────────────────────── */

void ht_awg_defaults(struct ht_awg *a)
{
	memset(a, 0, sizeof(*a));
	a->type = HT_AWG_SINE;
	a->square = 50;
	a->ramp = 50;
	a->rise = 20;
	a->flat = 40;
	a->fall = 20;
	a->freq = 1000;
}

bool ht_awg_set(struct ht_awg *a, const struct ht_req *r)
{
	const uint8_t v = ht_d8(r, 0);

	switch (r->cmd) {
	case 0:
		if (v > 7) {
			return false;
		}
		a->type = v;
		return true;
	case 1:
		a->freq = ht_d32(r, 0);
		return true;
	case 2:
		a->amp_mv = (uint16_t)ht_d16(r, 0);
		return true;
	case 3:
		a->off_mv = (uint16_t)ht_d16(r, 0);
		a->off_neg = ht_d8(r, 2) == 1;
		return true;
	case 4:
	case 5:
		if (v > 100) {
			return false;
		}
		*(r->cmd == 4 ? &a->square : &a->ramp) = v;
		return true;
	case 6:
		if (v > 100 || ht_d8(r, 1) > 100 || ht_d8(r, 2) > 100) {
			return false;
		}
		a->rise = v;
		a->flat = ht_d8(r, 1);
		a->fall = ht_d8(r, 2);
		return true;
	case 8:
		if (v > 1) {
			return false;
		}
		a->out = v;
		return true;
	default:
		return false;
	}
}

size_t ht_awg_pack(const struct ht_awg *a, uint8_t tag, uint8_t *o)
{
	if (tag > 6) {
		return 0;
	}
	memset(o, 0, 10);
	o[0] = HT_MARK;
	o[1] = 7;
	o[2] = HT_BANK_AWG;
	o[3] = tag;
	o[9] = HT_MARK;
	switch (tag) {
	case 0:
		o[4] = a->type;
		break;
	case 1:
		for (unsigned int b = 0; b < 4; b++) {
			o[4 + b] = (uint8_t)(a->freq >> (8 * b));
		}
		break;
	case 2:
		o[4] = (uint8_t)a->amp_mv;
		o[5] = (uint8_t)(a->amp_mv >> 8);
		break;
	case 3:
		o[4] = (uint8_t)a->off_mv;
		o[5] = (uint8_t)(a->off_mv >> 8);
		o[6] = a->off_neg;
		break;
	case 4:
		o[4] = a->square;
		break;
	case 5:
		o[4] = a->ramp;
		break;
	default:
		o[4] = a->rise;
		o[5] = a->flat;
		o[6] = a->fall;
		break;
	}
	return 10;
}

/* ── DMM and system ──────────────────────────────────────────────────── */

size_t ht_dmm_pack(const struct ht_dmm *m, uint8_t *o)
{
	o[0] = HT_MARK;
	o[1] = 0x0b;
	o[2] = HT_BANK_DMM;
	o[3] = m->mode;
	o[4] = m->acdc;
	o[5] = m->neg;
	o[6] = m->dp;
	memcpy(o + 7, m->digit, 4);
	o[11] = m->prefix;
	o[12] = m->unit;
	o[13] = HT_MARK;
	return 14;
}

static size_t sys_head(uint8_t *o, size_t total, uint8_t sel)
{
	o[0] = HT_MARK;
	o[1] = (uint8_t)total;
	o[2] = HT_BANK_SYS;
	o[3] = sel;
	return total;
}

size_t ht_sys_pack_byte(uint8_t sel, uint8_t v, uint8_t *o)
{
	sys_head(o, 5, sel);
	o[4] = v;
	return 5;
}

size_t ht_sys_pack_text(uint8_t sel, const char *s, size_t width, uint8_t *o)
{
	size_t n = strnlen(s, width);

	sys_head(o, 4 + width, sel);
	memset(o + 4, 0, width);
	memcpy(o + 4, s, n);
	return 4 + width;
}

size_t ht_sys_pack_uid(const uint8_t uid[12], uint8_t *o)
{
	sys_head(o, 16, 1);
	for (unsigned int w = 0; w < 3; w++) {   /* 32-bit words are LE in the MCU UID, BE on the wire */
		for (unsigned int b = 0; b < 4; b++) {
			o[4 + w * 4 + b] = uid[w * 4 + (3 - b)];
		}
	}
	return 16;
}

/* ── waveform ────────────────────────────────────────────────────────── */

size_t ht_wave_end(uint32_t want, unsigned nch, size_t depth, size_t max)
{
	const size_t record = nch * depth;
	size_t end = want < max ? want : max;

	return end < record ? end : record;
}

bool ht_wave_fill(uint8_t *out, size_t pos, size_t n, size_t total, unsigned nch,
		  const uint8_t *const src[2], size_t depth)
{
	const size_t per = nch ? (total + nch - 1) / nch : 0;

	if (nch == 0 || nch > 2 || per > depth || pos + n > total) {
		return false;
	}
	for (unsigned int c = 0; c < nch; c++) {
		if (src[c] == NULL) {
			return false;
		}
	}
	for (size_t i = 0; i < n; i++) {
		const size_t b = pos + i;

		out[i] = src[nch > 1 ? b % nch : 0][depth / 2 - per / 2 + b / nch];
	}
	return true;
}
