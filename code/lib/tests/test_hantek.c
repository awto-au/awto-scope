/* Host test for lib/src/proto/hantek.c. Run: code/scripts/host_tests.py */
#include "a2k/proto/hantek.h"

#include <stdio.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static bool req(struct ht_req *r, const uint8_t *pkt, size_t n)
{
	return ht_req_parse(pkt, n, r);
}

static void test_parse(void)
{
	const uint8_t ok[10] = { 0, 0x0a, 0, 0, 0x0e, 0x0c };
	const uint8_t bad_bank[10] = { 0, 0x0a, 4, 0, 0 };
	const uint8_t bad_flag[10] = { 0, 0x0a, 0, 2, 0 };
	struct ht_req r;

	CHECK(req(&r, ok, 10) && r.bank == 0 && r.flag == 0 && r.cmd == 0x0e && ht_d8(&r, 0) == 0x0c,
	      "parse");
	CHECK(ht_d8(&r, 99) == 0, "past end");
	CHECK(!req(&r, bad_bank, 10), "bank 4");
	CHECK(!req(&r, bad_flag, 10), "flag 2");
	CHECK(!req(&r, ok, 4), "short");
}

static void test_scope(void)
{
	struct ht_scope s;
	struct ht_req r;
	uint8_t o[32];
	const uint8_t pos[10] = { 0, 0x0a, 0, 0, 0x0b, 0x31 };
	const uint8_t vd[10] = { 0, 0x0a, 0, 0, 0x04, 10 };
	const uint8_t hp[10] = { 0, 0x0a, 0, 0, 0x0f, 0x2c, 0x01, 1 };
	const uint8_t tb[10] = { 0, 0x0a, 0, 0, 0x0e, 0x22 };

	ht_scope_defaults(&s);
	req(&r, pos, 10);
	CHECK(ht_scope_set(&s, &r) && s.ch[1][HT_CH_POS] == 0x31, "ch2 pos");
	CHECK(ht_scope_pack(&s, 0x0b, o) == 5 && o[0] == 0x55 && o[1] == 5 && o[2] == 0 &&
	      o[3] == 0x0b && o[4] == 0x31, "read pos");
	req(&r, vd, 10);
	CHECK(!ht_scope_set(&s, &r) && s.ch[0][HT_CH_VDIV] == 6, "vdiv 10 rejected");
	req(&r, tb, 10);
	CHECK(!ht_scope_set(&s, &r), "tb 0x22 rejected");
	req(&r, hp, 10);
	CHECK(ht_scope_set(&s, &r) && s.hpos == -300, "hpos neg %d", s.hpos);
	CHECK(ht_scope_pack(&s, 0x0f, o) == 7 && o[1] == 6 && o[4] == 0x2c && o[5] == 1 && o[6] == 1,
	      "hpos read");
	CHECK(ht_scope_pack(&s, 0x13, o) == 0 && ht_scope_pack(&s, 0x18, o) == 0, "no reply");
	CHECK(ht_scope_pack_all(&s, o) == 25 && o[1] == 0x19 && o[3] == 0x15 && o[19] == 0xd4 &&
	      o[20] == 0xfe, "readall hpos two's complement %02x%02x", o[19], o[20]);
	CHECK(o[4] == 1 && o[5] == 1 && o[8] == 6 && o[9] == 100 && o[16] == 1 && o[24] == 100,
	      "readall defaults");
}

