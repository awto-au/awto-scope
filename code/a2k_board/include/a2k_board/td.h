#ifndef A2K_BOARD_TD_H
#define A2K_BOARD_TD_H

#include <stdbool.h>
#include <stdint.h>

/* Test & Diag image helpers (td_shell.c); only valid while the Diag image is loaded (fpga_diag.h). */
struct td_stat {
	uint32_t n, clip, cross;
	uint32_t mean_m;   /* codes x 1000 */
	uint32_t rms_c;    /* codes x 100 */
	uint32_t ac_c;     /* AC RMS, codes x 100 */
	uint8_t min, max;
};

int td_ident(uint8_t *ver, bool *is_td);
/* One raw capture (2048 samples), stats per channel computed here. */
int td_measure(struct td_stat out[2]);
/* kind: 's' sine, 'q' square, 't' triangle, 'r' ramp, 0 = stop. len 2..2048, div 2..65536 bus clocks (62.5 MHz), amp 0..2047. */
int td_awg(char kind, uint32_t len, uint32_t div, int32_t amp);

#endif
