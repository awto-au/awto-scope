/* Private to fpga.c / fpga_frame.c / fpga_afe.c / fpga_shell.c. Public API: a2k_board/fpga.h. */
#ifndef FPGA_PRIV_H
#define FPGA_PRIV_H

#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include "a2k_board/fpga.h"

/* SPI-v2 frame: CS low, CMD, ADDR_HI, ADDR_LO, payload, CS high (docs/hantek/fpga-spi-v2.md) */
#define CMD_WRITE 0x02u
#define CMD_READ  0x03u
#define HDR_LEN   3u

/* EFB runtime link (USERCODE 0x41573247): SDBRE inserts FF dummies and a 00 marker before the
 * first read byte. Dummy bound 12 bytes (benched marker lag 1..2 bytes). */
#define EFB_MAX_DUMMY 12u

extern const struct spi_dt_spec fpga_spi;
extern uint8_t fpga_tx[HDR_LEN + EFB_MAX_DUMMY + FPGA_MAX_BURST];
extern uint8_t fpga_rx[HDR_LEN + EFB_MAX_DUMMY + FPGA_MAX_BURST];
extern bool fpga_efb;
uint8_t fpga_last_status(void);
void fpga_cfg_reset(void);   /* config-register copy back to the gateware's reset values */
extern struct k_mutex fpga_lock;   /* guards fpga_tx / fpga_rx and the SPI transaction */

#endif
