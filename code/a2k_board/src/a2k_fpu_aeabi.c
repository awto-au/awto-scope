/* Float add/sub/mul/div/int->float on the FPU accelerator as straight-line leaves. awto-2000#284, UM ch.30.
 * Always built (the bench times them); the __aeabi_* names are bound only with AW2_FPU_AEABI.
 * Built -fno-lto (CMakeLists.txt); integer types only, so no float op can recurse here. */
#include <stdint.h>
#include <zephyr/init.h>
#include <zephyr/sys/util.h>
#include <soc.h>
#include "a2k_board/fpu_lean.h"

#define BASE     DT_REG_ADDR(DT_NODELABEL(fpu))
#define BASE_S   STRINGIFY(BASE)
/* CTRL: START | OP << 1 | nLEN << 8 */
#define C_SUM    0x121   /* OP 16, nLEN 1 */
#define C_SUB    0x125   /* OP 18, nLEN 1 */
#define C_MUL    0x127   /* OP 19, nLEN 1 */
#define C_DIV    0x02d   /* OP 22 */
#define C_I2F    0x033   /* OP 25 */
BUILD_ASSERT(C_SUM == A2K_FPU_CTRL_VAL(A2K_FPU_SUM, 0, 1));
BUILD_ASSERT(C_SUB == A2K_FPU_CTRL_VAL(A2K_FPU_SUB, 0, 1));
BUILD_ASSERT(C_MUL == A2K_FPU_CTRL_VAL(A2K_FPU_PRDCT, 0, 1));
BUILD_ASSERT(C_DIV == A2K_FPU_CTRL_VAL(A2K_FPU_DIV, 0, 0));
BUILD_ASSERT(C_I2F == A2K_FPU_CTRL_VAL(A2K_FPU_I2FP, 0, 0));

/* Setup outside the masked window; PRIMASK save/restore (fewest instructions; CONFIG_ZERO_LATENCY_IRQS is off,
 * so it masks the same IRQs as irq_lock). r2 = base, r3 = CTRL, ip = saved PRIMASK. */
#define SETUP(ctrl)                                                                                              \
	"movw r2, #:lower16:" BASE_S "\n"                                                                        \
	"movt r2, #:upper16:" BASE_S "\n"                                                                        \
	"movw r3, #" STRINGIFY(ctrl) "\n"                                                                                  \
	"mrs ip, primask\n"                                                                                      \
	"cpsid i\n"
#define TEARDOWN "msr primask, ip\n bx lr\n"

/* NOLINTNEXTLINE(bugprone-macro-parentheses): name is a declarator */
#define ALIAS(name, target) extern __typeof__(target) name __attribute__((alias(#target)))
#define LEAF __attribute__((naked, used))

/* Result bits wait nothing for add/sub/mul/i2f, one NOP for div (`fpu ieee`, #284). */
LEAF uint32_t a2k_fpu_aeabi_fadd(uint32_t a, uint32_t b)
{
	__asm volatile(SETUP(C_SUM) "str r3, [r2]\n str r0, [r2, #12]\n str r1, [r2, #16]\n ldr r0, [r2, #8]\n" TEARDOWN);
}

LEAF uint32_t a2k_fpu_aeabi_fsub(uint32_t a, uint32_t b)
{
	__asm volatile(SETUP(C_SUB) "str r3, [r2]\n str r0, [r2, #12]\n str r1, [r2, #16]\n ldr r0, [r2, #8]\n" TEARDOWN);
}

/* b - a */
LEAF uint32_t a2k_fpu_aeabi_frsub(uint32_t a, uint32_t b)
{
	__asm volatile(SETUP(C_SUB) "str r3, [r2]\n str r1, [r2, #12]\n str r0, [r2, #16]\n ldr r0, [r2, #8]\n" TEARDOWN);
}

LEAF uint32_t a2k_fpu_aeabi_fmul(uint32_t a, uint32_t b)
{
	__asm volatile(SETUP(C_MUL) "str r3, [r2]\n str r0, [r2, #12]\n str r1, [r2, #16]\n ldr r0, [r2, #8]\n" TEARDOWN);
}

LEAF uint32_t a2k_fpu_aeabi_fdiv(uint32_t a, uint32_t b)
{
	__asm volatile(SETUP(C_DIV) "str r3, [r2]\n str r0, [r2, #12]\n str r1, [r2, #16]\n nop\n ldr r0, [r2, #8]\n" TEARDOWN);
}

