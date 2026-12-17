/* Private to stock_fpga.c / stock_fpga_shell.c. Public API: a2k_board/stock_fpga.h. */
#ifndef STOCK_FPGA_PRIV_H
#define STOCK_FPGA_PRIV_H

#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "a2k_board/stock_fpga.h"

#define ST_WRITE   0xa8
#define ST_CTRL    0xc8
#define ST_READ    0xa0
#define ST_BURST   0xa4
#define ST_AWG     0x50

#define RING_LEN   0x1800   /* stock capture ring, bytes */
#define MAX_RX     512      /* one capture burst = 2 x 256 samples; shell reads clamp to it */
BUILD_ASSERT(MAX_RX >= 2 * 256, "capture burst must fit");
#define AWG_PTS    512      /* stock fw_awg_build_table: 512 x BE int16, negated */

#define ST_TRIGD   BIT(0)   /* REG 00: 1 = a trigger event ended the capture (not the AUTO timeout) */
#define ST_DONE    BIT(1)   /* REG 00: 1 = capture done / data ready; 0xFF = no answer */

#define RELAY_MS   STOCK_FPGA_RELAY_MS

extern struct k_mutex sfpga_lock;
extern uint8_t sfpga_rx[MAX_RX];
extern uint8_t sfpga_dummy_val;
extern int16_t sfpga_arm_val;   /* last CTRL 07 byte */
extern uint32_t sfpga_reads, sfpga_retries, sfpga_noanswer;

struct caplog_ent {
	int64_t  ms;
	uint32_t band;
	uint8_t  r02, mode, wrote;   /* wrote: bit0 REG02, bit1 REG03 actually sent */
	bool     full;
	char     kind;               /* 'c' config, 'a' arm, 'd' done */
	uint16_t trig, end;
};
unsigned int stock_fpga_caplog(unsigned int i, struct caplog_ent *e);

/* Call with sfpga_lock held. */
int sfpga_xfer(const uint8_t *hdr, size_t hlen, size_t n);
int sfpga_write(uint8_t reg, const uint8_t *d, size_t n);
int sfpga_read(uint8_t reg, size_t n);
size_t sfpga_read_len(uint8_t reg);
int sfpga_status(uint8_t *st);
int sfpga_burst(uint16_t addr, size_t n, bool hdr8);

#endif
