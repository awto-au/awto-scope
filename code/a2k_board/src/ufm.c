/* aw2 storage in the MachXO2 UFM: low-level SSPI page I/O + append-only record log.
 * Commands: Lattice FPGA-TN-02155 Table 9.3. Design and wear budget: awto-2000#248. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/ufm.h"

#define SSPI_NODE DT_NODELABEL(machxo2_sspi)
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
#define SCAN_CHUNK      8
#define CHUNK           16       /* pages per read command; the command returns one extra */

/* Erase: FPGA-TN-02163-2.9 Table 20.1 tErase(max), "recommended for time-outs", LCMXO2-1200:
 * 15000 ms. x 1.25. Typ-max UFM erase is 700 ms (an average). Expiry: log op + elapsed. */
#define ERASE_LIMIT_US  18750000U
/* Page program: 200 us per page (fpga.md, TN-02155 flow). 1.25 x. Expiry as above. */
#define PROG_LIMIT_US   250U
/* ISC_ENABLE_X settle: 5 us (TN-02155), polled 8 x ~1 us. Expiry: -ETIMEDOUT. */
#define ENABLE_POLLS    8

#define HDR_MAGIC 0xA52F
#define HDR_VER   1

struct hdr {
	uint16_t magic;
	uint8_t  ver;
	uint8_t  id;
	uint32_t seq;
	uint16_t len;
	uint32_t pcrc;   /* crc32 of payload */
	uint16_t hcrc;   /* crc16 of the 14 bytes above */
} __packed;
BUILD_ASSERT(sizeof(struct hdr) == UFM_PAGE_BYTES);

struct idx {
	uint32_t seq;
	uint16_t page;
	uint16_t len;
};

K_MUTEX_DEFINE(s_lock);
static uint8_t s_buf[(CHUNK + 1) * UFM_PAGE_BYTES];
static struct idx s_idx[UFM_ID_COUNT];
static uint16_t s_free = UFM_AW2_FIRST;
static uint16_t s_records;
static uint32_t s_next_seq = 1;
static bool s_ready;
static bool s_armed;
static const struct ufm_backup_ops *s_bk;

void ufm_set_backup(const struct ufm_backup_ops *ops)
{
	s_bk = ops;
}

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

	return spi_transceive_dt(&s_sspi, &txs, nr ? &rxs : NULL);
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

uint32_t ufm_last_erase_us(void)
{
	return s_erase_us;
}

/* Poll until BUSY clears; expiry or FAIL flag is an error. Sets s_last_us (elapsed). */
static int wait_idle(const char *what, uint32_t limit_us, uint32_t poll_us)
{
	uint32_t t0 = k_cycle_get_32(), st, us;

	for (;;) {
		int rc = status(&st);

		us = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
		s_last_us = us;
		if (rc) {
			return rc;
		}
		if (!(st & ST_BUSY)) {
			break;
		}
		if (us > limit_us) {
			LOG_ERR("%s: busy after %u us, limit %u us", what, us, limit_us);
			return -ETIMEDOUT;
		}
		if (poll_us) {
			k_usleep(poll_us);
		}
	}
	if (st & ST_FAIL) {
		LOG_ERR("%s: FAIL flag, status 0x%08x, %u us", what, st, us);
		return -EIO;
	}
	return 0;
}

static int begin(void)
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

static void end(void)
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
static int rd_locked(unsigned int first, unsigned int n, uint8_t *out)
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

static bool zero16(const uint8_t *p)
{
	for (int i = 0; i < UFM_PAGE_BYTES; i++) {
		if (p[i]) {
			return false;
		}
	}
	return true;
}

/* Session must be open; address already set. Erased UFM reads 0, so all-zero pages are skipped. */
static int prog_locked(unsigned int page, const uint8_t *d16)
{
	static const uint8_t arg[3] = { 0x00, 0x00, 0x01 };
	int rc;

	if (zero16(d16)) {
		return 0;
	}
	rc = set_addr(page);
	if (!rc) {
		rc = xfer(OP_PROG_UFM, arg, d16, UFM_PAGE_BYTES, NULL, 0);
	}
	return rc ? rc : wait_idle("prog page", PROG_LIMIT_US, 0);
}

