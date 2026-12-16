/* `fpga spi hz|soak`: runtime SPI1 SCK and a byte/bit integrity soak of the three SPI1 paths.
 * Rate decision and bench method: awto-2000#283. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA) && defined(CONFIG_SHELL)

#include <errno.h>
#include <string.h>
#include <zephyr/shell/shell.h>
#include <a2k_board/spi1.h>
#include "a2k/util/hexarg.h"
#include "a2k/zephyr/lvgl_task.h"

static int cmd_hz(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t hz;

	if (argc > 1 && (!a2k_parse_num(argv[1], 0xFFFFFFFFu, &hz) || aw2_spi1_hz_set(hz))) {
		shell_error(sh, "fpga spi hz: <hz> not below pclk/256 (%u Hz)", aw2_spi1_pclk() >> 8);
		return -EINVAL;
	}
	hz = aw2_spi1_hz_get();
	uint32_t act = aw2_spi1_hz_actual(hz);

	shell_print(sh, "spi1 sck: requested %u Hz, actual %u Hz (pclk %u / %u)", hz, act,
		    aw2_spi1_pclk(), act ? aw2_spi1_pclk() / act : 0);
	return 0;
}

#if defined(CONFIG_AW2_STOCK_FPGA)

#include "stock_fpga_priv.h"

#define SOAK_MAX      2048u   /* window bytes; the stock whole-ring burst is RING_LEN */
#define SOAK_DEFAULT  1024u
#define SOAK_DIV      49u     /* stock boot rate, as `stock cap` */
#define SOAK_TBL      0x31u
/* 1.25 x ring fill time (RING_LEN x (div+1) x (tbl+1) / 500 MHz), as `stock cap` */
#define FREEZE_MS     MAX(1u, (RING_LEN * (SOAK_DIV + 1u) * (SOAK_TBL + 1u) / 500u) * 5u / 4u / 1000u)
/* Bench backstop per path: no measured worst case yet; expiry prints the iterations done */
#define PATH_LIMIT_MS 20000
#define PROGRESS_MS   1000
#define HLEN_ID       3u
#define HLEN_WIN      6u
#define ID_N          8u
#define ID_CMP        7u      /* byte 7 of REG 0x05 is live, not ident (awto-2000#283) */

static const struct spi_dt_spec s_spi = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

static uint8_t s_tx[HLEN_WIN + SOAK_MAX], s_rx[HLEN_WIN + SOAK_MAX], s_ref[SOAK_MAX], s_chk[SOAK_MAX];
static uint8_t s_id_ref[ID_N];

static struct soak_stats {
	uint32_t iters, rc_err, drops, bad_frames, bad_bytes, id_bad, id_drop;
	uint32_t bits[8];
	int32_t first_iter, first_off;
	uint8_t first_ref, first_got;
	uint64_t cyc, bytes;
} s_st;

static bool all_ff(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (b[i] != 0xff) {
			return false;
		}
	}
	return true;
}

/* One CS window on a forced path; payload lands at s_rx + hlen */
static int rd(enum aw2_spi1_path p, bool win, size_t n)
{
	const size_t hl = win ? HLEN_WIN : HLEN_ID;
	const uint8_t id[HLEN_ID] = { ST_READ, 0x05, ST_READ };
	const uint8_t wn[HLEN_WIN] = { ST_BURST, 0x01, 0x00, 0x00, ST_BURST, 0x01 };

	memcpy(s_tx, win ? wn : id, hl);
	memset(&s_tx[hl], sfpga_dummy_val, n);
	const struct spi_buf tb = { .buf = s_tx, .len = hl + n };
	const struct spi_buf rb = { .buf = s_rx, .len = hl + n };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };

	return aw2_spi1_xfer(&s_spi, &txs, &rxs, p);
}

/* Read until not all 0xFF (V07 drops ~1 in 200 transactions), up to 3 tries */
static int rd_retry(bool win, size_t n)
{
	const size_t hl = win ? HLEN_WIN : HLEN_ID;
	int rc = 0;

	for (int t = 0; t < 3; t++) {
		rc = rd(AW2_SPI1_ZEPHYR, win, n);
		if (rc || !all_ff(&s_rx[hl], n)) {
			break;
		}
	}
	return rc;
}

