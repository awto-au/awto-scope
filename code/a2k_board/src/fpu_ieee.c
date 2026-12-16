/* `fpu ieee [n]`: lean accelerator ops vs the libgcc soft-float result, bit for bit. awto-2000#284 */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a2k_board/fpu.h"
#include "a2k_board/fpu_lean.h"

#define NOPS_ 5
#define NMODE 6
#define NCLS  3
#define N_DEF 2000
#define N_MAX 50000
#define NTIME 64

enum { C_NAN, C_INF, C_DEN, C_ULP1, C_ZSIGN, C_OTHER, NCAT };
static const char *const cat_name[NCAT] = { "nan-vs-num", "inf", "denorm/flush", "1ulp", "zero-sign", "other" };
static const char *const cls_name[NCLS] = { "full", "normal", "edge" };
static const char *const op_name[NOPS_] = { "fadd", "fsub", "fmul", "fdiv", "i2f" };

typedef uint32_t (*fn2)(uint32_t, uint32_t);

/* Soft references: volatile operands keep the compiler from folding, so the libgcc helper runs. */
static uint32_t soft_add(uint32_t a, uint32_t b) { volatile float x = a2k_u2f(a), y = a2k_u2f(b); return a2k_f2u(x + y); }
static uint32_t soft_sub(uint32_t a, uint32_t b) { volatile float x = a2k_u2f(a), y = a2k_u2f(b); return a2k_f2u(x - y); }
static uint32_t soft_mul(uint32_t a, uint32_t b) { volatile float x = a2k_u2f(a), y = a2k_u2f(b); return a2k_f2u(x * y); }
static uint32_t soft_div(uint32_t a, uint32_t b) { volatile float x = a2k_u2f(a), y = a2k_u2f(b); return a2k_f2u(x / y); }
static uint32_t soft_i2f(uint32_t a, uint32_t b) { volatile int32_t x = (int32_t)a; return a2k_f2u((float)x); }
static uint32_t nop_fn(uint32_t a, uint32_t b) { return a ^ b; }
static const fn2 soft_fn[NOPS_] = { soft_add, soft_sub, soft_mul, soft_div, soft_i2f };

struct mode {
	const char *name;
	fn2 fn[NOPS_];
};

#define MODE_FNS(tag, rm, nn) \
	static uint32_t add_##tag(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_SUM, a, b, rm, nn); } \
	static uint32_t sub_##tag(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_SUB, a, b, rm, nn); } \
	static uint32_t mul_##tag(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_PRDCT, a, b, rm, nn); } \
	static uint32_t div_##tag(uint32_t a, uint32_t b) { return a2k_fpu_lean_bin(A2K_FPU_DIV, a, b, rm, nn); } \
	static uint32_t i2f_##tag(uint32_t a, uint32_t b) { return a2k_fpu_lean_i2f_bits((int32_t)a, rm, nn); }
#define MODE_ROW(tag, nm) { nm, { add_##tag, sub_##tag, mul_##tag, div_##tag, i2f_##tag } }

MODE_FNS(imm, A2K_FPU_RM_IMM, 0)
MODE_FNS(n1, A2K_FPU_RM_NOP, 1)
MODE_FNS(n2, A2K_FPU_RM_NOP, 2)
MODE_FNS(n3, A2K_FPU_RM_NOP, 3)
MODE_FNS(n5, A2K_FPU_RM_NOP, 5)
MODE_FNS(poll, A2K_FPU_RM_POLL, 0)

static const struct mode modes[NMODE] = {
	MODE_ROW(imm, "imm"), MODE_ROW(n1, "nop1"), MODE_ROW(n2, "nop2"),
	MODE_ROW(n3, "nop3"), MODE_ROW(n5, "nop5"), MODE_ROW(poll, "poll"),
};

static const uint32_t edge_f[] = {
	0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc00000, 0xff800001,
	0x00000001, 0x80000001, 0x00000003, 0x007fffff, 0x807fffff, 0x00400000, 0x00800000, 0x80800000,
	0x7f7fffff, 0xff7fffff, 0x7f000000, 0x3f800000, 0xbf800000, 0x3f800001, 0x3f7fffff, 0x33800000,
	0x34000000, 0x3f000000, 0x40000000, 0x40400000, 0xc0400000, 0x40490fdb, 0x41200000, 0xc1200000,
	0x3dcccccd, 0x0da24260, 0x7149f2ca, 0x4b800000, 0x4b800001, 0x4effffff, 0x4f000000,
};
static const uint32_t edge_i[] = {
	0, 1, 0xffffffffU, 0x80000000U, 0x7fffffffU, 0x01000000, 0x01000001, 0x01000002, 0x01000003, 0x02000001,
	0x02000003, 0x7fffffc0, 0x7fffffbf, 0x7fffffc1, 0x7fffff80, 0xfeffffffU, 0x80000001U, 0x00ffffff,
};

