#ifndef A2K_BOARD_UFM_H
#define A2K_BOARD_UFM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * aw2 storage in the free part of the MachXO2 UFM (awto-2000#246, #248).
 * Layout, wear and power-fail design: awto-2000#248. Command set: Lattice FPGA-TN-02155.
 * Region is an append-only log of page-aligned records; one erase per full log.
 */

#define UFM_PAGE_BYTES   16
#define UFM_PAGES        511                     /* LCMXO2-1200, TN-02155 Table 9.1 */
#define UFM_STOCK_PAGES  48                      /* stock cal image, never modified by aw2 */
#define UFM_STOCK_BYTES  (UFM_STOCK_PAGES * UFM_PAGE_BYTES)
#define UFM_AW2_FIRST    64                      /* pages 48..63 stay as a guard gap */
#define UFM_AW2_PAGES    (UFM_PAGES - UFM_AW2_FIRST)
#define UFM_MAX_BLOB     512

enum ufm_id {
	UFM_ID_CAL_SCOPE = 1,
	UFM_ID_CAL_AWG   = 2,
	UFM_ID_CAL_DMM   = 3,
	UFM_ID_SETTINGS  = 4,
	UFM_ID_TEST      = 7,   /* shell save-test only */
	UFM_ID_COUNT     = 8,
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
	bool     stock_blank;   /* UFM pages 0..47 all zero */
	bool     backup_valid;  /* MCU-flash copy of the stock image passes its crc */
};

/* MCU-flash copy of the stock image (768 B); registered by the app, e.g. calibration.c on NVS. */
struct ufm_backup_ops {
	int  (*save)(const uint8_t *img);   /* write + read-back verify */
	int  (*load)(uint8_t *img);         /* -ENOENT if absent or crc bad */
	bool (*valid)(void);
};
void ufm_set_backup(const struct ufm_backup_ops *ops);

/* Elapsed us of the last erase (or last busy wait), for measuring. */
uint32_t ufm_last_erase_us(void);

/* Read-only: pages [first, first+n) of the whole UFM into buf (n * 16 B). */
int ufm_read(unsigned int first, unsigned int n, uint8_t *buf);

/* Read-only: scan the aw2 region and rebuild the index. Safe on boot. */
int ufm_store_init(struct ufm_stats *st);

/* Read-only: latest valid blob for id. -ENOENT if none, -ENOSPC if cap < stored len. */
int ufm_store_load(uint8_t id, uint8_t *buf, size_t cap, size_t *len);

/* Writes are refused (-EPERM) until armed. Never arm on boot. */
void ufm_arm_writes(bool on);
bool ufm_writes_armed(void);

/* Shell builds: the 768 B scratch the ufm shell owns, for other shell commands that compact. */
uint8_t *ufm_shell_scratch(void);

/* Append one record, no erase. -ENOSPC when the log is full: caller decides to compact. */
int ufm_store_save(uint8_t id, const uint8_t *data, size_t len);

/*
 * Copy the MCU backup back into a blank stock region (no erase). -EEXIST if pages 0..47
 * are not blank, -ENOENT if no valid backup. scratch must hold UFM_STOCK_BYTES.
 */
int ufm_restore_stock(uint8_t *scratch);

/*
 * Saves the stock image to the MCU backup first (-ENODEV if none registered), then erases the
 * whole UFM, restore the stock image from scratch, write the live blobs fresh.
 * scratch must hold UFM_STOCK_BYTES; live must be the caller's current copy of every id.
 * Power loss between erase and verify loses stock cal and all aw2 data.
 */
int ufm_store_compact(const struct ufm_blob *live, size_t n, uint8_t *scratch);

#endif /* A2K_BOARD_UFM_H */
