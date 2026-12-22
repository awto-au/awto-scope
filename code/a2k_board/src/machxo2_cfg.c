/* MachXO2 config-flash (CFG sector) programmer over SSPI, driven page by page from a host script
 * (vendors/hantek/2d82/scripts/fpga_cfg_write.py in awto-2000). awto-2000#336, command set TN-02155 Table 9.3.
 * Only the CFG sector is ever erased or programmed: the erase mask is the constant below (never UFM
 * 0x08, Feature Row 0x02 or SRAM 0x01), no Feature Row / FEABITS / security opcode exists here. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <string.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/machxo2_sspi.h"
#include "a2k_board/fpga_cfg_upload.h"
#include "ufm_priv.h"

#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && defined(CONFIG_AW2_FPGA_CFG_WRITE)

LOG_MODULE_REGISTER(a2k_xo2cfg, LOG_LEVEL_INF);

#define OP_ERASE      0x0E
#define OP_INIT_CFG   0x46
#define OP_SET_ADDR   0xB4
#define OP_PROG_CFG   0x70
#define OP_READ_CFG   0x73
#define OP_PROG_DONE  0x5E

#define ERASE_CFG_ARG 0x04   /* ISC_ERASE operand bit 18 = Configuration Flash only (TN-02155 Table 9.3) */
#define CFG_PAGES     2175   /* LCMXO2-1200, TN-02155 Table 9.1 */
#define PAGE          16
#define WR_PAGES      4      /* pages per `fpga cfg wr` (shell line buffer is 256 B) */
#define RD_CHUNK      32     /* pages per read command (+1 duplicate first page, TN-02155 p75) */

#define ST_DONE BIT(8)
#define ST_BUSY BIT(12)
#define ST_FAIL BIT(13)

/* tErase (max) for LCMXO2-1200 = 15000 ms, "recommended for algorithm based time-outs" (TN-02163 Table 20.1) x 1.25.
 * Expiry: log op + elapsed, -ETIMEDOUT. */
#define ERASE_LIMIT_US 18750000U
/* tProgramCFG 1 page = 0.2 ms average (TN-02163 Table 20.1; no max given). Slowest of 2175 pages measured
 * 440 us (awto-2000#336) x 1.25. Expiry as above. */
#define PROG_LIMIT_US  550U
/* PROGRAM_DONE: no datasheet figure; one page-program time x 1.25 x 10 (single bit, bench-checked). */
#define DONE_LIMIT_US 500U

static uint32_t s_max_us;   /* slowest page-program busy time since the last erase */
static bool s_open;   /* erased by this session; `wr` and `done` refuse otherwise */
static uint8_t s_rd[(RD_CHUNK + 1) * PAGE];

static int frame(uint8_t op, const uint8_t arg[3], const uint8_t *wr, size_t nw)
{
	uint8_t tx[4 + WR_PAGES * PAGE];

	__ASSERT_NO_MSG(nw <= WR_PAGES * PAGE);
	tx[0] = op;
	memcpy(&tx[1], arg, 3);
	memcpy(&tx[4], wr, nw);
	const struct spi_buf tb = { .buf = tx, .len = 4 + nw };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };

	return aw2_spi1_write(mx2_sspi_spec(), &txs);
}

static const uint8_t Z3[3];

/* Expiry is judged from the time sampled BEFORE each status read: a preemption between read and check
 * cannot fail a wait that already finished (awto-2000#388). */
static int wait_idle(const char *what, uint32_t limit_us, uint32_t poll_us, uint32_t *took_us)
{
	uint32_t t0 = k_cycle_get_32(), st, us;

	for (;;) {
		us = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
		int rc = mx2_sspi_op32(MX2_OP_READ_STATUS, &st);

		if (rc) {
			*took_us = us;
			return rc;
		}
		if (!(st & ST_BUSY)) {
			break;
		}
		if (us > limit_us) {
			*took_us = us;
			LOG_ERR("%s: busy after %u us, limit %u us", what, us, limit_us);
			return -ETIMEDOUT;
		}
		if (poll_us) {
			k_usleep(poll_us);
		}
	}
	*took_us = us;
	if (st & ST_FAIL) {
		LOG_ERR("%s: FAIL flag, status 0x%08x, %u us", what, st, us);
		return -EIO;
	}
	return 0;
}

