#ifndef A2K_BOARD_DIAG_LOG_H
#define A2K_BOARD_DIAG_LOG_H

/* Diag builds: last lines of bench-command output, mirrored to the LCD diag screen. */
#include <stddef.h>
#include <stdint.h>

#define DIAG_LOG_LINES 16
#define DIAG_LOG_COLS  40   /* max chars per diag row; aw_s12 rows are narrower */

/* Virtual key posted as MSG_KEYPAD: bring up the diag screen (physical keys are 1-20). */
#define DIAG_KEY_SHOW 21
/* Virtual key: open the relay click test (awto-2000#135). */
#define DIAG_KEY_RELAYTEST 22

void diag_logf(const char *fmt, ...);
/* Switch the LCD to the diag screen (posted to the UI thread). */
void diag_log_show(void);
/* Copy the log, oldest line first, '\n'-separated; returns the update sequence number. */
uint32_t diag_log_copy(char *out, int len);

/* Last FPGA REG 00 status seen by a bench command; -1 = not read yet. */
void diag_fpga_status_set(uint8_t st);
int  diag_fpga_status_get(void);

/* Calibration rows on the diag text page. The UFM reader registers itself here; until then
 * every row shows "n/a". The provider formats the value, so the page knows no cal layout. */
enum diag_cal_item {
	DCAL_VALID,       /* UFM valid flags */
	DCAL_SERIAL,
	DCAL_GND,         /* GND measurement, per ch */
	DCAL_OFS_ZERO,    /* offset DAC code at 0, per mode/ch/step */
	DCAL_OFS_POS,     /* ... at +100 */
	DCAL_OFS_NEG,     /* ... at -100 */
	DCAL_OFS_SLOPE,   /* DAC codes per ADC count, per mode/ch/step */
	DCAL_ADC_GAIN,    /* per mode/ch/step */
	DCAL_INTERLEAVE,  /* flags + deltas, per ch */
	DCAL_DDS,         /* AWG DDS cal floats */
};
struct diag_cal_ops {
	/* 0 and *out filled, or a negative errno */
	int (*fmt)(enum diag_cal_item item, unsigned int mode, unsigned int ch, unsigned int step,
		   char *out, size_t n);
};
void diag_cal_register(const struct diag_cal_ops *ops);
/* Provider text, or "n/a" when none registered or it has no value. */
void diag_cal_fmt(enum diag_cal_item item, unsigned int mode, unsigned int ch, unsigned int step,
		  char *out, size_t n);

#endif /* A2K_BOARD_DIAG_LOG_H */
