/* `td` shell: Test & Diag gateware (fpga/hantek/rtl/testdiag, docs/hantek/testdiag.md).
 * Load the image first: `fpga load` (build with -DAW2_FPGA_IMAGE_PATH=<td .bit>). Acquisition must be :STOPped.
 */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA) && defined(CONFIG_SHELL)

#include <errno.h>
#include <string.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/fpga.h"
#include "a2k/util/hexarg.h"

#define TD_RD       0x1F00u   /* read window */
#define TD_CTRL     0x1C80u
#define TD_CAPCFG   0x1C81u
#define TD_MGATE    0x1C84u
#define TD_MTHR     0x1C88u
#define TD_MSEL     0x1C8Au
#define TD_SPI_CTRL 0x1A00u
#define TD_SPI_CLR  0x1A01u
#define TD_SPI_TXLN 0x1A02u
#define TD_STREAM   0x1B00u
#define TD_CAP_MEM  0x4000u
#define TD_AWG_MEM  0x6000u
#define TD_AWG_CTRL 0x1E20u
#define TD_AWG_STRT 0x1E24u
#define RD_STATUS   0x00u
#define RD_WP       0x01u
#define RD_IDENT    0x05u
#define RD_SPI      0x09u
#define RD_MGATE    0x10u
#define CAP_WORDS   512u
#define SYNC_BYTE   0xA5u
#define SEED        0x5Au
#define ST_CAP_FULL BIT(1)
#define ST_AWG_END  BIT(3)
#define ST_MET_DONE BIT(5)

static uint8_t s_buf[1024];

static int wr8(uint16_t addr, uint8_t v)
{
	return fpga_write(addr, &v, 1);
}

static int rd(uint16_t off, uint8_t *b, size_t n)
{
	return fpga_read(TD_RD + off, b, n);
}

static uint8_t pat_val(unsigned int pat, uint8_t s)
{
	return pat == 2 ? ((s & 1) ? 0xAA : 0x55) : s;
}

static uint8_t pat_next(unsigned int pat, uint8_t s)
{
	return pat == 0 ? (uint8_t)((s << 1) | (((s >> 7) ^ (s >> 5) ^ (s >> 4) ^ (s >> 3)) & 1)) : s + 1;
}

/* frame of n bytes: n-2 pattern bytes, [seq][sync] */
static void make_frame(uint8_t *b, unsigned int pat, size_t n, uint8_t seq)
{
	uint8_t s = SEED;

	for (size_t i = 0; i + 2 < n; i++) {
		b[i] = pat_val(pat, s);
		s = pat_next(pat, s);
	}
	b[n - 2] = seq;
	b[n - 1] = SYNC_BYTE;
}

static int cmd_ident(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t b[10];
	int rc = rd(0x03, b, sizeof(b));

	if (rc) {
		shell_error(sh, "read rc %d", rc);
		return rc;
	}
	shell_print(sh, "td: version %u pll %u ident %c%c%c%c%s", b[0], b[1], b[2], b[3], b[4], b[5],
		    memcmp(&b[2], "TDG1", 4) ? "  (not the Test & Diag image)" : "");
	return 0;
}

/* td spi <wr|rd> <len> <frames> [pattern]: MCU -> FPGA checks frames in the FPGA, FPGA -> MCU checks here */
static int cmd_spi(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t len, n, pat = 0;
	const bool write = !strcmp(argv[1], "wr");

	if (!a2k_parse_num(argv[2], sizeof(s_buf), &len) || !a2k_parse_num(argv[3], 100000, &n) || len < 3 ||
	    (argc > 4 && !a2k_parse_num(argv[4], 2, &pat))) {
		return -EINVAL;
	}
	uint8_t cnt0[5], cnt1[5];
	uint32_t bad_bytes = 0, bad_frames = 0;
	int rc = wr8(TD_SPI_CTRL, pat);

	rc = rc ?: wr8(TD_SPI_CLR, 1);
	if (!write) {
		const uint8_t tl[2] = { len & 0xFF, len >> 8 };

		rc = rc ?: fpga_write(TD_SPI_TXLN, tl, 2);
	}
	rc = rc ?: rd(RD_SPI, cnt0, 5);
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t f = 0; f < n && !rc; f++) {
		if (write) {
			make_frame(s_buf, pat, len, f);
			rc = fpga_write(TD_STREAM, s_buf, len);
		} else {
			static uint8_t exp[sizeof(s_buf)];

			rc = fpga_read(TD_STREAM, s_buf, len);
			make_frame(exp, pat, len, f);
			uint32_t bad = 0;

			for (uint32_t i = 0; i < len && !rc; i++) {
				bad += s_buf[i] != exp[i];
			}
			bad_bytes += bad;
			bad_frames += bad != 0;
		}
	}
	uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);

	rc = rc ?: rd(RD_SPI, cnt1, 5);
	uint64_t bytes = (uint64_t)len * n;

	shell_print(sh, "td spi %s %u B x %u: %u us, %u kB/s payload (%u kbit/s), rc %d", argv[1], len, n, us,
		    us ? (uint32_t)(bytes * 1000U / us) : 0, us ? (uint32_t)(bytes * 8000U / us) : 0, rc);
	if (write) {
		shell_print(sh, "  FPGA counters: frames %u err_data %u err_sync %u err_seq %u (8 bit, wrapping)",
			    (uint8_t)(cnt1[0] - cnt0[0]), (uint8_t)(cnt1[1] - cnt0[1]),
			    (uint8_t)(cnt1[2] - cnt0[2]), (uint8_t)(cnt1[3] - cnt0[3]));
	} else {
		shell_print(sh, "  MCU check: %u bad bytes in %u bad frames; FPGA tx frames %u",
			    bad_bytes, bad_frames, (uint8_t)(cnt1[4] - cnt0[4]));
	}
	return rc;
}

