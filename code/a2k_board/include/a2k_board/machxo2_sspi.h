#ifndef A2K_BOARD_MACHXO2_SSPI_H
#define A2K_BOARD_MACHXO2_SSPI_H

#include <stddef.h>
#include <stdint.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* MachXO2 SSPI configuration port: the one owner of the transfer code (TN-02155 Table 9.3).
 * Users: unit_id.c (UFM serial), machxo2_load.c (SRAM loader), the `sspi` shell. */

#define MX2_OP_IDCODE     0xE0
#define MX2_OP_USERCODE   0xC0
#define MX2_OP_TRACEID    0x19
#define MX2_OP_ENABLE_X   0x74   /* transparent: user design keeps running */
#define MX2_OP_CHECK_BUSY 0xF0
#define MX2_OP_READ_STATUS 0x3C
#define MX2_OP_INIT_UFM   0x47
#define MX2_OP_READ_UFM   0xCA
#define MX2_OP_DISABLE    0x26
#define MX2_OP_NOOP       0xFF

#define MX2_USERCODE_AW2G 0x41573247U   /* aw2 scope image with the EFB runtime link */

#define MX2_ST_READ_EN BIT(11)   /* 0 = read-protected (security bit or password) */

/* The one SSPI owner (recursive): held for a whole session, ISC_ENABLE_X .. ISC_DISABLE, and around REFRESH / SRAM load. */
extern struct k_mutex mx2_sspi_lock;

/* One CS-framed transaction: ncmd command bytes (opcode + operands), then n bytes read. */
int mx2_sspi_xfer(const uint8_t *cmd, size_t ncmd, uint8_t *rd, size_t n);
/* Command with a 4-byte big-endian reply. */
int mx2_sspi_read32(const uint8_t *cmd, size_t ncmd, uint32_t *v);
/* mx2_sspi_read32 of { op, 0, 0, 0 }. */
int mx2_sspi_op32(uint8_t op, uint32_t *v);
/* ISC_ENABLE_X (transparent) then poll BUSY. -ETIMEDOUT if still busy; caller logs. */
int mx2_sspi_enable_x(void);
/* ISC_DISABLE + NOOP. */
void mx2_sspi_disable(void);
/* SPI device of the port, for transfers that need their own framing (SRAM burst). */
const struct spi_dt_spec *mx2_sspi_spec(void);

#endif
