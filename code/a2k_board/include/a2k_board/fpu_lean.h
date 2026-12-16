/* Lean FPU accelerator calls: no flag clear, no status, no DWT. UM ch.30, awto-2000#284
 * Precondition: FPUEN already set (a2k_fpu_aeabi.c enables it at SYS_INIT EARLY). */
#ifndef A2K_BOARD_FPU_LEAN_H
#define A2K_BOARD_FPU_LEAN_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include "a2k_board/fpu.h"

#define A2K_FPU_REG(off) (*(volatile uint32_t *)(DT_REG_ADDR(DT_NODELABEL(fpu)) + (off)))
#define A2K_FPU_CTRL 0x00
#define A2K_FPU_STS  0x04
#define A2K_FPU_FPO  0x08
#define A2K_FPU_FPI1 0x0C
#define A2K_FPU_FPI2 0x10

#define A2K_FPU_CTRL_VAL(op, iter, nlen) (1U | ((uint32_t)(op) << 1) | ((uint32_t)(iter) << 6) | ((uint32_t)(nlen) << 8))

/* DONE spin bound in loop iterations.
 * Waits for ISTS.DONE after the last operand write; worst completion 86 cycles (`fpu bench`, awto-2000#284).
 * Limit 1.25 x 86 = 108 cycles; an iteration costs >= 8 cycles (FPU register LDR, #284), so ceil(108/8) = 14.
 * Expiry: counted in a2k_fpu_lean_expiries, the stale FPO is returned. */
#define A2K_FPU_LEAN_SPIN_ITERS 14

/* sin/cos/tan run in hardware for |x| <= float(3*pi); larger or non-finite x go to libm. UM ch.30, #284 */
#define A2K_FPU_TRIG_MAX_BITS 0x4116cbe4U

extern uint32_t a2k_fpu_lean_expiries;

/* One op under irq_lock (the unit is shared with ISRs), CTRL first, then operands, spin on DONE. */
static inline uint32_t a2k_fpu_lean_spin(uint32_t ctrl, uint32_t a, uint32_t b, bool two)
{
	unsigned int key = irq_lock();
	unsigned int n = A2K_FPU_LEAN_SPIN_ITERS;
	uint32_t r;

	A2K_FPU_REG(A2K_FPU_CTRL) = ctrl;
	A2K_FPU_REG(A2K_FPU_FPI1) = a;
	if (two) {
		A2K_FPU_REG(A2K_FPU_FPI2) = b;
	}
	while (!(A2K_FPU_REG(A2K_FPU_STS) & A2K_FPU_ISTS_DONE)) {
		if (--n == 0) {
			a2k_fpu_lean_expiries++;
			break;
		}
	}
	r = A2K_FPU_REG(A2K_FPU_FPO);
	irq_unlock(key);
	return r;
}

static inline float a2k_fpu_lean_f1(enum a2k_fpu_op op, uint32_t iter, float x)
{
	return a2k_u2f(a2k_fpu_lean_spin(A2K_FPU_CTRL_VAL(op, iter, 0), a2k_f2u(x), 0, false));
}

static inline bool a2k_fpu_trig_ok(float x) { return (a2k_f2u(x) & 0x7fffffffU) <= A2K_FPU_TRIG_MAX_BITS; }

static inline float a2k_fpu_sinf(float x) { return a2k_fpu_trig_ok(x) ? a2k_fpu_lean_f1(A2K_FPU_SIN, 0, x) : sinf(x); }
static inline float a2k_fpu_cosf(float x) { return a2k_fpu_trig_ok(x) ? a2k_fpu_lean_f1(A2K_FPU_COS, 0, x) : cosf(x); }
static inline float a2k_fpu_tanf(float x) { return a2k_fpu_trig_ok(x) ? a2k_fpu_lean_f1(A2K_FPU_TAN, 0, x) : tanf(x); }
/* asin/acos: |x| <= 1; outside, FPO is whatever the unit returns with ISTS.INVALID (not checked here). */
static inline float a2k_fpu_asinf(float x) { return a2k_fpu_lean_f1(A2K_FPU_ASIN, 0, x); }
static inline float a2k_fpu_acosf(float x) { return a2k_fpu_lean_f1(A2K_FPU_ACOS, 0, x); }
static inline float a2k_fpu_atanf(float x) { return a2k_fpu_lean_f1(A2K_FPU_ATAN, 0, x); }
/* ITERTION 2: 1 ulp at no extra cycles (#284) */
static inline float a2k_fpu_invsqrtf(float x) { return a2k_fpu_lean_f1(A2K_FPU_INVSQRT, 2, x); }

