#ifndef A2K_BOARD_STOCK_FPGA_H
#define A2K_BOARD_STOCK_FPGA_H

#include <stdint.h>

/* Hantek V07 design REG 05 ident; id[6] = bitstream version (awto-2000#237). */
int stock_fpga_ident(uint8_t id[8]);

#endif /* A2K_BOARD_STOCK_FPGA_H */
