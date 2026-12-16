/* Lean FPU accelerator ops: add/sub/mul/div/i2f, no flag clear, no status. UM ch.30, awto-2000#284 */
#ifndef A2K_BOARD_FPU_LEAN_H
#define A2K_BOARD_FPU_LEAN_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include "a2k_board/fpu.h"

enum a2k_fpu_rm { A2K_FPU_RM_IMM, A2K_FPU_RM_NOP, A2K_FPU_RM_POLL };

#define A2K_FPU_REG(off) (*(volatile uint32_t *)(DT_REG_ADDR(DT_NODELABEL(fpu)) + (off)))
#define A2K_FPU_CTRL 0x00
#define A2K_FPU_FPO  0x08
#define A2K_FPU_FPI1 0x0C
#define A2K_FPU_FPI2 0x10
#define A2K_FPU_STS  0x04

/* DONE poll bound in loop iterations.
 * Waits for ISTS.DONE after the last operand write; worst completion 39 cycles (awto-2000#284).
 * 1.25 x 39 = 49 cycles; an iteration is >= 3 cycles (peripheral LDR + branch), so ceil(49/3) = 17.
 * Expiry: counted in a2k_fpu_lean_expiries, the stale FPO is returned. */
#define A2K_FPU_LEAN_POLL_ITERS 17

extern bool a2k_fpu_ready;              /* set by the driver init */
extern uint32_t a2k_fpu_lean_expiries;
extern uint8_t a2k_fpu_rmode, a2k_fpu_nops;  /* runtime selection for the plain a2k_fpu_f* ops */

void a2k_fpu_lean_enable(void);         /* clock on before driver init; no Zephyr services */

static inline void a2k_fpu_nops_run(unsigned int n)
{
	switch (n) {
	default:
	case 8: __asm volatile("nop");
	case 7: __asm volatile("nop");
	case 6: __asm volatile("nop");
	case 5: __asm volatile("nop");
	case 4: __asm volatile("nop");
	case 3: __asm volatile("nop");
	case 2: __asm volatile("nop");
	case 1: __asm volatile("nop");
	case 0: break;
	}
}

/* One op under irq_lock: the accelerator is shared and an ISR may use float. rm/nops constant-fold when inlined. */
static inline uint32_t a2k_fpu_lean_run(uint32_t op, uint32_t nlen, uint32_t a, uint32_t b, bool two,
					int rm, unsigned int nops)
{
	unsigned int key = irq_lock();
	uint32_t r;

	if (!a2k_fpu_ready) {
		a2k_fpu_lean_enable();
	}
	A2K_FPU_REG(A2K_FPU_CTRL) = 1U | (op << 1) | (nlen << 8);
	A2K_FPU_REG(A2K_FPU_FPI1) = a;
	if (two) {
		A2K_FPU_REG(A2K_FPU_FPI2) = b;
	}
	if (rm == A2K_FPU_RM_NOP) {
		a2k_fpu_nops_run(nops);
	} else if (rm == A2K_FPU_RM_POLL) {
		unsigned int n = A2K_FPU_LEAN_POLL_ITERS;

		while (!(A2K_FPU_REG(A2K_FPU_STS) & A2K_FPU_ISTS_DONE)) {
			if (--n == 0) {
				a2k_fpu_lean_expiries++;
				break;
			}
		}
	}
	r = A2K_FPU_REG(A2K_FPU_FPO);
	irq_unlock(key);
	return r;
}

static inline uint32_t a2k_fpu_lean_bin(enum a2k_fpu_op op, uint32_t a, uint32_t b, int rm, unsigned int nops)
{
	return a2k_fpu_lean_run(op, 1, a, b, true, rm, nops);
}

static inline uint32_t a2k_fpu_lean_i2f_bits(int32_t v, int rm, unsigned int nops)
{
	return a2k_fpu_lean_run(A2K_FPU_I2FP, 0, (uint32_t)v, 0, false, rm, nops);
}

/* Mode chosen at runtime (a2k_fpu_rmode / a2k_fpu_nops) for the bench. */
static inline uint32_t a2k_fpu_rt_bin(enum a2k_fpu_op op, uint32_t a, uint32_t b)
{
	switch (a2k_fpu_rmode) {
	case A2K_FPU_RM_IMM: return a2k_fpu_lean_bin(op, a, b, A2K_FPU_RM_IMM, 0);
	case A2K_FPU_RM_NOP: return a2k_fpu_lean_bin(op, a, b, A2K_FPU_RM_NOP, a2k_fpu_nops);
	default: return a2k_fpu_lean_bin(op, a, b, A2K_FPU_RM_POLL, 0);
	}
}

static inline float a2k_fpu_fadd(float a, float b) { return a2k_u2f(a2k_fpu_rt_bin(A2K_FPU_SUM, a2k_f2u(a), a2k_f2u(b))); }
static inline float a2k_fpu_fsub(float a, float b) { return a2k_u2f(a2k_fpu_rt_bin(A2K_FPU_SUB, a2k_f2u(a), a2k_f2u(b))); }
static inline float a2k_fpu_fmul(float a, float b) { return a2k_u2f(a2k_fpu_rt_bin(A2K_FPU_PRDCT, a2k_f2u(a), a2k_f2u(b))); }
static inline float a2k_fpu_fdiv(float a, float b) { return a2k_u2f(a2k_fpu_rt_bin(A2K_FPU_DIV, a2k_f2u(a), a2k_f2u(b))); }

static inline float a2k_fpu_i2f(int32_t v)
{
	switch (a2k_fpu_rmode) {
	case A2K_FPU_RM_IMM: return a2k_u2f(a2k_fpu_lean_i2f_bits(v, A2K_FPU_RM_IMM, 0));
	case A2K_FPU_RM_NOP: return a2k_u2f(a2k_fpu_lean_i2f_bits(v, A2K_FPU_RM_NOP, a2k_fpu_nops));
	default: return a2k_u2f(a2k_fpu_lean_i2f_bits(v, A2K_FPU_RM_POLL, 0));
	}
}

#endif
