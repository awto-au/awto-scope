/* Stock Hantek 2000-series PC protocol: packet parse and reply pack. Pure C, host-tested
 * (lib/tests/test_hantek.c). Wire format and selectors: docs/hantek/usb-protocol.md. */
#ifndef A2K_PROTO_HANTEK_H
#define A2K_PROTO_HANTEK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HT_BANK_SCOPE 0u
#define HT_BANK_DMM   1u
#define HT_BANK_AWG   2u
#define HT_BANK_SYS   3u
#define HT_FLAG_SET   0u
#define HT_FLAG_READ  1u
#define HT_MARK       0x55u
#define HT_PKT        64u   /* FS bulk packet: largest request and reply chunk */

/* Scope selectors (bank 0). Channel cmds are ch * 6 + HT_CH_*. */
#define HT_CH_ON      0u
#define HT_CH_COUPLE  1u
#define HT_CH_PROBE   2u
#define HT_CH_BW      3u
#define HT_CH_VDIV    4u
#define HT_CH_POS     5u
#define HT_SC_RUN     0x0cu
#define HT_SC_RESET   0x0du
#define HT_SC_TB      0x0eu
#define HT_SC_HPOS    0x0fu
#define HT_SC_SRC     0x10u
#define HT_SC_SLOPE   0x11u
#define HT_SC_SWEEP   0x12u
#define HT_SC_AUTO    0x13u
#define HT_SC_LEVEL   0x14u
#define HT_SC_ALL     0x15u
#define HT_SC_WAVE    0x16u
#define HT_SC_RAW     0x17u
#define HT_SC_LEVEL_H 0x18u
#define HT_TB_MAX     0x21u
#define HT_VDIV_MAX   9u

struct ht_req {
	uint8_t len;          /* byte 1: packet type, or total length for the AWG arb upload */
	uint8_t bank, flag, cmd;
	const uint8_t *d;     /* bytes from [5] */
	size_t nd;
};

/* False for a short packet, bank > 3 or flag > 1 (stock: ignored, no reply). */
bool ht_req_parse(const uint8_t *pkt, size_t n, struct ht_req *r);
/* Data byte i, 0 past the end (stock buffer is zero filled). */
uint8_t ht_d8(const struct ht_req *r, size_t i);
uint32_t ht_d16(const struct ht_req *r, size_t i);   /* LE */
uint32_t ht_d32(const struct ht_req *r, size_t i);   /* LE */

/* Scope parameters as the stock app sees them: position and level carry +100. */
struct ht_scope {
	uint8_t ch[2][6];     /* on, couple (0 AC 1 DC 2 GND), probe, bw, vdiv 0..9, pos + 100 */
	uint8_t run, init_flag, tb, src, slope, sweep, level;
	int16_t hpos;
};

void ht_scope_defaults(struct ht_scope *s);
/* Store a bank 0 set cmd. False = no such cmd or value out of range (nothing stored). */
bool ht_scope_set(struct ht_scope *s, const struct ht_req *r);
/* 5 byte single read for sel 0..0x14 except 0x0f (7 bytes) and 0x13 (none): length, 0 = no reply. */
size_t ht_scope_pack(const struct ht_scope *s, uint8_t sel, uint8_t *o);
size_t ht_scope_pack_all(const struct ht_scope *s, uint8_t *o);   /* 25 bytes */

/* AWG parameters (bank 2). */
struct ht_awg {
	uint8_t type;         /* 0 square 1 ramp 2 sine 3 trapezoid 4..7 arb1..4 */
	uint8_t out;
	uint8_t square, ramp, rise, flat, fall;   /* percent */
	uint16_t amp_mv;      /* zero to peak */
	uint16_t off_mv;
	bool off_neg;
	uint32_t freq;
};

#define HT_AWG_SINE 2u
#define HT_AWG_ARB_FIRST 4u

void ht_awg_defaults(struct ht_awg *a);
/* Store a bank 2 set cmd 0..6 and 8. False = other cmd or value out of range. */
bool ht_awg_set(struct ht_awg *a, const struct ht_req *r);
/* 10 byte readback for tag 0..6; 0 = no reply (stock resends the previous one). */
size_t ht_awg_pack(const struct ht_awg *a, uint8_t tag, uint8_t *o);

/* DMM status, 14 bytes. mode = set numbering (0 ACA .. 10 diode). */
struct ht_dmm {
	uint8_t mode, acdc, neg, dp, digit[4], prefix, unit;
};
#define HT_DMM_PFX_NONE 5u
#define HT_DMM_UNIT_NONE 4u
size_t ht_dmm_pack(const struct ht_dmm *m, uint8_t *o);

/* Bank 3 replies. */
size_t ht_sys_pack_byte(uint8_t sel, uint8_t v, uint8_t *o);   /* 5 bytes */
size_t ht_sys_pack_text(uint8_t sel, const char *s, size_t width, uint8_t *o);   /* NUL padded */
size_t ht_sys_pack_uid(const uint8_t uid[12], uint8_t *o);     /* 3 x u32 big endian, 16 bytes */

/* Waveform window (cmd 0x16): the record holds depth real samples per channel, so a read of want bytes
 * ends at min(want, max, nch * depth). Never repeated or invented samples. */
size_t ht_wave_end(uint32_t want, unsigned nch, size_t depth, size_t max);
/* Bytes pos..pos+n of a total-byte read: nch 1 serves src[0], 2 interleaves src[0], src[1]; windows
 * below depth samples per channel are the centre slice. False (out untouched) if a needed src is NULL
 * or the window does not fit the record. */
bool ht_wave_fill(uint8_t *out, size_t pos, size_t n, size_t total, unsigned nch,
		  const uint8_t *const src[2], size_t depth);

#endif /* A2K_PROTO_HANTEK_H */
