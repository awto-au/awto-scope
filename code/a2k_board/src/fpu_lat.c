/* `fpulat`: raw bus-access and op latency of the FPU accelerator vs SRAM, RCC and soft-float (awto-2000#284).
 * Each row: 16 unrolled accesses/ops with IRQs locked, DWT cycles / 16, empty-window overhead subtracted. */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <soc.h>
#include "a2k_board/fpu.h"
#include "a2k_board/fpu_lean.h"

#define FPU_BASE  DT_REG_ADDR(DT_NODELABEL(fpu))
#define R(off)    (*(volatile uint32_t *)(FPU_BASE + (off)))
#define X4(s)     s s s s
#define X16(s)    X4(s) X4(s) X4(s) X4(s)
#define CTRL_SUM  (1U | (16U << 1) | (1U << 8))   /* SUM, nLEN 1 = 2 operands */
#define CTRL_DIV  (1U | (22U << 1))

static volatile uint32_t s_ram;
static volatile float s_fa = 1.2345f, s_fb = 6.789f;
static volatile float s_fr;

#define TIME(name, body)                                                     \
	do {                                                                  \
		uint32_t t0 = DWT->CYCCNT;                                    \
		X16(body)                                                     \
		res[nres].nm = name;                                          \
		res[nres++].dt = DWT->CYCCNT - t0;                            \
	} while (0)

#define NIN 16

struct lrow {
	const char *nm;
	enum a2k_fpu_op op;
	int kind;   /* 1 = one operand, 2 = two operands, 3 = sumsq n=4, 4 = dot n=4 */
	float (*lean1)(float);
	float (*lean2)(float, float);
};

static float l_sin(float x) { return a2k_fpu_sinf(x); }
static float l_cos(float x) { return a2k_fpu_cosf(x); }
static float l_tan(float x) { return a2k_fpu_tanf(x); }
static float l_asin(float x) { return a2k_fpu_asinf(x); }
static float l_acos(float x) { return a2k_fpu_acosf(x); }
static float l_atan(float x) { return a2k_fpu_atanf(x); }
static float l_isq(float x) { return a2k_fpu_invsqrtf(x); }
static float l_atan2(float y, float x) { return a2k_fpu_atan2f(y, x); }

/* Lean inline variants against the instrumented driver on the same inputs: result bits and cycles per call. */
static void lean_vs_driver(const struct shell *sh)
{
	static const struct lrow rows[] = {
		{ "sin", A2K_FPU_SIN, 1, l_sin, NULL }, { "cos", A2K_FPU_COS, 1, l_cos, NULL },
		{ "tan", A2K_FPU_TAN, 1, l_tan, NULL }, { "asin", A2K_FPU_ASIN, 1, l_asin, NULL },
		{ "acos", A2K_FPU_ACOS, 1, l_acos, NULL }, { "atan", A2K_FPU_ATAN, 1, l_atan, NULL },
		{ "invsqrt", A2K_FPU_INVSQRT, 1, l_isq, NULL }, { "atan2", A2K_FPU_ATAN2, 2, NULL, l_atan2 },
		{ "sumsq4", A2K_FPU_SUMSQ, 3, NULL, NULL }, { "dot4", A2K_FPU_DOT, 4, NULL, NULL },
	};
	static float in[NIN], in2[NIN];
	uint32_t expiries0 = a2k_fpu_lean_expiries;

	for (int i = 0; i < NIN; i++) {
		in[i] = 0.05f * (float)(i + 1);
		in2[i] = 0.9f - 0.05f * (float)i;
	}
	shell_print(sh, "lean vs driver, %d inputs 0.05..0.8: cycles per call, result-bit mismatches", NIN);
	for (size_t k = 0; k < ARRAY_SIZE(rows); k++) {
		const struct lrow *w = &rows[k];
		uint32_t lean_bits[NIN], drv_bits[NIN], t0, tl, td, mism = 0;
		struct a2k_fpu_res r;

		t0 = DWT->CYCCNT;
		for (int i = 0; i < NIN; i++) {
			float p[4] = { in[i], in2[i], in[i], in2[i] };

			lean_bits[i] = a2k_f2u(w->kind == 1 ? w->lean1(in[i]) : w->kind == 2 ? w->lean2(in[i], in2[i]) :
					       w->kind == 3 ? a2k_fpu_sumsqf(p, 4) : a2k_fpu_dotf(p, p, 4));
		}
		tl = DWT->CYCCNT - t0;
		t0 = DWT->CYCCNT;
		for (int i = 0; i < NIN; i++) {
			float p[4] = { in[i], in2[i], in[i], in2[i] };

			if (w->kind == 1) {
				a2k_fpu_op1(w->op, a2k_f2u(in[i]), w->op == A2K_FPU_INVSQRT ? 2 : 0, &r);
			} else if (w->kind == 2) {
				a2k_fpu_op2(w->op, a2k_f2u(in[i]), a2k_f2u(in2[i]), &r);
			} else {
				a2k_fpu_vec(w->op, p, p, 4, &r);
			}
			drv_bits[i] = r.raw;
		}
		td = DWT->CYCCNT - t0;
		for (int i = 0; i < NIN; i++) {
			mism += lean_bits[i] != drv_bits[i];
		}
		shell_print(sh, "  %-8s lean %3u  driver %3u  mismatch %u", w->nm, tl / NIN, td / NIN, mism);
	}
	shell_print(sh, "  lean spin expiries %u", a2k_fpu_lean_expiries - expiries0);
}

