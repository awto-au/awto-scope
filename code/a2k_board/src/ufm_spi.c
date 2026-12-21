/* aw2 UFM low-level SSPI page I/O (TN-02155 Table 9.3): session, read, program, erase. */
#include "ufm_priv.h"

#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && defined(CONFIG_AW2_UFM)

LOG_MODULE_REGISTER(a2k_ufm, LOG_LEVEL_INF);

static struct spi_dt_spec s_sspi = SPI_DT_SPEC_GET(
	SSPI_NODE, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

#define OP_ENABLE_X    0x74
#define OP_CHECK_BUSY  0xF0
#define OP_READ_STATUS 0x3C
#define OP_ERASE       0x0E
#define OP_SET_ADDR    0xB4
#define OP_INIT_UFM    0x47
#define OP_PROG_UFM    0xC9
#define OP_READ_UFM    0xCA
#define OP_DISABLE     0x26
#define OP_NOOP        0xFF

#define ST_BUSY BIT(12)
#define ST_FAIL BIT(13)

#define ERASE_UFM_ARG   0x08     /* ISC_ERASE operand bit 19: UFM only, same as stock */
#define CHUNK           16       /* pages per read command; the command returns one extra */

/* Erase: FPGA-TN-02163-2.9 Table 20.1 tErase(max), "recommended for time-outs", LCMXO2-1200:
 * 15000 ms. x 1.25. Typ-max UFM erase is 700 ms (an average). Expiry: log op + elapsed. */
#define ERASE_LIMIT_US  18750000U
/* Page program: TN-02163 Table 20.1 gives 0.2 ms per page as an average, no max; limit = 1.25 x.
 * Judged on the time BEFORE the poll that read BUSY (preemption cannot inflate it). awto-2000#377. */
#define PROG_LIMIT_US   250U
/* ISC_ENABLE_X settle: 5 us (TN-02155), polled 8 x ~1 us. Expiry: -ETIMEDOUT. */
#define ENABLE_POLLS    8

static uint8_t s_buf[(CHUNK + 1) * UFM_PAGE_BYTES];

/* One CS-framed transaction: 4-byte command, optional write payload, optional read. */
static int xfer(uint8_t op, const uint8_t arg[3], const uint8_t *wr, size_t nw, uint8_t *rd, size_t nr)
{
	uint8_t tx[4 + UFM_PAGE_BYTES];

	__ASSERT_NO_MSG(nw <= UFM_PAGE_BYTES);
	tx[0] = op;
	memcpy(&tx[1], arg, 3);
	if (nw) {
		memcpy(&tx[4], wr, nw);
	}
	const struct spi_buf tb = { .buf = tx, .len = 4 + nw };
	const struct spi_buf tb2[2] = { tb, { .buf = NULL, .len = nr } };
	const struct spi_buf rb2[2] = { { .buf = NULL, .len = 4 + nw }, { .buf = rd, .len = nr } };
	const struct spi_buf_set txs = { .buffers = tb2, .count = nr ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb2, .count = nr ? 2 : 1 };

	return aw2_spi1_transceive(&s_sspi, &txs, nr ? &rxs : NULL);
}

static const uint8_t Z3[3];

static int status(uint32_t *st)
{
	uint8_t r[4];
	int rc = xfer(OP_READ_STATUS, Z3, NULL, 0, r, 4);

	*st = sys_get_be32(r);
	return rc;
}

static uint32_t s_last_us, s_erase_us;
static uint32_t s_prog_lo_max, s_prog_hi_max, s_prog_n;

/* Busy time of a page program: lo = start of the last poll that read BUSY, hi = end of the poll
 * that read idle (includes preemption and lock waits). Max over all programs since boot. */
void ufm_prog_stats(uint32_t *lo_max, uint32_t *hi_max, uint32_t *n)
{
	*lo_max = s_prog_lo_max;
	*hi_max = s_prog_hi_max;
	*n = s_prog_n;
}

uint32_t ufm_last_erase_us(void)
{
	return s_erase_us;
}

/* Poll until BUSY clears; expiry or FAIL flag is an error. Sets s_last_us (elapsed). */
static int wait_idle(const char *what, uint32_t limit_us, uint32_t poll_us)
{
	uint32_t t0 = k_cycle_get_32(), st, us, pre = 0, busy_lo = 0;

	for (;;) {
		int rc;

		pre = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
		rc = status(&st);
		us = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
		s_last_us = us;
		if (rc) {
			return rc;
		}
		if (!(st & ST_BUSY)) {
			break;
		}
		busy_lo = pre;
		if (pre > limit_us) {
			LOG_ERR("%s: busy at %u us, limit %u us (poll ended %u us)", what, pre, limit_us, us);
			return -ETIMEDOUT;
		}
		if (poll_us) {
			k_usleep(poll_us);
		}
	}
	if (limit_us == PROG_LIMIT_US) {
		s_prog_n++;
		s_prog_lo_max = MAX(s_prog_lo_max, busy_lo);
		s_prog_hi_max = MAX(s_prog_hi_max, us);
	}
	if (st & ST_FAIL) {
		LOG_ERR("%s: FAIL flag, status 0x%08x, %u us", what, st, us);
		return -EIO;
	}
	return 0;
}

int ufm_begin(void)
{
	static const uint8_t arg[3] = { 0x08, 0x00, 0x00 };   /* flash, transparent */
	uint8_t busy = 0x80;
	/* A previous erase may still be running; status reads work without enable. */
	uint32_t st = ST_BUSY, t0 = k_cycle_get_32();
	int rc = 0;

	while (!rc && (st & ST_BUSY)) {
		rc = status(&st);
		if ((st & ST_BUSY) && k_cyc_to_us_ceil32(k_cycle_get_32() - t0) > ERASE_LIMIT_US) {
			LOG_ERR("pre-enable: still busy after %u us", ERASE_LIMIT_US);
			return -ETIMEDOUT;
		}
		if (!rc && (st & ST_BUSY)) {
			k_usleep(1000);
		}
	}
	if (rc) {
		return rc;
	}
	rc = xfer(OP_ENABLE_X, arg, NULL, 0, NULL, 0);

	if (rc) {
		return rc;
	}
	k_busy_wait(4);   /* 5 us - 10 % */
	for (int i = 0; i < ENABLE_POLLS && (busy & 0x80); i++) {
		xfer(OP_CHECK_BUSY, Z3, NULL, 0, &busy, 1);
		k_busy_wait(1);
	}
	if (busy & 0x80) {
		LOG_ERR("enable_x: busy after %d polls", ENABLE_POLLS);
		return -ETIMEDOUT;
	}
	return 0;
}

void ufm_end(void)
{
	static const uint8_t ff[3] = { 0xFF, 0xFF, 0xFF };

	xfer(OP_DISABLE, Z3, NULL, 0, NULL, 0);
	xfer(OP_NOOP, ff, NULL, 0, NULL, 0);
}

static int set_addr(unsigned int page)
{
	const uint8_t d[4] = { 0x40, 0x00, page >> 8, page & 0xFF };   /* M=4: UFM */

	if (page == 0) {
		return xfer(OP_INIT_UFM, Z3, NULL, 0, NULL, 0);
	}
	return xfer(OP_SET_ADDR, Z3, d, 4, NULL, 0);
}

/* Session must be open. A multi-page read returns the first page twice (TN-02155 p75). */
int ufm_rd_locked(unsigned int first, unsigned int n, uint8_t *out)
{
	while (n) {
		unsigned int k = MIN(n, (unsigned int)CHUNK);
		unsigned int cnt = k > 1 ? k + 1 : k;
		const uint8_t arg[3] = { 0x10, cnt >> 8, cnt & 0xFF };
		int rc = set_addr(first);

		if (!rc) {
			rc = xfer(OP_READ_UFM, arg, NULL, 0, s_buf, cnt * UFM_PAGE_BYTES);
		}
		if (rc) {
			return rc;
		}
		memcpy(out, &s_buf[(cnt - k) * UFM_PAGE_BYTES], k * UFM_PAGE_BYTES);
		out += k * UFM_PAGE_BYTES;
		first += k;
		n -= k;
	}
	return 0;
}

bool ufm_zero16(const uint8_t *p)
{
	for (int i = 0; i < UFM_PAGE_BYTES; i++) {
		if (p[i]) {
			return false;
		}
	}
	return true;
}

/* Session must be open; address already set. Erased UFM reads 0, so all-zero pages are skipped. */
int ufm_prog_locked(unsigned int page, const uint8_t *d16)
{
	static const uint8_t arg[3] = { 0x00, 0x00, 0x01 };
	int rc;

	if (ufm_zero16(d16)) {
		return 0;
	}
	rc = set_addr(page);
	if (!rc) {
		rc = xfer(OP_PROG_UFM, arg, d16, UFM_PAGE_BYTES, NULL, 0);
	}
	return rc ? rc : wait_idle("prog page", PROG_LIMIT_US, 0);
}

int ufm_erase_locked(void)
{
	const uint8_t arg[3] = { ERASE_UFM_ARG, 0, 0 };
	int rc = xfer(OP_ERASE, arg, NULL, 0, NULL, 0);

	rc = rc ? rc : wait_idle("erase ufm", ERASE_LIMIT_US, 200);
	s_erase_us = s_last_us;
	LOG_INF("erase ufm: %d after %u us", rc, s_erase_us);
	return rc;
}

int ufm_read(unsigned int first, unsigned int n, uint8_t *buf)
{
	int rc;

	if (first + n > UFM_PAGES) {
		return -EINVAL;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = ufm_begin();
	if (!rc) {
		rc = ufm_rd_locked(first, n, buf);
		ufm_end();
	}
	k_mutex_unlock(&ufm_lock);
	return rc;
}

#endif