static int session_begin(void)
{
	int rc = mx2_sspi_enable_x();

	if (rc) {
		LOG_ERR("cfg: ISC_ENABLE_X failed (%d)", rc);
		mx2_sspi_disable();
	}
	return rc;
}

static int set_cfg_addr(unsigned int page)
{
	const uint8_t d[4] = { 0x00, 0x00, page >> 8, page & 0xFF };   /* M = 0: Configuration Flash */

	return page ? frame(OP_SET_ADDR, Z3, d, sizeof(d)) : frame(OP_INIT_CFG, Z3, NULL, 0);
}

/* Session open. Streams the whole CFG sector through the CRC; -EACCES if read-protected. */
static int cfg_crc_locked(uint32_t *crc)
{
	uint32_t st, c = 0;
	int rc = mx2_sspi_op32(MX2_OP_READ_STATUS, &st);

	if (rc) {
		return rc;
	}
	if (!(st & MX2_ST_READ_EN)) {
		return -EACCES;
	}
	rc = set_cfg_addr(0);
	for (unsigned int p = 0; !rc && p < CFG_PAGES; p += RD_CHUNK) {
		unsigned int n = MIN((unsigned int)RD_CHUNK, CFG_PAGES - p);
		unsigned int cnt = n + 1;
		const uint8_t cmd[4] = { OP_READ_CFG, 0x10, cnt >> 8, cnt & 0xFF };

		rc = mx2_sspi_xfer(cmd, sizeof(cmd), s_rd, (size_t)cnt * PAGE);
		c = crc32_ieee_update(c, &s_rd[PAGE], (size_t)n * PAGE);
	}
	*crc = c;
	return rc;
}

static bool yes(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[argc - 1], "--yes")) {
		return true;
	}
	shell_error(sh, "refused: this erases/programs the FPGA config flash; add --yes");
	return false;
}

static int cmd_erase(const struct shell *sh, size_t argc, char **argv)
{
	const uint8_t arg[3] = { ERASE_CFG_ARG, 0, 0 };
	uint32_t took = 0;
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	s_open = false;
	rc = session_begin();
	if (!rc) {
		rc = frame(OP_ERASE, arg, NULL, 0);
		rc = rc ?: wait_idle("erase cfg", ERASE_LIMIT_US, 1000, &took);
		mx2_sspi_disable();
	}
	s_open = !rc;
	s_max_us = 0;
	k_mutex_unlock(&ufm_lock);
	shell_print(sh, "cfg erase: %s (%d), %u us", rc ? "FAIL" : "ok", rc, took);
	return rc;
}