/* AUTO sweep, stock boot rate, wait for done: the ring stops writing once done */
static int freeze(const struct shell *sh)
{
	const uint8_t autosw = 1, d4[4] = { SOAK_DIV }, arm[3] = { ST_CTRL, 0x07, SOAK_TBL };
	uint8_t st = 0;
	int rc = sfpga_write(0x17, &autosw, 1);

	rc = rc ?: sfpga_write(0x0f, d4, sizeof(d4));
	rc = rc ?: sfpga_xfer(arm, sizeof(arm), 0);
	sfpga_arm_val = SOAK_TBL;
	int64_t t0 = k_uptime_get();

	while (rc == 0) {
		rc = sfpga_status(&st);
		if (rc || (st != 0xff && (st & ST_DONE)) || k_uptime_get() - t0 > FREEZE_MS) {
			break;
		}
		k_msleep(1);
	}
	if (rc || st == 0xff || !(st & ST_DONE)) {
		shell_error(sh, "soak: capture not done in %u ms (status 0x%02x, rc %d)", (unsigned)FREEZE_MS,
			    st, rc);
		return rc ? rc : -ETIMEDOUT;
	}
	return 0;
}

static void note_bad(const uint8_t *got, size_t n, uint32_t it)
{
	bool bad = false;

	for (size_t i = 0; i < n; i++) {
		uint8_t x = got[i] ^ s_ref[i];

		if (!x) {
			continue;
		}
		if (!bad && s_st.first_iter < 0) {
			s_st.first_iter = it;
			s_st.first_off = i;
			s_st.first_ref = s_ref[i];
			s_st.first_got = got[i];
		}
		bad = true;
		s_st.bad_bytes++;
		for (int b = 0; b < 8; b++) {
			s_st.bits[b] += (x >> b) & 1;
		}
	}
	s_st.bad_frames += bad;
}

static void run_path(const struct shell *sh, enum aw2_spi1_path p, const char *name, size_t n, uint32_t iters,
		     bool win)
{
	const bool ref_ff = all_ff(s_ref, n);
	int64_t t0 = k_uptime_get(), tp = t0;

	memset(&s_st, 0, sizeof(s_st));
	s_st.first_iter = -1;
	rd(AW2_SPI1_ZEPHYR, false, ID_N);   /* programs CR1 for the fast path, untimed */
	for (uint32_t i = 0; i < iters; i++) {
		int rc = rd(p, false, ID_N);

		if (rc) {
			s_st.rc_err++;
		} else if (all_ff(&s_rx[HLEN_ID], ID_N)) {
			s_st.id_drop++;
		} else if (memcmp(&s_rx[HLEN_ID], s_id_ref, ID_CMP)) {
			s_st.id_bad++;
		}
		if (win) {
			uint32_t c0 = k_cycle_get_32();

			rc = rd(p, true, n);
			s_st.cyc += k_cycle_get_32() - c0;
			s_st.bytes += n;
			if (rc) {
				s_st.rc_err++;
			} else if (all_ff(&s_rx[HLEN_WIN], n) && !ref_ff) {
				s_st.drops++;
			} else if (memcmp(&s_rx[HLEN_WIN], s_ref, n)) {
				note_bad(&s_rx[HLEN_WIN], n, i);
			}
		}
		s_st.iters = i + 1;
		int64_t now = k_uptime_get();

		if (now - tp >= PROGRESS_MS) {
			tp = now;
			shell_print(sh, "  %s %u/%u, bad frames %u, drops %u, rc %u", name, i + 1, iters,
				    s_st.bad_frames, s_st.drops, s_st.rc_err);
		}
		if (now - t0 > PATH_LIMIT_MS) {
			shell_warn(sh, "  %s: %u ms limit hit after %u iterations", name, PATH_LIMIT_MS, i + 1);
			break;
		}
	}
	const uint32_t hz = aw2_spi1_hz_actual(aw2_spi1_hz_get());
	const uint64_t us = (uint64_t)s_st.cyc * 1000000u / sys_clock_hw_cycles_per_sec();
	const uint32_t milli = us ? (uint32_t)(s_st.bytes * 1000u / us) : 0;
	const uint32_t wire = us ? (uint32_t)(s_st.bytes * (HLEN_WIN + n) * 1000u / n / us) : 0;

	shell_print(sh, "soak %-4s %u Hz: %u x %u B, %u ms; %u.%03u MB/s payload, %u.%03u MB/s wire "
		    "(SCK/8 = %u.%03u)", name, hz, s_st.iters, win ? (uint32_t)n : ID_N,
		    (uint32_t)(k_uptime_get() - t0), milli / 1000, milli % 1000, wire / 1000, wire % 1000,
		    hz / 8000000, (hz / 8000) % 1000);
	shell_print(sh, "  bad frames %u, bad bytes %u, all-FF drops %u, ident bad %u drop %u, spi rc %u",
		    s_st.bad_frames, s_st.bad_bytes, s_st.drops, s_st.id_bad, s_st.id_drop, s_st.rc_err);
	if (s_st.first_iter >= 0) {
		shell_print(sh, "  first bad: iter %d offset %d ref %02x got %02x", s_st.first_iter,
			    s_st.first_off, s_st.first_ref, s_st.first_got);
	}
	shell_print(sh, "  bit errors b7..b0: %u %u %u %u %u %u %u %u", s_st.bits[7], s_st.bits[6],
		    s_st.bits[5], s_st.bits[4], s_st.bits[3], s_st.bits[2], s_st.bits[1], s_st.bits[0]);
}

