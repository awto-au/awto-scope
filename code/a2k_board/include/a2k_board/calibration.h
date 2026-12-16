#ifndef A2K_BOARD_CALIBRATION_H
#define A2K_BOARD_CALIBRATION_H

#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <zephyr/sys/util.h>
#include "a2k_board/drv.h"

/*
 * Hantek 2D82 calibration data structures — reversed from vendor firmware.
 *
 * Vendor storage: 0x2f8-byte image in the MachXO2 UFM (fw_fpga_write_config /
 * fw_fpga_config_restore). APM32F103VET6 flash holds fallback copies used when a UFM flag != 1:
 *   scope DAC cal 0x1f8 B: 0x0806F000 (g_scope_flash_start)
 *   volt cal 0xec B:       0x08059800 (g_volt_cali_flash_start), read-only
 *   DMM factors 0x10 B:    0x0806A000, read-only
 * Layout doc: docs/hantek/firmware-calibration.md.
 *
 * Sources: fw_calibrate, fw_fpga_write_config, fw_fpga_config_restore,
 *          fw_cali_volt_data_dump, USB calibration protocol (ghidra issue #37).
 */

#define CALI_STEPS    10   /* V/div steps per channel per pass */
#define CALI_PASSES    2   /* mode: 0=single-channel, 1=dual   */
#define CALI_CHANNELS  2   /* 0=CH1, 1=CH2                     */

/* ── scope_cali_block_t ─────────────────────────────────────────────────────
 * 0x2f8 bytes total.  UFM image; sub-blocks written by fw_fpga_write_config(sel).
 * Valid when scope_cali_valid == 1 and volt_cali_valid == 1.
 *
 * Array access formula: field[mode][ch][step]
 *   byte offset = mode*0x50 + ch*0x28 + step*4
 */
typedef struct {
	/* Calibration DAC values from fw_calibrate (FPGA offset DAC binary search). */
	uint32_t cali_zero[CALI_PASSES][CALI_CHANNELS][CALI_STEPS]; /* +0x000  target=0   ADC */
	uint32_t cali_pos [CALI_PASSES][CALI_CHANNELS][CALI_STEPS]; /* +0x0a0  target=+100 ADC */
	uint32_t cali_neg [CALI_PASSES][CALI_CHANNELS][CALI_STEPS]; /* +0x140  target=-100 ADC */

	/* Final zero-reference ADC measurement results. */
	int32_t  ch1_zero_meas; /* +0x1e0 */
	int32_t  ch2_zero_meas; /* +0x1e4 */
	uint8_t  _pad0[0x10];   /* +0x1e8  interleave phase/delta fields, see firmware-calibration.md */

	/*
	 * Voltage calibration float table (0xe8 bytes, i.e. 58 float32s).
	 * The inner layout [ch][type][step] has not been fully decoded — 58/4
	 * does not factor into a clean 3-D shape with CALI_CHANNELS=2, CALI_STEPS=10.
	 * Stored as raw bytes until the full inner structure is confirmed.
	 */
	uint32_t volt_cali_header;   /* +0x1f8 */
	uint8_t  volt_cali[0xe8];    /* +0x1fc  58 float32s, layout TBD */

	/* Manufacturer-specific calibration block. */
	uint8_t  misc_cali[0x10];    /* +0x2e4 */

	/* Validity flags: 0=invalid, 1=valid. */
	uint8_t  volt_cali_valid;    /* +0x2f4  g_cali_otherflag */
	uint8_t  scope_cali_valid;   /* +0x2f5  g_cali_zeroflag  */
	uint8_t  misc_cali_valid;    /* +0x2f6  g_cali_htxflag   */
	uint8_t  _pad1;              /* +0x2f7 */
} scope_cali_block_t;

BUILD_ASSERT(sizeof(scope_cali_block_t) == 0x2f8,
	"scope_cali_block_t size mismatch — check struct offsets against ghidra RE");

/* ── cali_ram_buf_t ──────────────────────────────────────────────────────────
 * 0x130 bytes.  RAM + STM32 flash 0x0805C800.  g_cali_ram_buf @ DAT_08016b90.
 * 7-slot label table (not ADC gain/offset data); written by USB cal cmd 0x0c
 * (fw_cali_save_to_flash).
 *
 * Name table (7 slots), slot n layout:
 *   type_flag @ [+2+n]
 *   x_offset  @ [+10+n*2]
 *   name_str  @ [+0x18+n*0x28]
 */
typedef struct {
	uint8_t  valid;              /* +0x00: 0x01 = valid cal present */
	uint8_t  dirty;              /* +0x01: set before flash write   */
	uint8_t  _reserved[2];
	uint8_t  name_table[0x130 - 4];
} cali_ram_buf_t;

BUILD_ASSERT(sizeof(cali_ram_buf_t) == 0x130,
	"cali_ram_buf_t size mismatch");

/* ── cali_table_t ─────────────────────────────────────────────────────────
 * 0x1e0 bytes RAM.  g_cali_table @ DAT_08032f7c = the offset-DAC table at
 * g_scope_cali_block+0 (SRAM 0x2000BF78).  Written by USB cmd[2]=3, cmd[3]=0, cmd=0x0b.
 * 3 reference codes (zero/+100/-100) × 2 modes × 2 channels × 10 steps × int32_t.
 * The CALI_BAND_* names are the 6 USB sub-command regions, not frequency bands:
 * region = ref_base + mode*0x50.
 *
 * Byte access: g_cali_table[region_offset + ch*0x28 + step*4]
 */
#define CALI_BAND_DC_1X   0x000
#define CALI_BAND_DC_10X  0x050
#define CALI_BAND_AC_LOW  0x0a0
#define CALI_BAND_AC_MID  0x0f0
#define CALI_BAND_AC_HI1  0x140
#define CALI_BAND_AC_HI2  0x190

typedef int32_t cali_table_t[6][CALI_CHANNELS][CALI_STEPS];

BUILD_ASSERT(sizeof(cali_table_t) == 0x1e0,
	"cali_table_t size mismatch");

/* ── Boot sequence ──────────────────────────────────────────────────────────
 * 1. fw_fpga_config_restore: read the UFM image into the three SRAM sub-blocks.
 * 2. Per flag (+0x2f4/5/6) != 1: load that sub-block from the STM32-flash copy.
 * 3. Position apply (fw_scope_ch1_voffset_apply) interpolates the DAC codes to REG 0x0a/0x0c.
 * 4. Volt-cal byte +0 != 1: gains default to 1.0.
 */

/* NVS holds only the stock-image backup for the UFM (ufm_set_backup); aw2 cal is in persist.h. */

/* ── API ────────────────────────────────────────────────────────────────── */

int              calibration_init(void);
const a2k_drv_t *calibration_status(void);

/* Small settings in the same NVS (ids below 0x20; 0x20+ is the stock image backup).
 * 0x10: USB personality, 1 byte, see usbd_dev.h. */
#define CALIBRATION_KV_USB_MODE 0x10
#if defined(CONFIG_AW2_CALIBRATION)
int calibration_kv_get(uint16_t id, void *buf, size_t len);   /* 0, -ENOENT or -ENODEV */
int calibration_kv_set(uint16_t id, const void *buf, size_t len);
#else
static inline int calibration_kv_get(uint16_t id, void *buf, size_t len) { (void)id; (void)buf; (void)len; return -ENODEV; }
static inline int calibration_kv_set(uint16_t id, const void *buf, size_t len) { (void)id; (void)buf; (void)len; return -ENODEV; }
#endif

#endif /* A2K_BOARD_CALIBRATION_H */
