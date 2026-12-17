#ifndef A2K_BOARD_STOCK_FPGA_H
#define A2K_BOARD_STOCK_FPGA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Hantek V07 design REG 05 ident; id[6] = bitstream version (awto-2000#237). */
int stock_fpga_ident(uint8_t id[8]);

/* REG 00 bit6 = AWG board fitted (stock fw_awg_present_check); -1 = no answer (0xFF). */
int stock_fpga_awg_present(void);

/* Last value written to a tracked register (LE bytes packed); false = not written since boot. */
bool stock_fpga_shadow(uint8_t reg, uint32_t *v);
/* Last CTRL 07 arm byte, -1 = none. */
int stock_fpga_arm(void);
/* After a reload (REFRESH / SRAM load): the FPGA registers are back at reset, so drop every shadow
 * and the arm byte; the next capture writes the full set (awto-2000#312 gap 3). */
void stock_fpga_forget(void);
/* Last front-end write with a relay coil bit for channel 0/1 (0 = none): it names the V/div step. */
int stock_fpga_afe_coil(unsigned int ch);

/* Stock fw_fpga_ch1_frontend: coil write, 50 ms, held write, 50 ms (fw_delay_ms(0x32)). */
#define STOCK_FPGA_RELAY_MS      50
/* Stock fw_apply_capture_mode: delay after the arm byte, before REG 0f. */
#define STOCK_FPGA_ARM_SETTLE_MS 50

/* Relay write for ch 1|2: cfg (coil bits pulse), RELAY_MS, cfg & 0xf6, RELAY_MS. */
int stock_fpga_afe_write(unsigned int ch, uint8_t cfg);

struct stock_live {
	uint8_t  status;   /* REG 00 */
	uint16_t reg01;    /* trigger address */
	uint16_t reg03;    /* end address */
};
/* Read REG 00/01/03; -EBUSY if a shell command holds the bus. */
int stock_fpga_live(struct stock_live *l);

/* Ident says V07 (byte 6 == 7). Only a positive answer is cached. */
bool stock_fpga_v07(void);
/* Front end for channel 0/1: stock relay double-write (coil bits cleared on the second). */
int stock_fpga_afe_set(unsigned int ch, uint8_t cfg);
/* Front end, coil bits cleared, one write, no waits: for changes that leave the relay where it is. */
int stock_fpga_afe_hold(unsigned int ch, uint8_t cfg);
/* Offset DAC REG 0x0a (ch 0) / 0x0c (ch 1), skipped if unchanged; written before the relays, as stock. */
int stock_fpga_offset_set(unsigned int ch, uint16_t code);

/* Capture settings: dual channel (REG 0e both on). */
struct stock_cap {
	uint8_t  arm;       /* [c8][07] clock pre-divider */
	uint32_t div;       /* REG 0f; rate = 500 MHz / (arm + 1) / (div + 1) */
	uint8_t  band[3];   /* REG 03 trigger band (level - 10, level, level + 10), stock's rising order */
	uint8_t  edge;      /* REG 02 [4:3]: 0 rising, 1 falling, 2 both (awto-2000#312 gap 5) */
	uint16_t pre;       /* REG 06: enforced pre-trigger fill, pairs (awto-2000#290) */
	uint16_t post;      /* REG 08: post-trigger count, pairs */
	uint16_t off[2];    /* REG 0a / 0c offset DAC */
	uint8_t  mode;      /* REG 0e; 0 = both channels (0x0c), else single-channel / interleave value (#312 gap 4) */
	uint8_t  src;       /* trigger source 0 CH1 / 1 CH2 (REG 02 b0 = 1 for CH1) */
	bool     inhibit;   /* REG 02 b1: no trigger (stock: source channel off) */
};
#define STOCK_RING 0x1800u   /* ring bytes: even = CH1, odd = CH2 */
void stock_fpga_caplog_mark(char kind, uint16_t trig, uint16_t end);   /* event ring, shell `stock caplog` */
int stock_fpga_cap_config(const struct stock_cap *c);
/* True if the last writes (shell commands included) already match c. */
bool stock_fpga_cap_is(const struct stock_cap *c);
/* Re-arm (REG 17, as stock does every frame): auto_sweep completes without a trigger event, else it waits. */
int stock_fpga_cap_arm(bool auto_sweep);
/* 0 = done, *trig / *end = trigger / end byte address, *trigd = STATUS b0 (a trigger event ended it);
 * -EAGAIN = not done; -EIO = no answer. */
int stock_fpga_cap_poll(uint16_t *trig, uint16_t *end, bool *trigd);
/* 'pairs' CH1/CH2 samples from even ring byte 'start', wrapping at STOCK_RING. */
int stock_fpga_cap_read(uint16_t start, uint8_t *ch1, uint8_t *ch2, size_t pairs);
/* Single-channel ring (REG 0e one channel on): n consecutive samples from ring byte 'start', wrapping. */
int stock_fpga_cap_read_one(uint16_t start, uint8_t *out, size_t n);

/* Output: REG1c amp / REG1e offset words, hz, enable (REG02 bit6). load_table: send sample(ctx, 0..511)
 * (logical, + = positive output; negated here) before enabling; needed after boot and on a shape change. */
struct stock_awg {
	uint16_t amp, off;
	uint32_t hz;
	bool     on, load_table;
	int16_t  (*sample)(void *ctx, unsigned idx);
	void     *ctx;
};
int stock_fpga_awg_set(const struct stock_awg *a);

/* Sine out: REG1c amp word, REG1e offset word, hz (0 = output off). */
int stock_fpga_awg(uint16_t amp, uint16_t off, uint32_t hz);

#endif /* A2K_BOARD_STOCK_FPGA_H */
