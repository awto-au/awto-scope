#ifndef A2K_BOARD_FPGA_DIAG_H
#define A2K_BOARD_FPGA_DIAG_H

#include <stdbool.h>
#include <stdint.h>

/* Diag mode (awto-2000#328): the Test & Diag image lives in MCU flash (CONFIG_AW2_DIAG_MODE).
 * The caller parks acquisition first (scope_acq_cal_begin). Times are microseconds, NULL = unused. */
#ifdef CONFIG_AW2_DIAG_MODE
bool fpga_diag_active(void);
/* Load the image into FPGA SRAM; on failure the FPGA is refreshed back to the config-flash image. */
int fpga_diag_enter(uint32_t *load_us);
/* REFRESH back to the config-flash image, then resend the front-end bytes. */
int fpga_diag_exit(uint32_t *back_us);
#else
static inline bool fpga_diag_active(void) { return false; }
#endif

#endif
