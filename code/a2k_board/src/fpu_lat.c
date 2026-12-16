/* `fpulat`: raw bus-access and op latency of the FPU accelerator vs SRAM, RCC and soft-float (awto-2000#284).
 * Each row: 16 unrolled accesses/ops with IRQs locked, DWT cycles / 16, empty-window overhead subtracted. */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <soc.h>
#include "a2k_board/fpu.h"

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
	TIME("soft fadd", s_fr = s_fa + s_fb;);
	TIME("soft fmul", s_fr = s_fa * s_fb;);
	TIME("soft fdiv", s_fr = s_fa / s_fb;);
	irq_unlock(key);
	for (size_t k = 0; k < nres; k++) {
		uint32_t d = res[k].dt - ovh;

		shell_print(sh, "%-24s %3u.%02u cy", res[k].nm, d / 16U, (d % 16U) * 100U / 16U);
	}
	shell_print(sh, "overhead %u cy subtracted; FPUPSC %s", ovh, i.psc_div2 ? "/2" : "/1");
	(void)sink;
	return 0;
}

SHELL_CMD_REGISTER(fpulat, NULL, "FPU bus/op latency vs sram/rcc/soft-float", cmd_lat);