static uint32_t s_rng;

static uint32_t xs(void)
{
	s_rng ^= s_rng << 13;
	s_rng ^= s_rng >> 17;
	s_rng ^= s_rng << 5;
	return s_rng;
}

static bool is_nan(uint32_t x) { return (x & 0x7fffffffU) > 0x7f800000U; }

static int classify(uint32_t ref, uint32_t got)
{
	uint32_t mr = ref & 0x7fffffffU, mg = got & 0x7fffffffU;

	if (is_nan(ref) || is_nan(got)) {
		return C_NAN;
	}
	if (mr == 0x7f800000U || mg == 0x7f800000U) {
		return C_INF;
	}
	if (!mr && !mg) {
		return C_ZSIGN;
	}
	if (mr < 0x00800000U || mg < 0x00800000U) {
		return C_DEN;
	}
	if ((ref ^ got) >> 31 == 0 && (mr > mg ? mr - mg : mg - mr) == 1) {
		return C_ULP1;
	}
	return C_OTHER;
}

struct ex {
	uint32_t a, b, ref, got;
	uint8_t cls;
};

static struct {
	uint32_t n, mism, nan_pay, cat[NCAT], by_cls[NCLS], nex;
	struct ex ex[3];
} st;

static void check(int op, const struct mode *m, uint32_t a, uint32_t b, int cls)
{
	uint32_t ref = soft_fn[op](a, b), got = m->fn[op](a, b);

	st.n++;
	if (ref == got) {
		return;
	}
	if (is_nan(ref) && is_nan(got)) {
		st.nan_pay += 1;
		return;
	}
	st.mism++;
	st.cat[classify(ref, got)]++;
	st.by_cls[cls]++;
	if (st.nex < 3) {
		st.ex[st.nex++] = (struct ex){ a, b, ref, got, (uint8_t)cls };
	}
}

static void run_mode(const struct shell *sh, int op, const struct mode *m, uint32_t n)
{
	uint32_t exp0 = a2k_fpu_lean_expiries;
	bool one = (op == 4);

	memset(&st, 0, sizeof(st));
	s_rng = 0x2545F491U + (uint32_t)op;   /* same inputs for every mode of an op */
	for (uint32_t i = 0; i < n; i++) {
		check(op, m, xs(), one ? 0 : xs(), 0);
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t a, b;

		if (one) {
			a = xs() >> (xs() & 31U);
			b = 0;
		} else {
			uint32_t ea = 97U + xs() % 61U, eb = 97U + xs() % 61U;

			a = (xs() & 0x80000000U) | (ea << 23) | (xs() & 0x7fffffU);
			b = (xs() & 0x80000000U) | (eb << 23) | (xs() & 0x7fffffU);
			if (!(i & 7U)) {
				b = a ^ 0x80000000U;   /* x + (-x), x - x */
			}
		}
		check(op, m, a, b, 1);
	}
	if (one) {
		for (size_t i = 0; i < ARRAY_SIZE(edge_i); i++) {
			check(op, m, edge_i[i], 0, 2);
			check(op, m, -edge_i[i], 0, 2);
		}
	} else {
		for (size_t i = 0; i < ARRAY_SIZE(edge_f); i++) {
			for (size_t j = 0; j < ARRAY_SIZE(edge_f); j++) {
				check(op, m, edge_f[i], edge_f[j], 2);
			}
		}
	}
	shell_print(sh, "%-5s %-5s n=%u mismatch=%u [%s %u, %s %u, %s %u, %s %u, %s %u, %s %u] by input %s %u %s %u %s %u; "
		    "both-NaN with different payload/sign (counted equal) %u; poll expiries %u",
		    op_name[op], m->name, st.n, st.mism, cat_name[0], st.cat[0], cat_name[1], st.cat[1], cat_name[2],
		    st.cat[2], cat_name[3], st.cat[3], cat_name[4], st.cat[4], cat_name[5], st.cat[5], cls_name[0],
		    st.by_cls[0], cls_name[1], st.by_cls[1], cls_name[2], st.by_cls[2], st.nan_pay,
		    a2k_fpu_lean_expiries - exp0);
	for (uint32_t k = 0; k < st.nex; k++) {
		shell_print(sh, "    e%u [%s] a=%08x b=%08x soft=%08x lean=%08x", k, cls_name[st.ex[k].cls], st.ex[k].a,
			    st.ex[k].b, st.ex[k].ref, st.ex[k].got);
	}
}

static uint32_t s_ta[NTIME], s_tb[NTIME], s_sink;

