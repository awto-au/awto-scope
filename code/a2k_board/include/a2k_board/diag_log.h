#ifndef A2K_BOARD_DIAG_LOG_H
#define A2K_BOARD_DIAG_LOG_H

/* Diag builds: last lines of bench-command output, mirrored to the LCD diag screen. */
#include <stdint.h>

#define DIAG_LOG_LINES 16
#define DIAG_LOG_COLS  40   /* 320 px / 8 px unscii_8 */

/* Virtual key posted as MSG_KEYPAD: bring up the diag screen (physical keys are 1-20). */
#define DIAG_KEY_SHOW 21

void diag_logf(const char *fmt, ...);
/* Switch the LCD to the diag screen (posted to the UI thread). */
void diag_log_show(void);
/* Copy the log, oldest line first, '\n'-separated; returns the update sequence number. */
uint32_t diag_log_copy(char *out, int len);

/* Last FPGA REG 00 status seen by a bench command; -1 = not read yet. */
void diag_fpga_status_set(uint8_t st);
int  diag_fpga_status_get(void);

#endif /* A2K_BOARD_DIAG_LOG_H */
