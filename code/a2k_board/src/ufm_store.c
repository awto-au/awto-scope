/* aw2 UFM append-only record log: header format, scan/index, save, compact.
 * Design and wear budget: awto-2000#248. */
#include "ufm_priv.h"

#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && defined(CONFIG_AW2_UFM)

LOG_MODULE_DECLARE(a2k_ufm);

#define SCAN_CHUNK      8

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

struct ufm_idx ufm_idx[UFM_ID_COUNT];
static uint16_t s_free;
static uint16_t s_records;
static uint32_t s_next_seq = 1;
static bool s_ready;
static bool s_armed;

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
		rc = ufm_prog_locked(page + k, pg);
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
		int rc = ufm_rd_locked(page + i, 1, got);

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
	if (!ufm_zero16(pg)) {
		s->last_end = page + 1;
	}
	if (s->in_rec) {
		size_t n = MIN(s->left, (size_t)UFM_PAGE_BYTES);

		s->crc = crc32_ieee_update(s->crc, pg, n);
		s->left -= n;
		if (s->left == 0) {
			s->in_rec = false;
			if (s->crc == s->h.pcrc) {
				struct ufm_idx *x = &ufm_idx[s->h.id];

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

static int scan_locked(void)
{
	struct scan s = { .last_end = 0 };
	uint8_t pg[SCAN_CHUNK * UFM_PAGE_BYTES];   /* shell stack is small */

	memset(ufm_idx, 0, sizeof(ufm_idx));
	s_records = 0;
	s_next_seq = 1;
	for (unsigned int p = 0; p < UFM_PAGES; p += SCAN_CHUNK) {
		unsigned int n = MIN((unsigned int)SCAN_CHUNK, UFM_PAGES - p);
		int rc = ufm_rd_locked(p, n, pg);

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
	int rc = ufm_begin();

	if (!rc) {
		rc = scan_locked();
		ufm_end();
	}
	s_ready = !rc;
	return rc;
}

int ufm_store_init(struct ufm_stats *st)
{
	k_mutex_lock(&ufm_lock, K_FOREVER);
	int rc = rescan();

	if (!rc && st) {
		st->free_page = s_free;
		st->records = s_records;
		st->next_seq = s_next_seq;
	}
	k_mutex_unlock(&ufm_lock);
	return rc;
}

int ufm_store_load(uint8_t id, uint8_t *buf, size_t cap, size_t *len)
{
	int rc = 0;

	if (id >= UFM_ID_COUNT) {
		return -EINVAL;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	if (!s_ready) {
		rc = rescan();
	}
	if (!rc && !ufm_idx[id].len) {
		rc = -ENOENT;
	}
	if (!rc && ufm_idx[id].len > cap) {
		rc = -ENOSPC;
	}
	if (!rc) {
		unsigned int np = rec_pages(ufm_idx[id].len) - 1;
		uint8_t pg[UFM_PAGE_BYTES];

		rc = ufm_begin();
		for (unsigned int i = 0; !rc && i < np; i++) {
			size_t off = (size_t)i * UFM_PAGE_BYTES;

			rc = ufm_rd_locked(ufm_idx[id].page + 1 + i, 1, pg);
			if (!rc) {
				memcpy(buf + off, pg, MIN(ufm_idx[id].len - off, (size_t)UFM_PAGE_BYTES));
			}
		}
		ufm_end();
		if (!rc) {
			*len = ufm_idx[id].len;
		}
	}
	k_mutex_unlock(&ufm_lock);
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

static int s_inject;   /* test hook: the next save returns this errno without writing (shell `ufm inject`) */

void ufm_store_inject(int err) { s_inject = err; }

int ufm_store_save(uint8_t id, const uint8_t *data, size_t len)
{
	int rc = 0;

	if (s_inject) {
		rc = s_inject;
		s_inject = 0;
		return rc;
	}

	if (id < 1 || id >= UFM_ID_COUNT || !len || len > UFM_MAX_BLOB) {
		return -EINVAL;
	}
	if (!s_armed) {
		return -EPERM;
	}
	k_mutex_lock(&ufm_lock, K_FOREVER);
	if (!s_ready) {
		rc = rescan();
	}
	if (!rc && s_free + rec_pages(len) > UFM_PAGES) {
		rc = -ENOSPC;
	}
	if (!rc) {
		unsigned int page = s_free;
		uint32_t seq = s_next_seq;

		rc = ufm_begin();
		if (!rc) {
			rc = write_rec_locked(page, id, seq, data, len);
			if (!rc) {
				rc = verify_rec_locked(page, id, seq, data, len);
			}
			ufm_end();
		}
		if (!rc) {
			ufm_idx[id] = (struct ufm_idx){ .seq = seq, .page = page, .len = len };
			s_free = page + rec_pages(len);
			s_next_seq = seq + 1;
			s_records++;
		} else {
			s_ready = false;   /* partial record possible: rescan before the next write */
		}
	}
	k_mutex_unlock(&ufm_lock);
	return rc;
}

int ufm_store_compact(const struct ufm_blob *live, size_t n)
{
	unsigned int pages = 0, i;
	int rc;

	if (!s_armed) {
		return -EPERM;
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
	k_mutex_lock(&ufm_lock, K_FOREVER);
	rc = s_ready ? 0 : rescan();   /* next_seq must be current */
	if (!rc) {
		rc = ufm_begin();
	}
	if (rc) {
		goto out;
	}
	rc = ufm_erase_locked();
	pages = 0;
	for (i = 0; !rc && i < n; i++) {
		rc = write_rec_locked(pages, live[i].id, s_next_seq + i, live[i].data, live[i].len);
		pages += rec_pages(live[i].len);
	}
	pages = 0;
	for (i = 0; !rc && i < n; i++) {
		rc = verify_rec_locked(pages, live[i].id, s_next_seq + i, live[i].data, live[i].len);
		pages += rec_pages(live[i].len);
	}
	ufm_end();
	s_ready = false;
	if (!rc) {
		rc = rescan();
	}
out:
	k_mutex_unlock(&ufm_lock);
	return rc;
}

#endif
