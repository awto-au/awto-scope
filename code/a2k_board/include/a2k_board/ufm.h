#ifndef A2K_BOARD_UFM_H
#define A2K_BOARD_UFM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * aw2 config + calibration store: the whole MachXO2 UFM (awto-2000#246, #248, #336).
 * Layout, wear and power-fail design: awto-2000#248. Command set: Lattice FPGA-TN-02155.
 * Region is an append-only log of page-aligned records; one erase per full log.
 */

#define UFM_PAGE_BYTES   16
#define UFM_PAGES        511                     /* LCMXO2-1200, TN-02155 Table 9.1 */
#define UFM_MAX_BLOB     512

enum ufm_id {
	UFM_ID_CAL_SCOPE = 1,
	UFM_ID_CAL_AWG   = 2,
	UFM_ID_CAL_DMM   = 3,
	UFM_ID_SETTINGS  = 4,
	UFM_ID_SERIAL    = 5,   /* Hantek serial text, no NUL (awto-2000#253) */
	UFM_ID_USB_MODE  = 6,   /* USB mode byte: 0 SCPI + shell, 1 Hantek (awto-2000#375) */
	UFM_ID_SETUPS    = 7,   /* *SAV setups blob (scope_store.c) */
	UFM_ID_TEST      = 8,   /* shell save-test only */
	UFM_ID_COUNT     = 9,
};

struct ufm_blob {
	uint8_t        id;
	const uint8_t *data;
	size_t         len;
};

struct ufm_stats {
	uint16_t free_page;     /* first page an append would use */
	uint16_t records;       /* valid records, all ids, all generations */
	uint32_t next_seq;
};

/* Elapsed us of the last erase (or last busy wait), for measuring. */
uint32_t ufm_last_erase_us(void);

/* Page-program busy time maxima since boot, us: lo = last BUSY poll start, hi = idle poll end. */
void ufm_prog_stats(uint32_t *lo_max, uint32_t *hi_max, uint32_t *n);

/* Read-only: pages [first, first+n) of the whole UFM into buf (n * 16 B). */
int ufm_read(unsigned int first, unsigned int n, uint8_t *buf);

/* Read-only: scan the log and rebuild the index. Safe on boot. */
int ufm_store_init(struct ufm_stats *st);

/* Read-only: latest valid blob for id. -ENOENT if none, -ENOSPC if cap < stored len. */
int ufm_store_load(uint8_t id, uint8_t *buf, size_t cap, size_t *len);

/* Writes are refused (-EPERM) until armed. Never arm on boot. */
void ufm_arm_writes(bool on);
bool ufm_writes_armed(void);

/* Test hook: the next ufm_store_save returns -err without writing (0 = off). */
void ufm_store_inject(int err);

/* Append one record, no erase. -ENOSPC when the log is full: caller decides to compact. */
int ufm_store_save(uint8_t id, const uint8_t *data, size_t len);

/*
 * Erases the whole UFM, then writes the live blobs fresh from page 0 and verifies them.
 * live must be the caller's current copy of every id. Power loss between erase and verify loses
 * all stored data (defaults apply on the next boot).
 */
int ufm_store_compact(const struct ufm_blob *live, size_t n);

#endif /* A2K_BOARD_UFM_H */
