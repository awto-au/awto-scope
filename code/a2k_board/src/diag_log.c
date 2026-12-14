#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "a2k_board/diag_log.h"
#include "a2k_board/supervisor.h"

static char s_lines[DIAG_LOG_LINES][DIAG_LOG_COLS + 1];
static int s_head;            /* next line to write */
static uint32_t s_seq;
static int s_fpga_st = -1;
static struct k_spinlock s_lock;

void diag_logf(const char *fmt, ...)
{
	char tmp[DIAG_LOG_COLS + 1];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	K_SPINLOCK(&s_lock) {
		strcpy(s_lines[s_head], tmp);
		s_head = (s_head + 1) % DIAG_LOG_LINES;
		s_seq++;
	}
}

uint32_t diag_log_copy(char *out, int len)
{
	uint32_t seq = 0;
	int k = 0;

	K_SPINLOCK(&s_lock) {
		for (int i = 0; i < DIAG_LOG_LINES; i++) {
			const char *l = s_lines[(s_head + i) % DIAG_LOG_LINES];

			if (*l && k < len - 1) {
				k += snprintf(&out[k], len - k, "%s%s", k ? "\n" : "", l);
			}
		}
		seq = s_seq;
	}
	out[MIN(k, len - 1)] = '\0';
	return seq;
}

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
