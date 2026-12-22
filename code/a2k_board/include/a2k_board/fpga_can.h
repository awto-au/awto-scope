#ifndef A2K_BOARD_FPGA_CAN_H
#define A2K_BOARD_FPGA_CAN_H

#include <stdbool.h>
#include <stdint.h>

/* CAN mode (awto-2000#391): the CAN framer image lives in MCU flash (CONFIG_AW2_CAN_MODE).
 * The caller parks acquisition first (scope_acq_cal_begin). Times are microseconds, NULL = unused. */
#ifdef CONFIG_AW2_CAN_MODE
bool fpga_can_active(void);
/* Load the image into FPGA SRAM; on failure the FPGA is refreshed back to the config-flash image. */
int fpga_can_enter(uint32_t *load_us);
/* REFRESH back to the config-flash image, then resend the front-end bytes. */
int fpga_can_exit(uint32_t *back_us);
#else
static inline bool fpga_can_active(void) { return false; }
#endif

#endif