/* td cap [once|ring] [dump <words>]: start, wait, read all 512 words (4 x 18 bit), summarise */
static int cmd_cap(const struct shell *sh, size_t argc, char **argv)
{
	bool once = !(argc > 1 && !strcmp(argv[1], "ring"));
	uint32_t dump = 0;
	uint8_t st = 0;

	if (argc > 3 && !a2k_parse_num(argv[3], CAP_WORDS, &dump)) {
		return -EINVAL;
	}
	int rc = wr8(TD_CAPCFG, once);

	rc = rc ?: wr8(TD_CTRL, BIT(0));
	if (rc) {
		return rc;
	}
	/* 2048 clocks at 125 MHz = 16.4 us; the shell/SPI round trip is far longer: 5 ms is 1.25 x a slow poll */
	for (int i = 0; i < 5 && !(st & ST_CAP_FULL); i++) {
		k_msleep(1);
		rc = rd(RD_STATUS, &st, 1);
	}
	rc = rc ?: wr8(TD_CTRL, BIT(1));
	uint8_t wp[2];

	rc = rc ?: rd(RD_WP, wp, 2);
	if (rc) {
		return rc;
	}
	uint32_t amin[2] = { 255, 255 }, amax[2] = { 0, 0 }, clip = 0, ev = 0, words = 0;

	for (unsigned int p = 0; p < CAP_WORDS * 16 / 256; p++) {
		rc = fpga_read(TD_CAP_MEM + p * 256, s_buf, 256);
		for (unsigned int w = 0; w < 16 && !rc; w++, words++) {
			const uint8_t *b = &s_buf[w * 16];
			uint32_t lane[4];
			uint64_t v = 0;

			for (unsigned int i = 0; i < 8; i++) {
				v |= (uint64_t)b[i] << (8 * i);
			}
			for (unsigned int k = 0; k < 4; k++) {
				lane[k] = k < 3 ? (v >> (18 * k)) & 0x3FFFF : (v >> 54) | ((uint32_t)b[8] << 10);
				for (unsigned int c = 0; c < 2; c++) {
					uint32_t x = (lane[k] >> (8 * c)) & 0xFF;

					amin[c] = MIN(amin[c], x);
					amax[c] = MAX(amax[c], x);
				}
				clip += (lane[k] >> 16) & 1;
				ev += (lane[k] >> 17) & 1;
			}
			if (words < dump) {
				shell_print(sh, "w%03u %05x %05x %05x %05x", words, lane[0], lane[1], lane[2], lane[3]);
			}
		}
	}
	shell_print(sh, "td cap %s: status 0x%02x wp %u words %u; A %u..%u B %u..%u clip %u ev %u rc %d",
		    once ? "once" : "ring", st, wp[0] | (wp[1] << 8), words, amin[0], amax[0], amin[1], amax[1],
		    clip, ev, rc);
	return rc;
}

static void put_entry(uint8_t *b, uint8_t op, uint16_t v, uint8_t n)
{
	uint32_t e = (v & 0xFFF) | ((uint32_t)op << 12) | ((uint32_t)n << 14);

	b[0] = e;
	b[1] = e >> 8;
	b[2] = e >> 16;
	b[3] = 0;
}

#define HOLD 0
#define RAMP 1
#define JUMP 2
#define END  3
#define FOREVER 0x800

struct ent {
	uint8_t op, n;
	uint16_t v;
};

static const struct ent e_square[] = { { HOLD, 6, 0xC00 }, { HOLD, 6, 0x400 }, { JUMP, 0, FOREVER } };
static const struct ent e_trap[] = { { HOLD, 5, 0x400 }, { RAMP, 6, 0xC00 }, { HOLD, 5, 0xC00 },
				     { RAMP, 6, 0x400 }, { JUMP, 0, FOREVER } };
/* 8 pulses of 4 + 4 ticks, a 512-tick gap, repeat */
static const struct ent e_burst[] = { { HOLD, 2, 0xC00 }, { HOLD, 2, 0x400 }, { JUMP, 3, 0 },
				      { HOLD, 9, 0x800 }, { JUMP, 0, FOREVER } };