LEAF uint32_t a2k_fpu_aeabi_i2f(int32_t v)
{
	__asm volatile(SETUP(C_I2F) "str r3, [r2]\n str r0, [r2, #12]\n ldr r0, [r2, #8]\n" TEARDOWN);
}

/* v < 2^31 is I2FP as is. Above: halve with the low bit kept sticky, convert, then +1 exponent (exact: 31 bits
 * leave 7 spare below the 24-bit mantissa, so the sticky bit still decides the tie). */
LEAF uint32_t a2k_fpu_aeabi_ui2f(uint32_t v)
{
	__asm volatile(
		"cmp r0, #0\n"
		"blt 1f\n"
		SETUP(C_I2F) "str r3, [r2]\n str r0, [r2, #12]\n ldr r0, [r2, #8]\n" TEARDOWN
		"1:\n"
		"and r1, r0, #1\n"
		"orr r0, r1, r0, lsr #1\n"
		SETUP(C_I2F) "str r3, [r2]\n str r0, [r2, #12]\n ldr r0, [r2, #8]\n msr primask, ip\n"
		"add r0, r0, #0x00800000\n"
		"bx lr\n");
}

/* Round-to-nearest-even u64 to float bits; sign applied by the caller. */
static uint32_t u64_to_fbits(uint64_t v)
{
	uint32_t hi = (uint32_t)(v >> 32), mant, e;
	int n;

	if (!v) {
		return 0;
	}
	n = hi ? 63 - __builtin_clz(hi) : 31 - __builtin_clz((uint32_t)v);
	if (n <= 23) {
		mant = (uint32_t)v << (23 - n);
	} else {
		int sh = n - 23;
		uint64_t rem = v & ((1ULL << sh) - 1);
		uint64_t half = 1ULL << (sh - 1);

		mant = (uint32_t)(v >> sh);
		if (rem > half || (rem == half && (mant & 1U))) {
			mant++;
		}
	}
	e = (uint32_t)(127 + n) << 23;
	return e + (mant - (1U << 23));   /* a mantissa carry bumps the exponent */
}

/* 64-bit sources stay soft: the accelerator has only a signed 32-bit I2FP. */
uint32_t a2k_fpu_aeabi_ul2f(uint64_t v) { return u64_to_fbits(v); }
uint32_t a2k_fpu_aeabi_l2f(int64_t v)
{
	return v < 0 ? u64_to_fbits(0ULL - (uint64_t)v) | 0x80000000U : u64_to_fbits((uint64_t)v);
}

/* FPUEN before any float op can run: SYS_INIT EARLY precedes every driver and thread (no float code before it). */
static int fpu_clk_early(void)
{
	SET_BIT(RCC->AHBENR, 1U << 3);
	return 0;
}
SYS_INIT(fpu_clk_early, EARLY, 0);

#ifdef CONFIG_AW2_FPU_AEABI
ALIAS(__aeabi_fadd, a2k_fpu_aeabi_fadd);
ALIAS(__aeabi_fsub, a2k_fpu_aeabi_fsub);
ALIAS(__aeabi_frsub, a2k_fpu_aeabi_frsub);
ALIAS(__aeabi_fmul, a2k_fpu_aeabi_fmul);
ALIAS(__aeabi_fdiv, a2k_fpu_aeabi_fdiv);
ALIAS(__aeabi_i2f, a2k_fpu_aeabi_i2f);
ALIAS(__aeabi_ui2f, a2k_fpu_aeabi_ui2f);
ALIAS(__aeabi_ul2f, a2k_fpu_aeabi_ul2f);
ALIAS(__aeabi_l2f, a2k_fpu_aeabi_l2f);
ALIAS(__addsf3, a2k_fpu_aeabi_fadd);
ALIAS(__subsf3, a2k_fpu_aeabi_fsub);
ALIAS(__mulsf3, a2k_fpu_aeabi_fmul);
ALIAS(__divsf3, a2k_fpu_aeabi_fdiv);
ALIAS(__floatsisf, a2k_fpu_aeabi_i2f);
ALIAS(__floatunsisf, a2k_fpu_aeabi_ui2f);
ALIAS(__floatundisf, a2k_fpu_aeabi_ul2f);
ALIAS(__floatdisf, a2k_fpu_aeabi_l2f);
#endif
