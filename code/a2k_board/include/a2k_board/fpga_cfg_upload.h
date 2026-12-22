#ifndef A2K_BOARD_FPGA_CFG_UPLOAD_H
#define A2K_BOARD_FPGA_CFG_UPLOAD_H

#include <stddef.h>
#include <stdint.h>

/* Host write of the MachXO2 config flash (SCPI :FPGA:IMAGe:BEGin CFG, awto-2000#399). Pages are programmed as the
 * blocks arrive; END verifies the CRC32 read back from the flash before DONE is programmed. */
/* -EINVAL len != 2175 pages x 16 B; erases the CFG sector (UFM / Feature Row untouched); -EIO/-ETIMEDOUT erase failed. */
int fpga_cfg_up_begin(uint32_t len, uint32_t crc);
/* -EPROTO no upload open, -ENOSPC more than begun, -EIO program failed (upload closed). */
int fpga_cfg_up_put(const uint8_t *d, size_t n);
/* -EMSGSIZE short, -EBADMSG received CRC32 mismatch, -EILSEQ read-back CRC32 mismatch (DONE not programmed). */
int fpga_cfg_up_end(void);

#endif
