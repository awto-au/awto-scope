#ifndef A2K_BOARD_STOCK_FPGA_H
#define A2K_BOARD_STOCK_FPGA_H

#include <stdbool.h>
#include <stdint.h>

/* Hantek V07 design REG 05 ident; id[6] = bitstream version (awto-2000#237). */
int stock_fpga_ident(uint8_t id[8]);

/* REG 00 bit6 = AWG board fitted (stock fw_awg_present_check); -1 = no answer (0xFF). */
int stock_fpga_awg_present(void);

/* Last value written to a tracked register (LE bytes packed); false = not written since boot. */
bool stock_fpga_shadow(uint8_t reg, uint32_t *v);
/* Last CTRL 07 arm byte, -1 = none. */
int stock_fpga_arm(void);
/* Last front-end write with a relay coil bit for channel 0/1 (0 = none): it names the V/div step. */
int stock_fpga_afe_coil(unsigned int ch);

/* Relay write for ch 1|2: cfg (coil bits pulse), 50 ms, cfg & 0xf6, 50 ms. Blocks ~100 ms. */
int stock_fpga_afe_write(unsigned int ch, uint8_t cfg);

struct stock_live {
	uint8_t  status;   /* REG 00 */
	uint16_t reg01;    /* trigger address */
	uint16_t reg03;    /* end address */
};
/* Read REG 00/01/03; -EBUSY if a shell command holds the bus. */
int stock_fpga_live(struct stock_live *l);

#endif /* A2K_BOARD_STOCK_FPGA_H */
