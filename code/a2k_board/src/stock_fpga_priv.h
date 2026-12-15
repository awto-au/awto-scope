/* Private to stock_fpga.c / stock_fpga_shell.c. Public API: a2k_board/stock_fpga.h. */
#ifndef STOCK_FPGA_PRIV_H
#define STOCK_FPGA_PRIV_H

#include <zephyr/kernel.h>
#include <stddef.h>
#include <stdint.h>

#define ST_WRITE   0xa8
#define ST_CTRL    0xc8
#define ST_READ    0xa0
#define ST_BURST   0xa4
#define ST_AWG     0x50

#define RING_LEN   0x1800   /* stock capture ring, bytes */
#define MAX_RX     1024     /* one burst read per shell command */
#define AWG_PTS    512      /* stock fw_awg_build_table: 512 x BE int16, negated */

#define ST_DONE    BIT(1)   /* REG 00: 1 = capture done / data ready; 0xFF = no answer */

/* Stock fw_fpga_ch1_frontend: coil write, 50 ms, held write, 50 ms (fw_delay_ms(0x32)). */
#define RELAY_MS   50

extern struct k_mutex sfpga_lock;
extern uint8_t sfpga_rx[MAX_RX];
extern uint8_t sfpga_dummy_val;
extern int16_t sfpga_arm_val;   /* last CTRL 07 byte */
extern uint32_t sfpga_reads, sfpga_retries, sfpga_noanswer;

/* Call with sfpga_lock held. */
int sfpga_xfer(const uint8_t *hdr, size_t hlen, size_t n);
int sfpga_write(uint8_t reg, const uint8_t *d, size_t n);
int sfpga_read(uint8_t reg, size_t n);
size_t sfpga_read_len(uint8_t reg);
int sfpga_status(uint8_t *st);

#endif
