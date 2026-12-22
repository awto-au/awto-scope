#ifndef A2K_BOARD_FPGA_IMAGE_H
#define A2K_BOARD_FPGA_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Diag / CAN FPGA images are not in MCU flash: the host uploads one (SCPI :FPGA:IMAGe:*, shell `fpga img`)
 * into a RAM buffer; Menu > Diag / CAN and :CAN:OPEN load it into FPGA SRAM. One image at a time, the last upload wins.
 * Without a matching image the enter functions return -ENOEXEC and the FPGA is untouched. */
enum { FPGA_IMG_DIAG = 1, FPGA_IMG_CAN = 2, FPGA_IMG_CFG = 3 };   /* CFG: written to config flash, not held (fpga_cfg_upload.h) */

#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE)
/* -EINVAL kind/len, -EFBIG len > CONFIG_AW2_FPGA_IMG_BUF; drops the previous image. */
int fpga_img_begin(uint8_t kind, uint32_t len, uint32_t crc);
/* -EPROTO no upload open, -ENOSPC more than begun. */
int fpga_img_put(const uint8_t *d, size_t n);
/* -EMSGSIZE short, -EBADMSG CRC32 mismatch. */
int fpga_img_end(void);
/* true when a complete image of this kind is held. */
bool fpga_img_info(uint8_t kind, uint32_t *len, uint32_t *crc);
#else
static inline bool fpga_img_info(uint8_t kind, uint32_t *len, uint32_t *crc) { return false; }
#endif

#endif