/* soak <iters> [bytes]: reference at pclk/8, then the three paths at the current rate */
static int cmd_soak(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t iters, n = SOAK_DEFAULT;

	if (!a2k_parse_num(argv[1], 1000000, &iters) || !iters ||
	    (argc > 2 && (!a2k_parse_num(argv[2], SOAK_MAX, &n) || !n))) {
		shell_error(sh, "fpga spi soak: <iters 1..1000000> [bytes 1..%u]", SOAK_MAX);
		return -EINVAL;
	}
	const uint32_t cur = aw2_spi1_hz_get(), ref_hz = aw2_spi1_pclk() / 8;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	aw2_spi1_hz_set(ref_hz);
	int rc = freeze(sh);
	bool stable = false;

	if (rc == 0) {
		rc = rd_retry(false, ID_N);
		memcpy(s_id_ref, &s_rx[HLEN_ID], ID_N);
		rc = rc ?: rd_retry(true, n);
		memcpy(s_ref, &s_rx[HLEN_WIN], n);
		rc = rc ?: rd_retry(true, n);
		stable = rc == 0 && !memcmp(s_ref, &s_rx[HLEN_WIN], n);
	}
	aw2_spi1_hz_set(cur);
	if (rc) {
		k_mutex_unlock(&sfpga_lock);
		shell_error(sh, "fpga spi soak: reference read rc %d", rc);
		return rc;
	}
	shell_print(sh, "soak ref at %u Hz: ident %02x %02x %02x %02x %02x %02x %02x %02x, window %u B %s",
		    aw2_spi1_hz_actual(ref_hz), s_id_ref[0], s_id_ref[1], s_id_ref[2], s_id_ref[3],
		    s_id_ref[4], s_id_ref[5], s_id_ref[6], s_id_ref[7], n,
		    stable ? "stable (two reads equal)" : "NOT stable: ident only, window skipped");
	shell_print(sh, "soak at %u Hz (requested %u): %u iterations per path", aw2_spi1_hz_actual(cur),
		    cur, iters);
	/* The fast path holds IRQs off for a whole frame, longer than an LCD DMA chunk tolerates (#285) */
	if (a2k_lvgl_pause(true) != 0) {
		shell_warn(sh, "soak: LVGL render still running, LCD DMA may time out");
	}
	run_path(sh, AW2_SPI1_FAST, "fast", n, iters, stable);
	run_path(sh, AW2_SPI1_ZEPHYR, "zeph", n, iters, stable);
	run_path(sh, AW2_SPI1_DMA, "dma", n, iters, stable);
	a2k_lvgl_pause(false);
	if (stable) {
		aw2_spi1_hz_set(ref_hz);
		rc = rd_retry(true, n);
		memcpy(s_chk, &s_rx[HLEN_WIN], n);
		aw2_spi1_hz_set(cur);
		shell_print(sh, "soak ring after run at %u Hz: %s", aw2_spi1_hz_actual(ref_hz),
			    rc ? "read failed" : memcmp(s_chk, s_ref, n) ? "CHANGED (results invalid)" : "unchanged");
	}
	k_mutex_unlock(&sfpga_lock);
	return 0;
}
#endif /* CONFIG_AW2_STOCK_FPGA */

#if defined(CONFIG_AW2_STOCK_FPGA)
SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_spi,
	SHELL_CMD_ARG(hz, NULL, "hz [hz]: show or set the runtime FPGA link SCK (all SPI1 users)", cmd_hz, 1, 1),
	SHELL_CMD_ARG(soak, NULL, "soak <iters> [bytes]: stock ident + frozen ring window vs a pclk/8 reference, 3 paths",
		      cmd_soak, 2, 1),
	SHELL_SUBCMD_SET_END);
#else
SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_spi,
	SHELL_CMD_ARG(hz, NULL, "hz [hz]: show or set the runtime FPGA link SCK (all SPI1 users)", cmd_hz, 1, 1),
	SHELL_SUBCMD_SET_END);
#endif
SHELL_SUBCMD_ADD((fpga), spi, &sub_fpga_spi, "spi hz [hz] | soak <iters> [bytes]", NULL, 1, 0);

#endif