static int erase_locked(void)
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
	k_mutex_lock(&s_lock, K_FOREVER);
	rc = begin();
	if (!rc) {
		rc = rd_locked(first, n, buf);
		end();
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

/* ---- record log ---- */

static unsigned int rec_pages(size_t len)
{
	return 1 + DIV_ROUND_UP(len, UFM_PAGE_BYTES);
}

static void make_hdr(struct hdr *h, uint8_t id, uint32_t seq, const uint8_t *d, size_t len)
{
	h->magic = HDR_MAGIC;
	h->ver = HDR_VER;
	h->id = id;
	h->seq = seq;
	h->len = len;
	h->pcrc = crc32_ieee(d, len);
	h->hcrc = crc16_ansi((const uint8_t *)h, sizeof(*h) - 2);
}

/* Page i of a record: 0 = header, 1.. = payload, zero padded. */
static void rec_page(const struct hdr *h, const uint8_t *d, size_t len, unsigned int i, uint8_t *out)
{
	if (i == 0) {
		memcpy(out, h, UFM_PAGE_BYTES);
		return;
	}
	size_t off = (size_t)(i - 1) * UFM_PAGE_BYTES;
	size_t n = len > off ? MIN(len - off, (size_t)UFM_PAGE_BYTES) : 0;

	memset(out, 0, UFM_PAGE_BYTES);
	memcpy(out, d + off, n);
}

/* Payload first, header last: a record without its header is invisible to the scan. */
static int write_rec_locked(unsigned int page, uint8_t id, uint32_t seq, const uint8_t *d, size_t len)
{
	struct hdr h;
	uint8_t pg[UFM_PAGE_BYTES];
	unsigned int np = rec_pages(len);

	make_hdr(&h, id, seq, d, len);
	for (unsigned int i = 1; i <= np; i++) {
		unsigned int k = i % np;   /* last iteration writes the header (i == np -> 0) */
		int rc;

		rec_page(&h, d, len, k, pg);
		rc = prog_locked(page + k, pg);
		if (rc) {
			return rc;
		}
	}
	return 0;
}

static int verify_rec_locked(unsigned int page, uint8_t id, uint32_t seq, const uint8_t *d, size_t len)
{
	struct hdr h;
	uint8_t got[UFM_PAGE_BYTES], want[UFM_PAGE_BYTES];
	unsigned int np = rec_pages(len);

	make_hdr(&h, id, seq, d, len);
	for (unsigned int i = 0; i < np; i++) {
		int rc = rd_locked(page + i, 1, got);

		rec_page(&h, d, len, i, want);
		if (rc) {
			return rc;
		}
		if (memcmp(got, want, UFM_PAGE_BYTES)) {
			LOG_ERR("verify: page %u mismatch", page + i);
			return -EIO;
		}
	}
	return 0;
}

/* Streaming scan state: one pass, no rewind. */
struct scan {
	bool in_rec;
	struct hdr h;
	uint32_t crc;
	size_t left;
	uint16_t rec_page;
	int last_end;      /* one past the last page that is non-zero or part of a valid record */
};

static void scan_page(struct scan *s, unsigned int page, const uint8_t *pg)
{
	if (!zero16(pg)) {
		s->last_end = page + 1;
	}
	if (s->in_rec) {
		size_t n = MIN(s->left, (size_t)UFM_PAGE_BYTES);

		s->crc = crc32_ieee_update(s->crc, pg, n);
		s->left -= n;
		if (s->left == 0) {
			s->in_rec = false;
			if (s->crc == s->h.pcrc) {
				struct idx *x = &s_idx[s->h.id];

				s_records++;
				s->last_end = MAX(s->last_end, (int)page + 1);
				if (!x->len || s->h.seq > x->seq) {
					x->seq = s->h.seq;
					x->page = s->rec_page;
					x->len = s->h.len;
				}
				if (s->h.seq >= s_next_seq) {
					s_next_seq = s->h.seq + 1;
				}
			}
		}
		return;
	}
	struct hdr h;

	memcpy(&h, pg, sizeof(h));
	if (h.magic == HDR_MAGIC && h.ver == HDR_VER && h.id < UFM_ID_COUNT && h.len >= 1 &&
	    h.len <= UFM_MAX_BLOB && h.hcrc == crc16_ansi(pg, sizeof(h) - 2) &&
	    page + rec_pages(h.len) <= UFM_PAGES) {
		s->h = h;
		s->in_rec = true;
		s->crc = 0;
		s->left = h.len;
		s->rec_page = page;
	}
}

static bool s_stock_blank;

/* Session open. Boot-time check only: reports, never restores. */
static int stock_blank_locked(void)
{
	uint8_t pg[SCAN_CHUNK * UFM_PAGE_BYTES];

	s_stock_blank = true;
	for (unsigned int p = 0; p < UFM_STOCK_PAGES; p += SCAN_CHUNK) {
		int rc = rd_locked(p, SCAN_CHUNK, pg);

		for (unsigned int i = 0; !rc && i < SCAN_CHUNK; i++) {
			if (!zero16(&pg[i * UFM_PAGE_BYTES])) {
				s_stock_blank = false;
			}
		}
		if (rc) {
			return rc;
		}
	}
	if (s_stock_blank && s_bk && s_bk->valid && s_bk->valid()) {
		LOG_WRN("stock cal pages are blank, MCU backup is valid: ufm restore-stock --yes");
	} else if (s_stock_blank) {
		LOG_WRN("stock cal pages are blank, no valid MCU backup");
	}
	return 0;
}

static int scan_locked(void)
{
	struct scan s = { .last_end = UFM_AW2_FIRST };
	uint8_t pg[SCAN_CHUNK * UFM_PAGE_BYTES];   /* shell stack is small */
	int src = stock_blank_locked();

	if (src) {
		return src;
	}

	memset(s_idx, 0, sizeof(s_idx));
	s_records = 0;
	s_next_seq = 1;
	for (unsigned int p = UFM_AW2_FIRST; p < UFM_PAGES; p += SCAN_CHUNK) {
		unsigned int n = MIN((unsigned int)SCAN_CHUNK, UFM_PAGES - p);
		int rc = rd_locked(p, n, pg);

		if (rc) {
			return rc;
		}
		for (unsigned int i = 0; i < n; i++) {
			scan_page(&s, p + i, &pg[i * UFM_PAGE_BYTES]);
		}
	}
	s_free = s.last_end;
	s_ready = true;
	return 0;
}

static int rescan(void)
{
	int rc = begin();

	if (!rc) {
		rc = scan_locked();
		end();
	}
	s_ready = !rc;
	return rc;
}

int ufm_store_init(struct ufm_stats *st)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = rescan();

	if (!rc && st) {
		st->free_page = s_free;
		st->records = s_records;
		st->next_seq = s_next_seq;
		st->stock_blank = s_stock_blank;
		st->backup_valid = s_bk && s_bk->valid && s_bk->valid();
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

int ufm_store_load(uint8_t id, uint8_t *buf, size_t cap, size_t *len)
{
	int rc = 0;

	if (id >= UFM_ID_COUNT) {
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	if (!s_ready) {
		rc = rescan();
	}
	if (!rc && !s_idx[id].len) {
		rc = -ENOENT;
	}
	if (!rc && s_idx[id].len > cap) {
		rc = -ENOSPC;
	}
	if (!rc) {
		unsigned int np = rec_pages(s_idx[id].len) - 1;
		uint8_t pg[UFM_PAGE_BYTES];

		rc = begin();
		for (unsigned int i = 0; !rc && i < np; i++) {
			size_t off = (size_t)i * UFM_PAGE_BYTES;

			rc = rd_locked(s_idx[id].page + 1 + i, 1, pg);
			if (!rc) {
				memcpy(buf + off, pg, MIN(s_idx[id].len - off, (size_t)UFM_PAGE_BYTES));
			}
		}
		end();
		if (!rc) {
			*len = s_idx[id].len;
		}
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

void ufm_arm_writes(bool on)
{
	s_armed = on;
}

bool ufm_writes_armed(void)
{
	return s_armed;
}

int ufm_store_save(uint8_t id, const uint8_t *data, size_t len)
{
	int rc = 0;

	if (id < 1 || id >= UFM_ID_COUNT || !len || len > UFM_MAX_BLOB) {
		return -EINVAL;
	}
	if (!s_armed) {
		return -EPERM;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	if (!s_ready) {
		rc = rescan();
	}
	if (!rc && s_free + rec_pages(len) > UFM_PAGES) {
		rc = -ENOSPC;
	}
	if (!rc) {
		unsigned int page = s_free;
		uint32_t seq = s_next_seq;

		rc = begin();
		if (!rc) {
			rc = write_rec_locked(page, id, seq, data, len);
			if (!rc) {
				rc = verify_rec_locked(page, id, seq, data, len);
			}
			end();
		}
		if (!rc) {
			s_idx[id] = (struct idx){ .seq = seq, .page = page, .len = len };
			s_free = page + rec_pages(len);
			s_next_seq = seq + 1;
			s_records++;
		} else {
			s_ready = false;   /* partial record possible: rescan before the next write */
		}
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

int ufm_store_compact(const struct ufm_blob *live, size_t n, uint8_t *scratch)
{
	unsigned int pages = UFM_AW2_FIRST, i;
	int rc;

	if (!s_armed) {
		return -EPERM;
	}
	if (!s_bk || !s_bk->save) {
		return -ENODEV;
	}
	for (i = 0; i < n; i++) {
		if (live[i].id < 1 || live[i].id >= UFM_ID_COUNT || !live[i].len || live[i].len > UFM_MAX_BLOB) {
			return -EINVAL;
		}
		pages += rec_pages(live[i].len);
	}
	if (pages > UFM_PAGES) {
		return -ENOSPC;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	rc = s_ready ? 0 : rescan();   /* next_seq must be current */
	if (!rc) {
		rc = begin();
	}
	if (rc) {
		goto out;
	}
	rc = rd_locked(0, UFM_STOCK_PAGES, scratch);
	/* A blank image must not overwrite a good backup. */
	for (i = 0; !rc && i < UFM_STOCK_PAGES && zero16(&scratch[i * UFM_PAGE_BYTES]); i++) {
	}
	if (!rc && i < UFM_STOCK_PAGES) {
		rc = s_bk->save(scratch);
		if (rc) {
			LOG_ERR("stock backup to MCU flash failed (%d): UFM not erased", rc);
		}
	}
	if (!rc) {
		rc = erase_locked();
	}
	for (i = 0; !rc && i < UFM_STOCK_PAGES; i++) {
		rc = prog_locked(i, &scratch[i * UFM_PAGE_BYTES]);
	}
	pages = UFM_AW2_FIRST;
	for (i = 0; !rc && i < n; i++) {
		rc = write_rec_locked(pages, live[i].id, s_next_seq + i, live[i].data, live[i].len);
		pages += rec_pages(live[i].len);
	}
	/* verify stock image, then every record */
	for (i = 0; !rc && i < UFM_STOCK_PAGES; i++) {
		uint8_t got[UFM_PAGE_BYTES];

		rc = rd_locked(i, 1, got);
		if (!rc && memcmp(got, &scratch[i * UFM_PAGE_BYTES], UFM_PAGE_BYTES)) {
			LOG_ERR("verify: stock page %u mismatch", i);
			rc = -EIO;
		}
	}
	pages = UFM_AW2_FIRST;
	for (i = 0; !rc && i < n; i++) {
		rc = verify_rec_locked(pages, live[i].id, s_next_seq + i, live[i].data, live[i].len);
		pages += rec_pages(live[i].len);
	}
	end();
	s_ready = false;
	if (!rc) {
		rc = rescan();
	}
out:
	k_mutex_unlock(&s_lock);
	return rc;
}

int ufm_restore_stock(uint8_t *scratch)
{
	int rc;

	if (!s_armed) {
		return -EPERM;
	}
	if (!s_bk || !s_bk->load) {
		return -ENODEV;
	}
	rc = s_bk->load(scratch);
	if (rc) {
		return rc;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	rc = begin();
	if (!rc) {
		rc = stock_blank_locked();
		if (!rc && !s_stock_blank) {
			rc = -EEXIST;
		}
		for (unsigned int i = 0; !rc && i < UFM_STOCK_PAGES; i++) {
			rc = prog_locked(i, &scratch[i * UFM_PAGE_BYTES]);
		}
		for (unsigned int i = 0; !rc && i < UFM_STOCK_PAGES; i++) {
			uint8_t got[UFM_PAGE_BYTES];

			rc = rd_locked(i, 1, got);
			if (!rc && memcmp(got, &scratch[i * UFM_PAGE_BYTES], UFM_PAGE_BYTES)) {
				LOG_ERR("verify: stock page %u mismatch", i);
				rc = -EIO;
			}
		}
		end();
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

#ifdef CONFIG_AW2_UFM_SHELL
#include <zephyr/shell/shell.h>
#include <stdlib.h>

static uint8_t s_stock[UFM_STOCK_BYTES];

static void hexline(const struct shell *sh, const char *tag, unsigned int p, const uint8_t *d, size_t n)
{
	char hex[UFM_PAGE_BYTES * 2 + 1];

	for (size_t k = 0; k < n; k++) {
		snprintf(&hex[k * 2], 3, "%02x", d[k]);
	}
	shell_print(sh, "%s%04u: %s", tag, p, hex);
}

static bool yes(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[argc - 1], "--yes")) {
		return true;
	}
	shell_error(sh, "refused: this erases/programs the UFM; add --yes");
	return false;
}

static int cmd_read(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t p, n = 1;
	uint8_t pg[UFM_PAGE_BYTES];

	/* page = hex (0x optional), n = decimal */
	if (!a2k_parse_hex(argv[1], UFM_PAGES, &p) || (argc > 2 && !a2k_parse_num(argv[2], UFM_PAGES, &n))) {
		shell_error(sh, "ufm read: <page hex 0..%x> [n dec]", UFM_PAGES);
		return -EINVAL;
	}

	if (!n || p + n > UFM_PAGES) {
		shell_error(sh, "page %u + %u out of range (%d pages)", p, n, UFM_PAGES);
		return -EINVAL;
	}
	for (unsigned int i = 0; i < n; i++) {
		int rc = ufm_read(p + i, 1, pg);

		if (rc) {
			shell_error(sh, "ufm: read error %d at page %u", rc, p + i);
			return rc;
		}
		hexline(sh, "p", p + i, pg, UFM_PAGE_BYTES);
	}
	return 0;
}

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	struct ufm_stats st;
	int rc = ufm_store_init(&st);

	if (rc) {
		shell_error(sh, "ufm: scan error %d", rc);
		return rc;
	}
	shell_print(sh, "stock pages 0..47: %s, MCU backup: %s", st.stock_blank ? "BLANK" : "present",
		    st.backup_valid ? "valid" : "none/invalid");
	shell_print(sh, "region p%d..p%d, free from p%u (%u pages left), %u records, next seq %u",
		    UFM_AW2_FIRST, UFM_PAGES - 1, st.free_page, UFM_PAGES - st.free_page,
		    st.records, st.next_seq);
	for (int id = 1; id < UFM_ID_COUNT; id++) {
		if (s_idx[id].len) {
			shell_print(sh, "  id %d: seq %u page %u len %u", id, s_idx[id].seq,
				    s_idx[id].page, s_idx[id].len);
		}
	}
	return 0;
}

static int cmd_load(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t *b = s_stock;   /* shared scratch; keeps the shell stack small */
	size_t len;
	int rc = ufm_store_load(strtoul(argv[1], NULL, 0), b, UFM_MAX_BLOB, &len);

	if (rc) {
		shell_error(sh, "ufm: load error %d", rc);
		return rc;
	}
	for (size_t o = 0; o < len; o += UFM_PAGE_BYTES) {
		hexline(sh, "o", o, &b[o], MIN(len - o, (size_t)UFM_PAGE_BYTES));
	}
	return 0;
}

/* Test record: 32 B counter pattern, id UFM_ID_TEST. Appends only; no erase. */
static int cmd_save_test(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t w[32], r[32];
	size_t len;
	uint32_t t0;
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	for (int i = 0; i < 32; i++) {
		w[i] = (uint8_t)(i * 7 + k_cycle_get_32());
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	t0 = k_cycle_get_32();
	rc = ufm_store_save(UFM_ID_TEST, w, sizeof(w));
	t0 = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
	ufm_arm_writes(was);
	if (!rc) {
		rc = ufm_store_load(UFM_ID_TEST, r, sizeof(r), &len);
	}
	if (!rc && (len != sizeof(w) || memcmp(r, w, sizeof(w)))) {
		rc = -EIO;
	}
	shell_print(sh, "ufm save-test: %s (%d), %u us for save + verify", rc ? "FAIL" : "ok", rc, t0);
	return rc;
}

/* Erases the whole UFM including the stock image, then restores it from RAM. */
static int cmd_compact_test(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t w[32];
	struct ufm_blob live = { .id = UFM_ID_TEST, .data = w, .len = sizeof(w) };
	size_t len;
	uint32_t t0;
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	rc = ufm_store_load(UFM_ID_TEST, w, sizeof(w), &len);
	if (rc || len != sizeof(w)) {
		shell_error(sh, "ufm: run save-test first (load %d)", rc);
		return rc ? rc : -EINVAL;
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	t0 = k_cycle_get_32();
	rc = ufm_store_compact(&live, 1, s_stock);
	t0 = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
	ufm_arm_writes(was);
	shell_print(sh, "ufm compact-test: %s (%d), erase %u us, %u us total", rc ? "FAIL" : "ok", rc,
		    ufm_last_erase_us(), t0);
	return rc;
}

static int cmd_restore_stock(const struct shell *sh, size_t argc, char **argv)
{
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	rc = ufm_restore_stock(s_stock);
	ufm_arm_writes(was);
	shell_print(sh, "ufm restore-stock: %s (%d)", rc ? "FAIL" : "ok", rc);
	return rc;
}

uint8_t *ufm_shell_scratch(void)
{
	return s_stock;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_ufm,
	SHELL_CMD_ARG(read, NULL, "read <page hex> [n dec]: hex pages (read-only)", cmd_read, 2, 1),
	SHELL_CMD(info, NULL, "scan the aw2 region (read-only)", cmd_info),
	SHELL_CMD_ARG(load, NULL, "load <id>: latest blob (read-only)", cmd_load, 2, 0),
	SHELL_CMD_ARG(save-test, NULL, "save-test --yes: append a 32 B record (programs UFM)",
		      cmd_save_test, 2, 0),
	SHELL_CMD_ARG(compact-test, NULL, "compact-test --yes: ERASE whole UFM, restore stock + test",
		      cmd_compact_test, 2, 0),
	SHELL_CMD_ARG(restore-stock, NULL,
		      "restore-stock --yes: MCU backup -> blank UFM stock pages (programs UFM)",
		      cmd_restore_stock, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(ufm, &sub_ufm, "MachXO2 UFM storage (aw2 region p64..)", NULL);
#endif /* CONFIG_AW2_UFM_SHELL */

#endif