/* ATAN2(y, x) takes x in FPI1 and y in FPI2 (#284) */
static inline float a2k_fpu_atan2f(float y, float x)
{
	return a2k_u2f(a2k_fpu_lean_spin(A2K_FPU_CTRL_VAL(A2K_FPU_ATAN2, 0, 0), a2k_f2u(x), a2k_f2u(y), true));
}

/* sum of p[i]^2, n = 1..A2K_FPU_VEC_MAX, nLEN = n - 1 (#284). One lock for the whole operand burst. */
static inline float a2k_fpu_sumsqf(const float *p, unsigned int n)
{
	unsigned int key = irq_lock();
	unsigned int spin = A2K_FPU_LEAN_SPIN_ITERS;
	uint32_t r;

	A2K_FPU_REG(A2K_FPU_CTRL) = A2K_FPU_CTRL_VAL(A2K_FPU_SUMSQ, 0, n - 1U);
	A2K_FPU_REG(A2K_FPU_FPI1) = a2k_f2u(p[0]);
	for (unsigned int i = 1; i < n; i++) {
		A2K_FPU_REG(A2K_FPU_FPI2) = a2k_f2u(p[i]);
	}
	while (!(A2K_FPU_REG(A2K_FPU_STS) & A2K_FPU_ISTS_DONE)) {
		if (--spin == 0) {
			a2k_fpu_lean_expiries++;
			break;
		}
	}
	r = A2K_FPU_REG(A2K_FPU_FPO);
	irq_unlock(key);
	return a2k_u2f(r);
}

/* sum of p[i]*q[i], n = 1..A2K_FPU_VEC_MAX; operands go P0 Q0 P1 Q1 ... (UM p.452) */
static inline float a2k_fpu_dotf(const float *p, const float *q, unsigned int n)
{
	unsigned int key = irq_lock();
	unsigned int spin = A2K_FPU_LEAN_SPIN_ITERS;
	uint32_t r;

	A2K_FPU_REG(A2K_FPU_CTRL) = A2K_FPU_CTRL_VAL(A2K_FPU_DOT, 0, n - 1U);
	for (unsigned int i = 0; i < n; i++) {
		A2K_FPU_REG(A2K_FPU_FPI1) = a2k_f2u(p[i]);
		A2K_FPU_REG(A2K_FPU_FPI2) = a2k_f2u(q[i]);
	}
	while (!(A2K_FPU_REG(A2K_FPU_STS) & A2K_FPU_ISTS_DONE)) {
		if (--spin == 0) {
			a2k_fpu_lean_expiries++;
			break;
		}
	}
	r = A2K_FPU_REG(A2K_FPU_FPO);
	irq_unlock(key);
	return a2k_u2f(r);
}

/* a2k_fpu_aeabi.c: the leaf implementations behind the __aeabi_* overrides, always linked for the bench. */
uint32_t a2k_fpu_aeabi_fadd(uint32_t a, uint32_t b);
uint32_t a2k_fpu_aeabi_fsub(uint32_t a, uint32_t b);
uint32_t a2k_fpu_aeabi_frsub(uint32_t a, uint32_t b);
uint32_t a2k_fpu_aeabi_fmul(uint32_t a, uint32_t b);
uint32_t a2k_fpu_aeabi_fdiv(uint32_t a, uint32_t b);
uint32_t a2k_fpu_aeabi_i2f(int32_t v);
uint32_t a2k_fpu_aeabi_ui2f(uint32_t v);
uint32_t a2k_fpu_aeabi_ul2f(uint64_t v);
uint32_t a2k_fpu_aeabi_l2f(int64_t v);

/* libgcc's soft-float copies, renamed at build time (code/a2k_board/CMakeLists.txt): same objects the override replaces. */
uint32_t a2k_soft___aeabi_fadd(uint32_t a, uint32_t b);
uint32_t a2k_soft___aeabi_fsub(uint32_t a, uint32_t b);
uint32_t a2k_soft___aeabi_frsub(uint32_t a, uint32_t b);
uint32_t a2k_soft___aeabi_fmul(uint32_t a, uint32_t b);
uint32_t a2k_soft___aeabi_fdiv(uint32_t a, uint32_t b);
uint32_t a2k_soft___aeabi_i2f(int32_t v);
uint32_t a2k_soft___aeabi_ui2f(uint32_t v);
uint32_t a2k_soft___aeabi_ul2f(uint64_t v);
uint32_t a2k_soft___aeabi_l2f(int64_t v);

#endif
