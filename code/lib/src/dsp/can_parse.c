#include "a2k/dsp/can_parse.h"

#include <string.h>

#define CRC15_POLY 0x4599u

static unsigned int bit_at(const uint8_t *rec, unsigned int i, unsigned int nb)
{
	unsigned int w = (unsigned int)rec[6 + 2 * (i / 16)] | (unsigned int)rec[7 + 2 * (i / 16)] << 8;

	if (i / 16 == (nb - 1) / 16 && nb % 16) {
		w >>= 16 - nb % 16;   /* last partial word: bits sit in the top */
	}
	return w >> (i % 16) & 1;
}

struct pc {
	const uint8_t *rec;
	unsigned int pos, nb;
};

/* Next n bits MSB first; false when the record ends first. */
static bool take(struct pc *c, unsigned int n, unsigned int *v)
{
	*v = 0;
	while (n--) {
		if (c->pos >= c->nb) {
			return false;
		}
		*v = *v << 1 | bit_at(c->rec, c->pos++, c->nb);
	}
	return true;
}

static unsigned int crc15(const uint8_t *rec, unsigned int nb, unsigned int n)
{
	unsigned int crc = 0;

	for (unsigned int i = 0; i < n; i++) {   /* over SOF..CRC the result is zero when it matches */
		const unsigned int fb = (crc >> 14 & 1) ^ bit_at(rec, i, nb);

		crc = (crc << 1 & 0x7FFF) ^ (fb ? CRC15_POLY : 0);
	}
	return crc;
}

bool a2k_can_parse(const uint8_t rec[A2K_CAN_REC_BYTES], struct a2k_can_frame *f)
{
	const unsigned int w0 = (unsigned int)rec[0] | (unsigned int)rec[1] << 8;
	struct pc c = { rec, 0, w0 & 0xFF };
	unsigned int v = 0, idh = 0, b1 = 0, ide = 0, idl = 0, rtr = 0, dlc = 0;

	memset(f, 0, sizeof(*f));
	if (!(w0 & 0x8000) || c.nb == 0 || c.nb > 128) {
		return false;
	}
	f->ts_us = (uint32_t)rec[2] | (uint32_t)rec[3] << 8 | (uint32_t)rec[4] << 16;
	f->rate = (uint8_t)(w0 >> 11 & 3);
	f->flags = (w0 & 0x100 ? A2K_CAN_STUFF : 0) | (w0 & 0x200 ? A2K_CAN_OVERLONG : 0);
	if (!take(&c, 1, &v) || v) {
		f->flags |= v ? A2K_CAN_FORM : A2K_CAN_SHORT;
		return true;
	}
	bool ok = take(&c, 11, &idh) && take(&c, 1, &b1) && take(&c, 1, &ide);

	if (ok && ide) {
		ok = take(&c, 18, &idl) && take(&c, 1, &rtr) && take(&c, 1, &v);   /* v = r1: recessive = FD */
		f->id = ok ? idh << 18 | idl : 0;
	} else {
		rtr = b1;
		ok = ok && take(&c, 1, &v);   /* r0 position of a standard frame = FDF */
		f->id = ok ? idh : 0;
	}
	if (ok && v) {
		f->flags |= A2K_CAN_FD;
		return true;
	}
	if (ok && ide) {
		ok = take(&c, 1, &v);   /* r0 */
		f->ext = true;
	}
	f->rtr = rtr;
	ok = ok && take(&c, 4, &dlc);
	f->dlc = (uint8_t)dlc;
	for (unsigned int i = 0, n = rtr ? 0 : (dlc < 8u ? dlc : 8u); ok && i < n; i++) {
		ok = take(&c, 8, &v);
		f->data[i] = (uint8_t)v;
	}
	if (!ok || c.pos + 15 > c.nb) {
		f->flags |= A2K_CAN_SHORT;
		return true;
	}
	f->flags |= crc15(rec, c.nb, c.pos + 15) ? A2K_CAN_CRC : 0;
	c.pos += 15;
	ok = take(&c, 1, &v);   /* CRC delimiter */
	f->flags |= ok && v != 1 ? A2K_CAN_FORM : 0;
	ok = ok && take(&c, 1, &v);   /* ACK slot */
	f->flags |= ok && v ? A2K_CAN_ACK : 0;
	ok = ok && take(&c, 1, &v);   /* ACK delimiter */
	f->flags |= ok && v != 1 ? A2K_CAN_FORM : 0;
	f->flags |= ok ? 0 : A2K_CAN_SHORT;
	while (ok && c.pos < c.nb) {
		take(&c, 1, &v);   /* stored EOF bits must be recessive */
		f->flags |= v ? 0 : A2K_CAN_FORM;
	}
	f->ok = !(f->flags & (A2K_CAN_CRC | A2K_CAN_FORM | A2K_CAN_STUFF | A2K_CAN_SHORT));
	return true;
}
