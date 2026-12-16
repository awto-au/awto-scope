/* Strong __aeabi_* float replacements on the FPU accelerator. awto-2000#284, UM ch.30.
 * libgcc groups: _addsubsf3 = fadd fsub frsub i2f ui2f l2f ul2f; _muldivsf3 = fmul fdiv.
 * A touched group is replaced whole, else the libgcc object is pulled and the link has duplicates.
 * Built -fno-lto (CMakeLists.txt); integer types only, so no float op can recurse here. */
#include <stdint.h>
#include <zephyr/sys/util.h>
#include "a2k_board/fpu_lean.h"

#if defined(CONFIG_AW2_FPU_AEABI_READ_IMM)
#define RM A2K_FPU_RM_IMM
#elif defined(CONFIG_AW2_FPU_AEABI_READ_NOP)
#define RM A2K_FPU_RM_NOP
#else
#define RM A2K_FPU_RM_POLL
#endif
#define NOPS CONFIG_AW2_FPU_AEABI_NOPS
#define DIV_RM (IS_ENABLED(CONFIG_AW2_FPU_AEABI_DIV_POLL) ? A2K_FPU_RM_POLL : RM)

#define ALIAS(name, target) extern __typeof__(target) name __attribute__((alias(#target)))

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

#ifndef CONFIG_AW2_FPU_AEABI_MULDIV_ONLY
uint32_t __aeabi_fadd(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_SUM, a, b, RM, NOPS); }
uint32_t __aeabi_fsub(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_SUB, a, b, RM, NOPS); }
uint32_t __aeabi_frsub(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_SUB, b, a, RM, NOPS); }
uint32_t __aeabi_i2f(int32_t v) { return a2k_fpu_lean_i2f_bits(v, RM, NOPS); }
ALIAS(__addsf3, __aeabi_fadd);
ALIAS(__subsf3, __aeabi_fsub);
ALIAS(__floatsisf, __aeabi_i2f);

/* Unsigned and 64-bit conversions stay soft: the accelerator has only a signed 32-bit I2FP. */
uint32_t __aeabi_ui2f(uint32_t v) { return u64_to_fbits(v); }
uint32_t __aeabi_ul2f(uint64_t v) { return u64_to_fbits(v); }
uint32_t __aeabi_l2f(int64_t v)
{
	return v < 0 ? u64_to_fbits(0ULL - (uint64_t)v) | 0x80000000U : u64_to_fbits((uint64_t)v);
}
ALIAS(__floatunsisf, __aeabi_ui2f);
ALIAS(__floatundisf, __aeabi_ul2f);
ALIAS(__floatdisf, __aeabi_l2f);
#endif

uint32_t __aeabi_fmul(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_PRDCT, a, b, RM, NOPS); }
uint32_t __aeabi_fdiv(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_DIV, a, b, DIV_RM, NOPS); }
ALIAS(__mulsf3, __aeabi_fmul);
ALIAS(__divsf3, __aeabi_fdiv);
