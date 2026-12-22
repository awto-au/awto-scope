/* Driver for the APM32F103xDxE FPU accelerator at 0x40024000 (UM ch.30, p.449-455). awto-2000#284 */
#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <soc.h>
#include <errno.h>
#include "a2k_board/fpu.h"
#include "a2k_board/fpu_lean.h"

LOG_MODULE_REGISTER(a2k_fpu, LOG_LEVEL_INF);

#define FPU_NODE DT_NODELABEL(fpu)

BUILD_ASSERT(DT_NODE_HAS_STATUS(FPU_NODE, okay), "fpu node disabled");

/* Register offsets, UM Table 147 p.452 */
struct fpu_regs {
	volatile uint32_t ctrl, ists, fpo, fpi1, fpi2, im;
};
#define FPU ((struct fpu_regs *)DT_REG_ADDR(FPU_NODE))

#define CTRL_STR       1U
#define CTRL_OP(x)     ((uint32_t)(x) << 1)
#define CTRL_ITER(x)   ((uint32_t)(x) << 6)   /* ITERTION[7:6], INVSQRT accuracy, UM p.450 and p.453 */
#define CTRL_NLEN(x)   ((uint32_t)(x) << 8)   /* nLEN[11:8] */
#define ISTS_FLAGS     0x0FFFU
#define RCM_CFG_FPUPSC (1U << 27)             /* UM p.67 */

static const struct stm32_pclken fpu_pclken = STM32_CLOCK_INFO(0, FPU_NODE);

bool a2k_fpu_ready;
uint32_t a2k_fpu_lean_expiries;
static bool s_dwt;
#define s_ready a2k_fpu_ready
static int s_nlen_adj, s_clear_mode;
static uint32_t s_timeouts;

uint32_t a2k_fpu_cycles(void)
{
	return s_dwt ? DWT->CYCCNT : k_cycle_get_32();
}

static void cyc_init(void)
{
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	/* an absent or gated DWT reads back a frozen counter */
	uint32_t a = DWT->CYCCNT;

	for (volatile int i = 0; i < 8; i++) {
	}
	s_dwt = DWT->CYCCNT != a;
}

static int fpu_init(void)
{
	const struct device *rcc = DEVICE_DT_GET(DT_NODELABEL(rcc));
	int rc;

	cyc_init();
	rc = clock_control_on(rcc, (clock_control_subsys_t)&fpu_pclken);
	if (rc) {
		LOG_ERR("clock on: %d", rc);
		return rc;
	}
	/* FPUPSC /1: UM p.67 sets no frequency limit for it at the HCLK in use */
	if (IS_ENABLED(CONFIG_AW2_FPU_CLK_DIV2)) {
		SET_BIT(RCC->CFGR, RCM_CFG_FPUPSC);
	} else {
		CLEAR_BIT(RCC->CFGR, RCM_CFG_FPUPSC);
	}
	s_ready = true;
	return 0;
}

/* Driver init after the RCC driver; the override has already set FPUEN at EARLY (a2k_fpu_aeabi.c). */
static int fpu_sysinit(void)
{
	return fpu_init();
}
SYS_INIT(fpu_sysinit, PRE_KERNEL_1, 40);
BUILD_ASSERT(CONFIG_CLOCK_CONTROL_INIT_PRIORITY < 40, "FPU init must follow the clock driver");

/* The manual does not say how DONE and the flags clear: try write-0, then write-1. */
static int clear_ists(void)
{
	if (!(FPU->ists & ISTS_FLAGS)) {
		return 0;
	}
	FPU->ists = 0;
	if (!(FPU->ists & ISTS_FLAGS)) {
		s_clear_mode = 1;
		return 0;
	}
	FPU->ists = ISTS_FLAGS;
	if (!(FPU->ists & ISTS_FLAGS)) {
		s_clear_mode = 2;
		return 0;
	}
	s_clear_mode = -1;
	return -EIO;
}

static int begin(enum a2k_fpu_op op, uint8_t iter, uint8_t nlen)
{
	if (!s_ready && fpu_init()) {
		return -ENODEV;
	}
	if (clear_ists()) {
		LOG_ERR("op %u: ISTS not clearable, 0x%03x", op, FPU->ists);
		return -EIO;
	}
	FPU->ctrl = CTRL_STR | CTRL_OP(op) | CTRL_ITER(iter & 3U) | CTRL_NLEN(nlen);
	return 0;
}

static int finish(enum a2k_fpu_op op, struct a2k_fpu_res *r)
{
	const uint32_t limit = CONFIG_AW2_FPU_TIMEOUT_CYCLES;
	uint32_t t0 = a2k_fpu_cycles(), dt, st;

	do {
		st = FPU->ists;
		dt = a2k_fpu_cycles() - t0;
	} while (!((st & A2K_FPU_ISTS_DONE) && !(st & A2K_FPU_ISTS_BUSY)) && dt < limit);

	if (!((st & A2K_FPU_ISTS_DONE) && !(st & A2K_FPU_ISTS_BUSY))) {
		s_timeouts++;
		LOG_ERR("op %u: no DONE in %u cycles (limit %u), ists 0x%03x", op, dt, limit, st);
		return -ETIMEDOUT;
	}
	r->raw = FPU->fpo;
	r->ists = st;
	r->poll_cyc = dt;
	if (st & A2K_FPU_ISTS_INVALID) {
		return -EDOM;
	}
	if (st & A2K_FPU_ISTS_DIVBY0) {
		return -ERANGE;
	}
	return 0;
}

