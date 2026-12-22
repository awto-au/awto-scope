#ifndef A2K_BOARD_FPGA_IMAGE_H
#define A2K_BOARD_FPGA_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Diag / CAN FPGA images are not in MCU flash and not held in RAM: the host streams one (SCPI :FPGA:IMAGe:*, shell `fpga img`)
 * straight into the FPGA SRAM, and the upload IS the open. BEGIN stops acquisition and starts the mode's open routine, which
 * owns the SPI1 bus until END; END checks length + CRC32 and the FPGA's DONE, then the open finishes. Any failure ends with
 * REFRESH back to the config-flash image. Without an upload the mode's open returns -ENOEXEC and the FPGA is untouched. */
enum { FPGA_IMG_DIAG = 1, FPGA_IMG_CAN = 2, FPGA_IMG_CFG = 3 };   /* CFG: written to config flash, not loaded (fpga_cfg_upload.h) */

#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE)
/* -EINVAL kind/len, -EFBIG len > CONFIG_AW2_FPGA_IMG_MAX, -EBUSY an upload or the mode is active. Only records the request. */
int fpga_img_begin(uint8_t kind, uint32_t len, uint32_t crc);
/* After the open routine was started: waits until it streams. -ETIMEDOUT cancels the request. */
int fpga_img_wait_stream(uint32_t timeout_ms);
/* -EPROTO no stream open, -ENOSPC more than begun, other: SPI error (the stream is aborted and the FPGA refreshed). */
int fpga_img_put(const uint8_t *d, size_t n);
/* -EMSGSIZE short, -EBADMSG CRC32 mismatch, -ETIMEDOUT/-EIO/-EBADMSG from the load; waits for the load to finish. */
int fpga_img_end(void);
/* true while the mode of this kind runs from a streamed image. */
bool fpga_img_info(uint8_t kind, uint32_t *len, uint32_t *crc);
#else
static inline bool fpga_img_info(uint8_t kind, uint32_t *len, uint32_t *crc) { return false; }
#endif

#endif