static uint32_t time_fn(fn2 f)
{
	unsigned int key = irq_lock();
	uint32_t c0 = a2k_fpu_cycles(), s = 0;

	for (int i = 0; i < NTIME; i++) {
		s ^= f(s_ta[i], s_tb[i]);
	}
	uint32_t c1 = a2k_fpu_cycles();

	irq_unlock(key);
	s_sink ^= s;
	return (c1 - c0) / NTIME;
}

static void run_cycles(const struct shell *sh)
{
	shell_print(sh, "cycles per op (DWT, avg of %d normal-range inputs, indirect call included, empty-call baseline subtracted)",
		    NTIME);
	for (int op = 0; op < NOPS_; op++) {
		char line[160];
		int len;

		s_rng = 0x9E3779B9U + (uint32_t)op;
		for (int i = 0; i < NTIME; i++) {
			s_ta[i] = ((xs() & 0x80000000U) | ((97U + xs() % 61U) << 23) | (xs() & 0x7fffffU));
			s_tb[i] = op == 4 ? 0 : ((xs() & 0x80000000U) | ((97U + xs() % 61U) << 23) | (xs() & 0x7fffffU));
			if (op == 4) {
				s_ta[i] = xs() >> (xs() & 31U);
			}
		}
		uint32_t base = time_fn(nop_fn);

		len = snprintf(line, sizeof(line), "%-5s soft %u", op_name[op], time_fn(soft_fn[op]) - base);
		for (int m = 0; m < NMODE; m++) {
			len += snprintf(line + len, sizeof(line) - len, "  %s %u", modes[m].name,
					time_fn(modes[m].fn[op]) - base);
		}
		shell_print(sh, "%s", line);
	}
}

static void fp2i_check(const struct shell *sh)
{
	static const uint32_t v[] = { 0x40200000, 0x40600000, 0xc0200000, 0x3effffff, 0x4f000000 };
	static const char *const nm[] = { "2.5", "3.5", "-2.5", "0.49999997", "2^31" };

	shell_print(sh, "FP2I directed (hw result / soft (int32)x; for the record, __aeabi_f2iz stays soft)");
	for (size_t i = 0; i < ARRAY_SIZE(v); i++) {
		struct a2k_fpu_res r = { 0 };
		volatile float x = a2k_u2f(v[i]);
		int rc = a2k_fpu_op1(A2K_FPU_FP2I, v[i], 0, &r);
		int32_t soft = (int32_t)x;

		shell_print(sh, "  %-10s hw %d (0x%08x ists 0x%03x rc %d)  soft %d", nm[i], (int32_t)r.raw, r.raw,
			    r.ists, rc, soft);
	}
}

static struct {
	const struct shell *sh;
	uint32_t n;
} s_job;

static void ieee_thread(void *a, void *b, void *c)
{
	const struct shell *sh = s_job.sh;
	struct a2k_fpu_info inf;

	if (a2k_fpu_info(&inf)) {
		shell_error(sh, "fpu: init failed");
		return;
	}
	fp2i_check(sh);
	if (IS_ENABLED(CONFIG_AW2_FPU_AEABI)) {
		shell_error(sh, "AW2_FPU_AEABI=y: soft reference would be the lean path; build with it off for `fpu ieee`");
		return;
	}
	shell_print(sh, "fpu ieee: %u full + %u normal-range random + edge set per op and mode, lean vs libgcc", s_job.n,
		    s_job.n);
	for (int op = 0; op < NOPS_; op++) {
		for (int m = 0; m < NMODE; m++) {
			run_mode(sh, op, &modes[m], s_job.n);
		}
	}
	run_cycles(sh);
	a2k_fpu_info(&inf);
	shell_print(sh, "done; total lean poll expiries %u (limit %u iterations)", inf.lean_expiries,
		    A2K_FPU_LEAN_POLL_ITERS);
}

K_THREAD_STACK_DEFINE(s_ieee_stack, 2048);
static struct k_thread s_ieee_thr;

int a2k_fpu_ieee_cmd(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t n = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : N_DEF;

	if (n < 1 || n > N_MAX) {
		shell_error(sh, "n must be 1..%u", N_MAX);
		return -EINVAL;
	}
	s_job.sh = sh;
	s_job.n = n;
	k_thread_create(&s_ieee_thr, s_ieee_stack, K_THREAD_STACK_SIZEOF(s_ieee_stack), ieee_thread, NULL, NULL, NULL,
			K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(&s_ieee_thr, "fpu_ieee");
	/* Per input: 5 ops x 6 modes x (soft + lean) <= ~10 us each = 300 us; x1.25; plus 5 s of UART print time. */
	return k_thread_join(&s_ieee_thr, K_MSEC(5000 + (uint64_t)(2 * n + 1500) * 375 / 1000));
}
