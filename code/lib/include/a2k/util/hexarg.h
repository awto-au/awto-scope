/* Shell argument parsing and probe-frame parsing, pure logic (host-testable). */
#ifndef A2K_UTIL_HEXARG_H
#define A2K_UTIL_HEXARG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Parse a hex number with or without 0x; whole string must be consumed, value <= max. */
bool a2k_parse_hex(const char *s, uint32_t max, uint32_t *out);
/* Parse decimal, or hex with 0x prefix (base 0); whole string consumed, value <= max. */
bool a2k_parse_num(const char *s, uint32_t max, uint32_t *out);

/* Probe-image read reply: rx[2..2+max_dummy) holds 0x00 marker after dummy 0xFF bytes.
 * Returns marker index in rx, or -1 if absent. Data starts at rx[idx + 1]. */
int a2k_probe_marker(const uint8_t *rx, size_t max_dummy);

/* Latching AFE relay change: write cfg (coil on), wait pulse, write held, wait settle. */
struct a2k_afe_step {
	uint8_t value;
	bool    wait_pulse;    /* wait AFE_PULSE after this write */
	bool    wait_settle;   /* wait AFE_SETTLE after this write */
};
#define A2K_AFE_COILS 0x09u   /* COIL_LO (bit0) | COIL_HI (bit3) */
/* Fills steps[0..1]; returns the step count (1 when no coil bit is set, else 2). */
size_t a2k_afe_relay_seq(uint8_t cfg, struct a2k_afe_step steps[2]);

/* What an AFE apply must do given the last applied cfg byte (coil bits = which relay coil was last pulsed). */
enum a2k_afe_act {
	A2K_AFE_SKIP,    /* identical to the last applied cfg: no write */
	A2K_AFE_HOLD,    /* same coil group: one write, coil bits cleared, no pulse or settle */
	A2K_AFE_PULSE,   /* group changed or state unknown: pulse sequence */
};
enum a2k_afe_act a2k_afe_plan(bool known, uint8_t last_cfg, uint8_t cfg);

/* Pixel-fill / transfer: true when DMA setup cost is below the polled cost. */
bool a2k_use_dma(uint32_t n, uint32_t min_n);

#endif