/* td awg <square|trap|burst|dc <hex12>|stop> */
static int cmd_awg(const struct shell *sh, size_t argc, char **argv)
{
	const struct ent *e = NULL;
	size_t n = 0;
	uint32_t dc = 0;

	if (!strcmp(argv[1], "square")) {
		e = e_square; n = ARRAY_SIZE(e_square);
	} else if (!strcmp(argv[1], "trap")) {
		e = e_trap; n = ARRAY_SIZE(e_trap);
	} else if (!strcmp(argv[1], "burst")) {
		e = e_burst; n = ARRAY_SIZE(e_burst);
	} else if (!strcmp(argv[1], "dc")) {
		if (argc < 3 || !a2k_parse_hex(argv[2], 0xFFF, &dc)) {
			return -EINVAL;
		}
	} else if (strcmp(argv[1], "stop")) {
		return -EINVAL;
	}
	int rc = wr8(TD_CTRL, BIT(3));   /* awg stop */

	if (n) {
		uint8_t b[4];

		for (size_t i = 0; i < n && !rc; i++) {
			put_entry(b, e[i].op, e[i].v, e[i].n);
			rc = fpga_write(TD_AWG_MEM + 4 * i, b, 4);
		}
		const uint8_t z[2] = { 0, 0 };

		rc = rc ?: fpga_write(TD_AWG_STRT, z, 2);
		rc = rc ?: wr8(TD_AWG_CTRL, 0);
		rc = rc ?: wr8(TD_CTRL, BIT(2));
	} else if (!strcmp(argv[1], "dc")) {
		const uint8_t d[2] = { dc & 0xFF, dc >> 8 };

		rc = rc ?: fpga_write(0x1E22, d, 2);
		rc = rc ?: wr8(TD_AWG_CTRL, 1);
	}
	shell_print(sh, "td awg %s: %zu entries rc %d", argv[1], n, rc);
	return rc;
}

static uint32_t isqrt(uint32_t x)
{
	uint32_t r = 0, bit = 1UL << 30;

	while (bit > x) {
		bit >>= 2;
	}
	while (bit) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

/* td meter <a|b> <gate bus clocks, < 65536> [lo hi]: sum, sum of squares, min, max, crossings */
static int cmd_meter(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t gate, lo = 100, hi = 160;

	if (!a2k_parse_num(argv[2], 65535, &gate) || (argc > 3 && !a2k_parse_num(argv[3], 255, &lo)) ||
	    (argc > 4 && !a2k_parse_num(argv[4], 255, &hi))) {
		return -EINVAL;
	}
	const uint8_t g[2] = { gate & 0xFF, gate >> 8 }, thr[2] = { lo, hi };
	int rc = wr8(TD_MSEL, !strcmp(argv[1], "b"));

	rc = rc ?: fpga_write(TD_MGATE, g, 2);
	rc = rc ?: fpga_write(TD_MTHR, thr, 2);
	rc = rc ?: wr8(TD_CTRL, BIT(4));
	uint8_t st = 0;

	/* gate <= 65535 bus clocks = 1.05 ms; 1.25 x = 2 ms, poll every 1 ms */
	for (int i = 0; i < 3 && !rc && !(st & ST_MET_DONE); i++) {
		k_msleep(1);
		rc = rd(RD_STATUS, &st, 1);
	}
	uint8_t r[17];

	rc = rc ?: rd(RD_MGATE, r, sizeof(r));
	if (rc || !(st & ST_MET_DONE)) {
		shell_error(sh, "td meter: not done (status 0x%02x rc %d)", st, rc);
		return rc ? rc : -ETIMEDOUT;
	}
	uint32_t cnt = r[0] | (r[1] << 8), sum = r[4] | (r[5] << 8) | (r[6] << 16);
	uint32_t sq = r[8] | (r[9] << 8) | (r[10] << 16) | ((uint32_t)r[11] << 24);

	shell_print(sh, "td meter %s: n %u sum %u sumsq %u min %u max %u cross %u", argv[1], cnt, sum, sq, r[0xD],
		    r[0xE], r[0xF] | (r[0x10] << 8));
	if (cnt) {
		shell_print(sh, "  mean %u.%03u rms %u (codes)", sum / cnt, (sum % cnt) * 1000 / cnt,
			    isqrt(sq / cnt));
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_td,
	SHELL_CMD_ARG(ident, NULL, "td ident: version, ident of the loaded image", cmd_ident, 1, 0),
	SHELL_CMD_ARG(spi, NULL, "td spi <wr|rd> <len> <frames> [pattern 0..2]: link throughput + integrity",
		      cmd_spi, 4, 1),
	SHELL_CMD_ARG(cap, NULL, "td cap [once|ring] [dump <words>]: raw capture, read all 512 words", cmd_cap, 1, 3),
	SHELL_CMD_ARG(awg, NULL, "td awg <square|trap|burst|dc <hex>|stop>: entry-list AWG", cmd_awg, 2, 1),
	SHELL_CMD_ARG(meter, NULL, "td meter <a|b> <gate> [lo hi]: gated sums", cmd_meter, 3, 2),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(td, &sub_td, "Test & Diag gateware", NULL);

#endif
