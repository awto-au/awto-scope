#include <stdio.h>
#include <zephyr/kernel.h>
#include "a2k_board/diag_log.h"
#include "a2k_board/supervisor.h"

static int s_fpga_st = -1;

void diag_log_show(void) { (void)supervisor_post(MSG_KEYPAD, DIAG_KEY_SHOW); }

void diag_fpga_status_set(uint8_t st) { s_fpga_st = st; }
int diag_fpga_status_get(void) { return s_fpga_st; }

static const struct diag_cal_ops *s_cal;

void diag_cal_register(const struct diag_cal_ops *ops) { s_cal = ops; }

void diag_cal_fmt(enum diag_cal_item item, unsigned int mode, unsigned int ch, unsigned int step,
		  char *out, size_t n)
{
	if (!s_cal || s_cal->fmt(item, mode, ch, step, out, n) != 0) {
		snprintf(out, n, "n/a");
	}
}
