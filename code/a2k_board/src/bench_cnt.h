#ifndef A2K_BENCH_CNT_H
#define A2K_BENCH_CNT_H

#include <stdint.h>

/* Idle-priority counter thread for the bench commands: its count rate is the CPU left over. */
void bench_cnt_start(void);
/* Stop and join; aborts the thread if it has not exited in time. */
void bench_cnt_stop(void);
uint32_t bench_cnt_read(void);

#endif