static int cmd_lat(const struct shell *sh, size_t argc, char **argv)
{
	struct a2k_fpu_info i;
	volatile uint32_t sink;
	uint32_t a = a2k_f2u(1.2345f), b = a2k_f2u(6.789f), ovh;
	struct { const char *nm; uint32_t dt; } res[16];
	size_t nres = 0;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	a2k_fpu_info(&i);   /* clock on */
	unsigned int key = irq_lock();
	uint32_t t0 = DWT->CYCCNT;

	ovh = DWT->CYCCNT - t0;
	TIME("ldr sram", sink = s_ram;);
	TIME("str sram", s_ram = 1;);
	TIME("ldr rcc cfgr (ahb)", sink = RCC->CFGR;);
	TIME("ldr fpu ists", sink = R(0x04););
	TIME("ldr fpu fpo", sink = R(0x08););
	TIME("str fpu im", R(0x14) = 0;);
	TIME("add: ctrl,fpi1,fpi2,fpo", R(0) = CTRL_SUM; R(0x0C) = a; R(0x10) = b; sink = R(0x08););
	TIME("div: +1 nop", R(0) = CTRL_DIV; R(0x0C) = a; R(0x10) = b; __asm volatile("nop"); sink = R(0x08););
	TIME("div: poll done", R(0) = CTRL_DIV; R(0x0C) = a; R(0x10) = b;
	     while (!(R(0x04) & A2K_FPU_ISTS_DONE)) {} sink = R(0x08););
	TIME("C a+b (volatile)", s_fr = s_fa + s_fb;);
	TIME("C a*b (volatile)", s_fr = s_fa * s_fb;);
	TIME("C a/b (volatile)", s_fr = s_fa / s_fb;);
	irq_unlock(key);
	for (size_t k = 0; k < nres; k++) {
		uint32_t d = res[k].dt - ovh;

		shell_print(sh, "%-24s %3u.%02u cy", res[k].nm, d / 16U, (d % 16U) * 100U / 16U);
	}
	shell_print(sh, "overhead %u cy subtracted; FPUPSC %s", ovh, i.psc_div2 ? "/2" : "/1");
	(void)sink;
	lean_vs_driver(sh);
	return 0;
}

SHELL_CMD_REGISTER(fpulat, NULL, "FPU bus/op latency vs sram/rcc/soft-float", cmd_lat);
