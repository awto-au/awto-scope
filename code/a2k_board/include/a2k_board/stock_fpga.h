#ifndef A2K_BOARD_STOCK_FPGA_H
#define A2K_BOARD_STOCK_FPGA_H

#include <stdint.h>

/* Hantek V07 design REG 05 ident; id[6] = bitstream version (awto-2000#237). */
int stock_fpga_ident(uint8_t id[8]);

/* REG 00 bit6 = AWG board fitted (stock fw_awg_present_check); -1 = no answer (0xFF). */
int stock_fpga_awg_present(void);

#endif /* A2K_BOARD_STOCK_FPGA_H */
