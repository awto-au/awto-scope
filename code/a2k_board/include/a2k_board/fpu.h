/* APM32F103xDxE floating-point accelerator (UM ch.30 p.449-455). awto-2000#284 */
#ifndef A2K_BOARD_FPU_H
#define A2K_BOARD_FPU_H

#include <stdint.h>
#include <string.h>

/* FPU_CTRL.OP (UM p.453) */
enum a2k_fpu_op {
	A2K_FPU_ASIN = 0, A2K_FPU_ACOS = 1, A2K_FPU_ATAN = 2, A2K_FPU_ATAN2 = 3,
	A2K_FPU_SIN = 4, A2K_FPU_COS = 5, A2K_FPU_TAN = 6,
	A2K_FPU_SUM = 16, A2K_FPU_SUMSQ = 17, A2K_FPU_SUB = 18, A2K_FPU_PRDCT = 19,
	A2K_FPU_DOT = 20, A2K_FPU_MAC = 21, A2K_FPU_DIV = 22, A2K_FPU_INVSQRT = 23,
	A2K_FPU_CMP = 24, A2K_FPU_I2FP = 25, A2K_FPU_FP2I = 26,
};

/* FPU_ISTS (UM p.453-454) */
#define A2K_FPU_ISTS_DONE    (1U << 0)
#define A2K_FPU_ISTS_BUSY    (1U << 1)
#define A2K_FPU_ISTS_CMPR(s) (((s) >> 2) & 3U)  /* 0 =, 1 <, 2 >, 3 unordered */
#define A2K_FPU_ISTS_ZERO    (1U << 4)
#define A2K_FPU_ISTS_INF     (1U << 5)
#define A2K_FPU_ISTS_INVALID (1U << 6)
#define A2K_FPU_ISTS_TINY    (1U << 7)
#define A2K_FPU_ISTS_HUGE    (1U << 8)
#define A2K_FPU_ISTS_INEXACT (1U << 9)
#define A2K_FPU_ISTS_HUGEINT (1U << 10)
#define A2K_FPU_ISTS_DIVBY0  (1U << 11)

#define A2K_FPU_VEC_MAX 15  /* nLEN is 4 bits, UM p.453 "0 <= n < 16" */

struct a2k_fpu_res {
	uint32_t raw;       /* FPU_FPO */
	uint32_t ists;      /* FPU_ISTS at completion */
	uint32_t poll_cyc;  /* cycles from the last operand write to DONE */
};

static inline uint32_t a2k_f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float a2k_u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* 0, -EDOM (INVALID), -ERANGE (DIVBY0), -ETIMEDOUT, -EIO (flags not clearable), -EINVAL, -ENODEV.
 * res is filled for every result except -ETIMEDOUT / -EINVAL. */
int a2k_fpu_op1(enum a2k_fpu_op op, uint32_t a, uint8_t iter, struct a2k_fpu_res *r);
int a2k_fpu_op2(enum a2k_fpu_op op, uint32_t a, uint32_t b, struct a2k_fpu_res *r);
int a2k_fpu_mac(float p, float q, float s, struct a2k_fpu_res *r);
/* SUM/SUMSQ/SUB/PRDCT use p only; DOT uses p and q. n = 1..A2K_FPU_VEC_MAX. */
int a2k_fpu_vec(enum a2k_fpu_op op, const float *p, const float *q, uint8_t n, struct a2k_fpu_res *r);

/* nLEN = n - 1 + adj; n - 1 benched correct (awto-2000#284). Default adj 0. */
void a2k_fpu_set_nlen_adj(int adj);

/* CPU cycle counter: DWT CYCCNT, or the kernel cycle counter if CYCCNT does not run. */
uint32_t a2k_fpu_cycles(void);

struct a2k_fpu_info {
	uint32_t clk_on;       /* RCM_AHBCLKEN.FPUEN */
	uint32_t psc_div2;     /* RCM_CFG.FPUPSC */
	int dwt;               /* 1 = DWT CYCCNT, 0 = kernel cycle counter */
	int ists_clear_mode;   /* 0 not needed yet, 1 write-0 cleared it, 2 write-1 cleared it, -1 stuck */
	int nlen_adj;
	uint32_t timeout_cyc;
	uint32_t timeouts;     /* expiries since boot */
	uint32_t lean_expiries; /* lean-path DONE poll expiries, fpu_lean.h */
};
int a2k_fpu_info(struct a2k_fpu_info *i);

#endif /* A2K_BOARD_FPU_H */