static int a2k_fpu_op1_locked(enum a2k_fpu_op op, uint32_t a, uint8_t iter, struct a2k_fpu_res *r)
{
	int rc = begin(op, iter, 0);

	if (rc) {
		return rc;
	}
	FPU->fpi1 = a;
	return finish(op, r);
}

static int a2k_fpu_op2_locked(enum a2k_fpu_op op, uint32_t a, uint32_t b, struct a2k_fpu_res *r)
{
	int rc = begin(op, 0, 0);

	if (rc) {
		return rc;
	}
	if (op == A2K_FPU_ATAN2) {   /* ATAN2(y,x) takes x in FPI1, y in FPI2 (bench, awto-2000#284) */
		uint32_t t = a;

		a = b;
		b = t;
	}
	FPU->fpi1 = a;
	FPU->fpi2 = b;
	return finish(op, r);
}

static int a2k_fpu_mac_locked(float p, float q, float s, struct a2k_fpu_res *r)
{
	int rc = begin(A2K_FPU_MAC, 0, 0);

	if (rc) {
		return rc;
	}
	FPU->fpi1 = a2k_f2u(p);
	FPU->fpi2 = a2k_f2u(q);
	FPU->fpi2 = a2k_f2u(s);
	return finish(A2K_FPU_MAC, r);
}

static int a2k_fpu_vec_locked(enum a2k_fpu_op op, const float *p, const float *q, uint8_t n, struct a2k_fpu_res *r)
{
	int nlen = n - 1 + s_nlen_adj;   /* nLEN = n-1: n stalls BUSY awaiting one more operand (awto-2000#284) */
	int rc;

	if (n < 1 || n > A2K_FPU_VEC_MAX || nlen < 0 || nlen > 15) {
		return -EINVAL;
	}
	if (op != A2K_FPU_SUM && op != A2K_FPU_SUMSQ && op != A2K_FPU_SUB && op != A2K_FPU_PRDCT &&
	    op != A2K_FPU_DOT) {
		return -EINVAL;
	}
	rc = begin(op, 0, nlen);
	if (rc) {
		return rc;
	}
	if (op == A2K_FPU_DOT) {
		for (uint8_t i = 0; i < n; i++) {   /* P0 Q0 P1 Q1 ..., UM p.452 */
			FPU->fpi1 = a2k_f2u(p[i]);
			FPU->fpi2 = a2k_f2u(q[i]);
		}
	} else {
		FPU->fpi1 = a2k_f2u(p[0]);          /* P0 to FPI1, P1..n-1 to FPI2, UM p.451-452 */
		for (uint8_t i = 1; i < n; i++) {
			FPU->fpi2 = a2k_f2u(p[i]);
		}
	}
	return finish(op, r);
}

/* The unit is shared with the __aeabi_* overrides (any context, ISRs included): an instrumented op holds IRQs
 * off from CTRL to FPO. Worst hold = the DONE timeout (AW2_FPU_TIMEOUT_CYCLES) plus the operand writes. */
int a2k_fpu_op1(enum a2k_fpu_op op, uint32_t a, uint8_t iter, struct a2k_fpu_res *r)
{
	int rc;
	unsigned int key;

	if (!s_ready && fpu_init()) {
		return -ENODEV;
	}
	key = irq_lock();
	rc = a2k_fpu_op1_locked(op, a, iter, r);
	irq_unlock(key);
	return rc;
}

int a2k_fpu_op2(enum a2k_fpu_op op, uint32_t a, uint32_t b, struct a2k_fpu_res *r)
{
	int rc;
	unsigned int key;

	if (!s_ready && fpu_init()) {
		return -ENODEV;
	}
	key = irq_lock();
	rc = a2k_fpu_op2_locked(op, a, b, r);
	irq_unlock(key);
	return rc;
}

int a2k_fpu_mac(float p, float q, float s, struct a2k_fpu_res *r)
{
	int rc;
	unsigned int key;

	if (!s_ready && fpu_init()) {
		return -ENODEV;
	}
	key = irq_lock();
	rc = a2k_fpu_mac_locked(p, q, s, r);
	irq_unlock(key);
	return rc;
}

int a2k_fpu_vec(enum a2k_fpu_op op, const float *p, const float *q, uint8_t n, struct a2k_fpu_res *r)
{
	int rc;
	unsigned int key;

	if (!s_ready && fpu_init()) {
		return -ENODEV;
	}
	key = irq_lock();
	rc = a2k_fpu_vec_locked(op, p, q, n, r);
	irq_unlock(key);
	return rc;
}

void a2k_fpu_set_nlen_adj(int adj)
{
	s_nlen_adj = adj;
}

int a2k_fpu_info(struct a2k_fpu_info *i)
{
	if (!s_ready && fpu_init()) {
		return -ENODEV;
	}
	i->clk_on = !!(RCC->AHBENR & (1U << 3));
	i->psc_div2 = !!(RCC->CFGR & RCM_CFG_FPUPSC);
	i->dwt = s_dwt;
	i->ists_clear_mode = s_clear_mode;
	i->nlen_adj = s_nlen_adj;
	i->timeout_cyc = CONFIG_AW2_FPU_TIMEOUT_CYCLES;
	i->timeouts = s_timeouts;
	i->lean_expiries = a2k_fpu_lean_expiries;
	return 0;
}
