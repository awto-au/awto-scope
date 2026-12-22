#ifndef CAN_PRIV_H
#define CAN_PRIV_H

/* Driver state and FPGA registers shared by can_mode.c and can_health.c. */
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/can_parse.h"
#include "scope_arena.h"

#define RD       0x1F00u
#define R_CMD    0x2000u
#define R_CFG    0x2001u
#define R_RATE   0x2002u
#define R_THI    0x2004u
#define R_TLO    0x2006u
#define R_SNAPDIV 0x2008u
#define R_AWGLAST 0x2010u
#define R_AWGDIV 0x2012u
#define AWG_MEM  0x6000u
#define SNAP_MEM 0x4000u
#define SNAP_N   512u
#define SNAP_PRE 128u
#define CMD_CLR  BIT(0)
#define CMD_TS   BIT(1)
#define CMD_ARM  BIT(2)
#define CMD_FORCE BIT(3)
#define CMD_AWG_GO BIT(4)
#define CMD_AWG_STOP BIT(5)
#define CFG_DIFF BIT(0)
#define CFG_CH2  BIT(1)
#define CFG_INV  BIT(2)
#define CFG_EN   BIT(3)
#define ST_NONEMPTY BIT(2)
#define ST_SNAP_DONE BIT(5)
#define BUS_HZ   62500000u
#define FIND_WAIT_MS  700   /* find: wait per attempt for a good frame */
#define SNAP_WAIT_MS  500   /* wait for a dominant edge to trigger a snapshot */

/* Everything CAN mode keeps lives in the shared arena while the mode is open (scope_arena.h); NULL when closed. */
#define CM_STACK 1536u   /* the worker's stack, at the start of the block */
#define CM_RING_N 32u
struct can_mem {
	uint8_t stack[CM_STACK];
	struct a2k_can_frame ring[CM_RING_N];
	bool dom[SNAP_N];
	uint8_t snap[SNAP_N * 2];   /* time order: [2i] = B, [2i + 1] = A */
};
extern struct can_mem *cm_mem;

extern struct k_mutex cm_io;
extern bool cm_open, cm_locked;
extern uint8_t cm_input, cm_rate_sel, cm_rate, cm_pol;
extern int cm_hi_mv, cm_lo_mv;   /* Schmitt thresholds in volts of the decoded signal (mV) */
extern unsigned int cm_mv_div;
extern uint32_t cm_ok;

int cm_rd(uint16_t a, void *b, size_t n);
int cm_wr8(uint16_t a, uint8_t v);
int cm_raw_to_mv(unsigned int ch, int code);
int cm_sig_mv(uint8_t a, uint8_t b);
int cm_apply_cfg(void);
void cm_default_thr(void);
int cm_afe_setup(void);
void cm_poll_once(void);

#endif /* CAN_PRIV_H */
