/* Host test for lib/src/dsp/fs9721.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/fs9721.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* digit segment byte -> nibbles at nib[1+2i] (high 3 bits) and nib[2+2i] */
static const uint8_t SEG[10] = { 0x7D, 0x05, 0x5B, 0x1F, 0x27, 0x3E, 0x7E, 0x15, 0x7F, 0x3F };

static void put(uint8_t nib[DMM_FRAME_LEN], int i, uint8_t seg)
{
	nib[1 + 2 * i] = (nib[1 + 2 * i] & 0x8) | (seg >> 4);
	nib[2 + 2 * i] = seg & 0xF;
}

static void frame(uint8_t nib[DMM_FRAME_LEN], const char *digits, int dp, int neg)
{
	memset(nib, 0, DMM_FRAME_LEN);
	nib[0] = 0x1;   /* RS232 */
	for (int i = 0; i < 4; i++) {
		put(nib, i, digits[i] == ' ' ? 0 : SEG[digits[i] - '0']);
	}
	if (dp) {
		nib[1 + 2 * (4 - dp)] |= 0x8;   /* dp=3 -> nib 3, 2 -> 5, 1 -> 7 */
	}
	if (neg) {
		nib[1] |= 0x8;
	}
}

static void expect(const uint8_t nib[DMM_FRAME_LEN], int rc_want, const char *text)
{
	struct dmm_reading r;
	char b[32];
	int rc = dmm_decode(nib, &r);

	dmm_reading_format(&r, b, sizeof(b));
	CHECK(rc == rc_want, "rc %d want %d (%s)", rc, rc_want, b);
	CHECK(!strcmp(b, text), "'%s' want '%s'", b, text);
}

int main(void)
{
	uint8_t n[DMM_FRAME_LEN];
	struct dmm_reading r;

	/* bench frame 2026-12-14, DC V auto, 0 V input */
	static const uint8_t bench[DMM_FRAME_LEN] = { 7, 7, 0xd, 0xf, 0xd, 7, 0xd, 7, 0xd, 0, 0, 0, 4, 8 };
	expect(bench, 0, "0.000 V");
	dmm_decode(bench, &r);
	CHECK(r.flags == (DMM_FLAG_DC | DMM_FLAG_AUTO), "flags %x", r.flags);

	frame(n, "1130", 3, 0);
	n[0] |= 0x4 | 0x2;
	n[12] = 0x4;
	expect(n, 0, "1.130 V");

	frame(n, "1234", 1, 1);
	n[0] |= 0x8;
	n[10] = 0x8;   /* m */
	n[12] = 0x4;
	expect(n, 0, "-123.4 mV");
	dmm_decode(n, &r);
	CHECK(r.count == -1234 && r.exp10 == -4, "count %d exp %d", r.count, r.exp10);

	frame(n, " 470", 2, 0);
	n[9] = 0x2;    /* k */
	n[11] = 0x4;   /* Ohm */
	expect(n, 0, "4.70 kOhm");

	/* "0L" overload, sigrok pattern 00 7d 68 00, MOhm */
	frame(n, "    ", 0, 0);
	put(n, 1, 0x7D);
	put(n, 2, 0x68);
	n[10] = 0x2;
	n[11] = 0x4;
	expect(n, -EOVERFLOW, "OL MOhm");

	frame(n, "0500", 0, 0);
	n[10] = 0x4;   /* % */
	expect(n, 0, "500 %");

	frame(n, "1000", 1, 0);
	n[9] = 0x8;    /* u */
	n[11] = 0x8;   /* F */
	expect(n, 0, "100.0 uF");

	/* invalid: no RS232 bit, AC+DC, two prefixes, two units, bad segment */
	memcpy(n, bench, sizeof(n));
	n[0] &= ~0x1;
	expect(n, -EBADMSG, "----");
	memcpy(n, bench, sizeof(n));
	n[0] |= 0x8;
	expect(n, -EBADMSG, "----");
	memcpy(n, bench, sizeof(n));
	n[9] = 0x2;
	n[10] = 0x2;
	expect(n, -EBADMSG, "----");
	memcpy(n, bench, sizeof(n));
	n[11] = 0x4;
	expect(n, -EBADMSG, "----");
	memcpy(n, bench, sizeof(n));
	put(n, 2, 0x11);
	expect(n, -EBADMSG, "----");

	printf("%s: %d failure(s)\n", __FILE__, s_fail);
	return s_fail != 0;
}