/* fpga cfg wr <page dec> <hex, 16 B per page, up to 4 pages> */
static int cmd_wr(const struct shell *sh, size_t argc, char **argv)
{
	static const uint8_t arg[3] = { 0, 0, 1 };
	uint8_t buf[WR_PAGES * PAGE];
	uint32_t page, took = 0;
	size_t hl = strlen(argv[2]), n = hl / 2;
	int rc = 0;

	if (!s_open) {
		shell_error(sh, "cfg wr: no erased session (run `fpga cfg erase --yes`)");
		return -EPERM;
	}
	if (!a2k_parse_num(argv[1], CFG_PAGES - 1, &page) || hl % 2 || !n || n % PAGE || n > sizeof(buf) ||
	    page + n / PAGE > CFG_PAGES) {
		shell_error(sh, "cfg wr: <page 0..%d> <hex, 1..%d pages of %d B>", CFG_PAGES - 1, WR_PAGES, PAGE);
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i++) {
		uint32_t b;
		char h[3] = { argv[2][2 * i], argv[2][2 * i + 1], 0 };

		if (!a2k_parse_hex(h, 0xFF, &b)) {
			shell_error(sh, "cfg wr: bad hex");
			return -EINVAL;
		}
		buf[i] = b;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = session_begin();
	if (!rc) {
		rc = set_cfg_addr(page);
		for (size_t i = 0; !rc && i < n / PAGE; i++) {
			rc = frame(OP_PROG_CFG, arg, &buf[i * PAGE], PAGE);
			rc = rc ?: wait_idle("prog cfg page", PROG_LIMIT_US, 0, &took);
			s_max_us = MAX(s_max_us, took);
		}
		mx2_sspi_disable();
	}
	k_mutex_unlock(&ufm_lock);
	if (rc) {
		s_open = false;
	}
	shell_print(sh, "cfg wr %u: %s (%d) max %u us", page, rc ? "FAIL" : "ok", rc, s_max_us);
	return rc;
}

/* fpga cfg crc: crc32 (IEEE, as zlib) over all 2175 pages as read back; read-only */
static int cmd_crc(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t crc = 0;
	int rc;

	ARG_UNUSED(argc); ARG_UNUSED(argv);
	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = session_begin();
	if (!rc) {
		rc = cfg_crc_locked(&crc);
		mx2_sspi_disable();
	}
	k_mutex_unlock(&ufm_lock);
	if (rc) {
		shell_error(sh, "cfg crc: FAIL (%d)", rc);
	} else {
		shell_print(sh, "cfg crc32 0x%08x over %d pages", crc, CFG_PAGES);
	}
	return rc;
}

/* fpga cfg done <crc32 hex> --yes: DONE is programmed only if the read-back crc matches */
static int cmd_done(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t want, crc = 0, st = 0, took = 0;
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	if (argc != 3 || !a2k_parse_hex(argv[1], 0xFFFFFFFFu, &want)) {
		shell_error(sh, "cfg done: <crc32 hex> --yes");
		return -EINVAL;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = session_begin();
	if (!rc) {
		rc = cfg_crc_locked(&crc);
		if (!rc && crc != want) {
			shell_error(sh, "cfg done: read-back crc32 0x%08x, want 0x%08x: DONE not programmed", crc, want);
			rc = -EIO;
		}
		if (!rc) {
			rc = frame(OP_PROG_DONE, Z3, NULL, 0);
			rc = rc ?: wait_idle("program done", DONE_LIMIT_US, 0, &took);
		}
		mx2_sspi_op32(MX2_OP_READ_STATUS, &st);
		mx2_sspi_disable();
	}
	k_mutex_unlock(&ufm_lock);
	if (!rc) {
		s_open = false;
	}
	shell_print(sh, "cfg done: %s (%d), status 0x%08x DONE=%d, %u us", rc ? "FAIL" : "ok", rc, st, !!(st & ST_DONE), took);
	return rc;
}

/* Host upload (SCPI :FPGA:IMAGe:* kind CFG, awto-2000#399): erase at begin, program each block as it arrives,
 * END checks the received CRC32, the read-back CRC32, then programs DONE. Nothing is held in RAM beyond one page. */
static struct {
	bool open;
	uint32_t want_crc, crc, got, page;
	uint8_t carry[PAGE];
	uint8_t ncarry;
} s_up;

static int up_fail(int rc)
{
	s_up.open = false;
	s_open = false;
	return rc;
}

int fpga_cfg_up_begin(uint32_t len, uint32_t crc)
{
	const uint8_t arg[3] = { ERASE_CFG_ARG, 0, 0 };
	uint32_t took = 0;
	int rc;

	s_up.open = false;
	if (len != CFG_PAGES * PAGE) {
		return -EINVAL;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	s_open = false;
	rc = session_begin();
	if (!rc) {
		rc = frame(OP_ERASE, arg, NULL, 0);
		rc = rc ?: wait_idle("erase cfg", ERASE_LIMIT_US, 1000, &took);
		mx2_sspi_disable();
	}
	k_mutex_unlock(&ufm_lock);
	if (rc) {
		return rc;
	}
	memset(&s_up, 0, sizeof(s_up));
	s_up.open = true;
	s_up.want_crc = crc;
	s_open = true;
	s_max_us = 0;
	return 0;
}

/* Programs the whole pages in d (page = s_up.page onward) in one SSPI session. */
static int up_prog(const uint8_t *d, size_t pages)
{
	static const uint8_t arg[3] = { 0, 0, 1 };
	uint32_t took;
	int rc;

	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = session_begin();
	if (!rc) {
		rc = set_cfg_addr(s_up.page);
		for (size_t i = 0; !rc && i < pages; i++) {
			rc = frame(OP_PROG_CFG, arg, &d[i * PAGE], PAGE);
			rc = rc ?: wait_idle("prog cfg page", PROG_LIMIT_US, 0, &took);
			s_max_us = MAX(s_max_us, took);
		}
		mx2_sspi_disable();
	}
	k_mutex_unlock(&ufm_lock);
	s_up.page += pages;
	return rc;
}

int fpga_cfg_up_put(const uint8_t *d, size_t n)
{
	size_t take;

	if (!s_up.open) {
		return -EPROTO;
	}
	if (n > CFG_PAGES * PAGE - s_up.got) {
		return up_fail(-ENOSPC);
	}
	s_up.crc = crc32_ieee_update(s_up.crc, d, n);
	s_up.got += n;
	if (s_up.ncarry) {
		take = MIN((size_t)(PAGE - s_up.ncarry), n);
		memcpy(&s_up.carry[s_up.ncarry], d, take);
		s_up.ncarry += take;
		d += take;
		n -= take;
		if (s_up.ncarry == PAGE) {
			s_up.ncarry = 0;
			if (up_prog(s_up.carry, 1)) {
				return up_fail(-EIO);
			}
		}
	}
	if (n / PAGE && up_prog(d, n / PAGE)) {
		return up_fail(-EIO);
	}
	d += n / PAGE * PAGE;
	n %= PAGE;
	memcpy(s_up.carry, d, n);
	s_up.ncarry = n;
	return 0;
}

int fpga_cfg_up_end(void)
{
	uint32_t crc = 0, st = 0, took = 0;
	int rc;

	if (!s_up.open) {
		return -EPROTO;
	}
	if (s_up.got != CFG_PAGES * PAGE) {
		return up_fail(-EMSGSIZE);
	}
	if (s_up.crc != s_up.want_crc) {
		return up_fail(-EBADMSG);
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = session_begin();
	if (!rc) {
		rc = cfg_crc_locked(&crc);
		if (!rc && crc != s_up.want_crc) {
			LOG_ERR("cfg upload: read-back crc32 0x%08x, want 0x%08x", crc, s_up.want_crc);
			rc = -EILSEQ;
		}
		if (!rc) {
			rc = frame(OP_PROG_DONE, Z3, NULL, 0);
			rc = rc ?: wait_idle("program done", DONE_LIMIT_US, 0, &took);
		}
		if (!rc) {
			rc = mx2_sspi_op32(MX2_OP_READ_STATUS, &st);
			rc = rc ?: (st & ST_DONE) ? 0 : -EIO;
		}
		mx2_sspi_disable();
	}
	k_mutex_unlock(&ufm_lock);
	s_up.open = false;
	s_open = false;
	return rc;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_cfg,
	SHELL_CMD_ARG(erase, NULL, "erase --yes: ERASE the CFG sector only (never UFM / Feature Row)", cmd_erase, 2, 0),
	SHELL_CMD_ARG(wr, NULL, "wr <page dec> <hex 1..4 pages>: program CFG pages after erase", cmd_wr, 3, 0),
	SHELL_CMD(crc, NULL, "crc32 of the CFG sector as read back (read-only)", cmd_crc),
	SHELL_CMD_ARG(done, NULL, "done <crc32 hex> --yes: program DONE if the read-back crc matches", cmd_done, 3, 0),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((fpga), cfg, &sub_fpga_cfg, "CFG flash: erase | wr | crc | done (awto-2000#336)", NULL, 1, 0);

#endif