static void test_awg(void)
{
	struct ht_awg a;
	struct ht_req r;
	uint8_t o[16];
	const uint8_t fr[10] = { 0, 0x0a, 2, 0, 1, 0xe8, 0x03 };
	const uint8_t of[10] = { 0, 0x0a, 2, 0, 3, 0xd0, 0x07, 1 };
	const uint8_t tr[10] = { 0, 0x0a, 2, 0, 6, 0x14, 0x28, 0x14 };
	const uint8_t du[10] = { 0, 0x0a, 2, 0, 4, 101 };

	ht_awg_defaults(&a);
	req(&r, fr, 10);
	CHECK(ht_awg_set(&a, &r) && a.freq == 1000, "freq");
	CHECK(ht_awg_pack(&a, 1, o) == 10 && o[3] == 1 && o[4] == 0xe8 && o[5] == 3 && o[9] == 0x55,
	      "freq read");
	req(&r, of, 10);
	CHECK(ht_awg_set(&a, &r) && a.off_mv == 2000 && a.off_neg, "offset");
	CHECK(ht_awg_pack(&a, 3, o) == 10 && o[4] == 0xd0 && o[5] == 7 && o[6] == 1, "offset read");
	req(&r, tr, 10);
	CHECK(ht_awg_set(&a, &r) && ht_awg_pack(&a, 6, o) == 10 && o[4] == 20 && o[5] == 40 &&
	      o[6] == 20, "trapezoid round trip");
	req(&r, du, 10);
	CHECK(!ht_awg_set(&a, &r), "duty 101");
	CHECK(ht_awg_pack(&a, 7, o) == 0, "tag 7 no reply");
}

static void test_dmm_sys(void)
{
	struct ht_dmm m = { .mode = 5, .acdc = 1, .neg = 1, .dp = 3, .digit = { 1, 2, 3, 4 },
			    .prefix = 2, .unit = 1 };
	uint8_t o[64];
	const uint8_t uid[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };

	CHECK(ht_dmm_pack(&m, o) == 14 && o[0] == 0x55 && o[1] == 0x0b && o[2] == 1 && o[3] == 5 &&
	      o[7] == 1 && o[10] == 4 && o[11] == 2 && o[12] == 1 && o[13] == 0x55, "dmm");
	CHECK(ht_sys_pack_byte(0x0c, 7, o) == 5 && o[2] == 3 && o[3] == 0x0c && o[4] == 7, "byte");
	CHECK(ht_sys_pack_text(9, "CN12-70", 32, o) == 36 && o[4] == 'C' && o[11] == 0 && o[35] == 0,
	      "text");
	CHECK(ht_sys_pack_uid(uid, o) == 16 && o[3] == 1 && o[4] == 4 && o[7] == 1 && o[15] == 9,
	      "uid");
}

static void test_wave(void)
{
	uint8_t a[256], b[256], out[512];
	const uint8_t *src[2] = { a, b };
	const uint8_t *one[2] = { a, NULL };

	for (int i = 0; i < 256; i++) {
		a[i] = (uint8_t)i;
		b[i] = (uint8_t)(255 - i);
	}
	CHECK(ht_wave_fill(out, 0, 512, 512, 2, src, 256), "full record fits");
	CHECK(out[0] == 0 && out[1] == 255 && out[2] == 1 && out[3] == 254 && out[511] == 0,
	      "interleave 256+256 exact");
	CHECK(ht_wave_fill(out, 0, 64, 64, 1, one, 256), "centre slice fits");
	CHECK(out[0] == 96 && out[63] == 159, "centre slice %d", out[0]);
	CHECK(ht_wave_end(1200, 1, 256, 6144) == 256, "window clamps to the record, one channel");
	CHECK(ht_wave_end(2400, 2, 256, 6144) == 512, "window clamps to the record, two channels");
	CHECK(ht_wave_end(100, 2, 256, 6144) == 100 && ht_wave_end(9000, 2, 8000, 6144) == 6144, "short window, cap");
	CHECK(!ht_wave_fill(out, 0, 4, 8, 2, one, 256), "missing channel is refused, not 0 V");
	CHECK(!ht_wave_fill(out, 0, 64, 1200, 1, one, 256), "window beyond the record is refused, not repeated");
}

int main(void)
{
	test_parse();
	test_scope();
	test_awg();
	test_dmm_sys();
	test_wave();
	if (s_fail == 0) {
		printf("hantek: ok\n");
	}
	return s_fail != 0;
}
