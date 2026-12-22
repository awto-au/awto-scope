/* `fpu ieee [n]`: the a2k_fpu_aeabi_* leaves vs libgcc's own objects (renamed copies), bit for bit and in cycles. awto-2000#284 */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a2k_board/fpu.h"
#include "a2k_board/fpu_lean.h"

#define NOPS_ 9
#define NCLS  3
#define N_DEF 2000
#define N_MAX 50000
#define NTIME 64

enum { C_NAN, C_INF, C_DEN, C_ULP1, C_ZSIGN, C_OTHER, NCAT };
static const char *const cat_name[NCAT] = { "nan-vs-num", "inf", "denorm/flush", "1ulp", "zero-sign", "other" };
static const char *const cls_name[NCLS] = { "full", "normal", "edge" };

typedef uint32_t (*fn2)(uint32_t, uint32_t);   /* 64-bit sources: a = low word, b = high word (AAPCS r0, r1) */
enum kind { K_F2, K_I1, K_I64 };

struct op {
	const char *name;
	enum kind kind;
	fn2 soft, lean;
};

#define OP(nm, k, soft, lean) { nm, k, (fn2)(soft), (fn2)(lean) }
static const struct op ops[NOPS_] = {
	OP("fadd", K_F2, a2k_soft___aeabi_fadd, a2k_fpu_aeabi_fadd),
	OP("fsub", K_F2, a2k_soft___aeabi_fsub, a2k_fpu_aeabi_fsub),
	OP("frsub", K_F2, a2k_soft___aeabi_frsub, a2k_fpu_aeabi_frsub),
	OP("fmul", K_F2, a2k_soft___aeabi_fmul, a2k_fpu_aeabi_fmul),
	OP("fdiv", K_F2, a2k_soft___aeabi_fdiv, a2k_fpu_aeabi_fdiv),
	OP("i2f", K_I1, a2k_soft___aeabi_i2f, a2k_fpu_aeabi_i2f),
	OP("ui2f", K_I1, a2k_soft___aeabi_ui2f, a2k_fpu_aeabi_ui2f),
	OP("ul2f", K_I64, a2k_soft___aeabi_ul2f, a2k_fpu_aeabi_ul2f),
	OP("l2f", K_I64, a2k_soft___aeabi_l2f, a2k_fpu_aeabi_l2f),
};

static uint32_t nop_fn(uint32_t a, uint32_t b) { return a ^ b; }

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

static void check(const struct op *o, uint32_t a, uint32_t b, int cls)
{
	uint32_t ref = o->soft(a, b), got = o->lean(a, b);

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

/* Integer source with a random magnitude: 0..31 bits */
static uint32_t rnd_int(void) { return xs() >> (xs() & 31U); }

static void gen_normal(const struct op *o, uint32_t i, uint32_t *a, uint32_t *b)
{
	if (o->kind == K_F2) {
		uint32_t ea = 97U + xs() % 61U, eb = 97U + xs() % 61U;

		*a = (xs() & 0x80000000U) | (ea << 23) | (xs() & 0x7fffffU);
		*b = (xs() & 0x80000000U) | (eb << 23) | (xs() & 0x7fffffU);
		if (!(i & 7U)) {
			*b = *a ^ 0x80000000U;   /* x + (-x), x - x */
		}
	} else if (o->kind == K_I1) {
		*a = rnd_int();
		*b = 0;
	} else {
		uint32_t lo = rnd_int(), hi = rnd_int();

		*a = lo;
		*b = (xs() & 1U) ? hi : (hi >> 8) >> (xs() & 7U);   /* 64-bit magnitudes, many above 2^53 */
	}
}

static void run_op(const struct shell *sh, const struct op *o, uint32_t n)
{
	uint32_t exp0 = a2k_fpu_lean_expiries;

	memset(&st, 0, sizeof(st));
	s_rng = 0x2545F491U + (uint32_t)(o - ops);   /* the same inputs on every run of an op */
	for (uint32_t i = 0; i < n; i++) {
		uint32_t a = xs(), b = o->kind == K_F2 || o->kind == K_I64 ? xs() : 0;

		if (o->kind == K_I64) {
			b = (xs() & 1U) ? b : 0;   /* include 32-bit-range 64-bit values */
		}
		check(o, a, b, 0);
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t a, b;

		gen_normal(o, i, &a, &b);
		check(o, a, b, 1);
	}
	if (o->kind == K_F2) {
		for (size_t i = 0; i < ARRAY_SIZE(edge_f); i++) {
			for (size_t j = 0; j < ARRAY_SIZE(edge_f); j++) {
				check(o, edge_f[i], edge_f[j], 2);
			}
		}
	} else if (o->kind == K_I1) {
		for (size_t i = 0; i < ARRAY_SIZE(edge_i); i++) {
			check(o, edge_i[i], 0, 2);
			check(o, -edge_i[i], 0, 2);
		}
	} else {
		for (size_t i = 0; i < ARRAY_SIZE(edge_i); i++) {
			for (size_t j = 0; j < ARRAY_SIZE(edge_i); j++) {
				check(o, edge_i[i], edge_i[j], 2);   /* every low/high word pairing */
			}
		}
	}
	shell_print(sh, "%-5s n=%u mismatch=%u [%s %u, %s %u, %s %u, %s %u, %s %u, %s %u] by input %s %u %s %u %s %u; "
		    "both-NaN with different payload/sign (counted equal) %u; spin expiries %u",
		    o->name, st.n, st.mism, cat_name[0], st.cat[0], cat_name[1], st.cat[1], cat_name[2], st.cat[2],
		    cat_name[3], st.cat[3], cat_name[4], st.cat[4], cat_name[5], st.cat[5], cls_name[0], st.by_cls[0],
		    cls_name[1], st.by_cls[1], cls_name[2], st.by_cls[2], st.nan_pay, a2k_fpu_lean_expiries - exp0);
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

/* Same harness for both: an indirect call per op, empty-call baseline subtracted. */
static void run_cycles(const struct shell *sh)
{
	shell_print(sh, "cycles per op (DWT, avg of %d normal-range inputs, indirect call included, empty-call baseline subtracted)",
		    NTIME);
	for (int k = 0; k < NOPS_; k++) {
		const struct op *o = &ops[k];

		s_rng = 0x9E3779B9U + (uint32_t)k;
		for (int i = 0; i < NTIME; i++) {
			uint32_t a, b;

			gen_normal(o, (uint32_t)i, &a, &b);
			s_ta[i] = a;
			s_tb[i] = b;
		}
		uint32_t base = time_fn(nop_fn);
		uint32_t soft = time_fn(o->soft) - base, lean = time_fn(o->lean) - base;

		shell_print(sh, "%-5s soft %u  lean %u", o->name, soft, lean);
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
#ifdef CONFIG_AW2_FPU_AEABI
	extern uint32_t __aeabi_fadd(uint32_t, uint32_t), __aeabi_fdiv(uint32_t, uint32_t);

	shell_print(sh, "override bound: __aeabi_fadd %s a2k_fpu_aeabi_fadd, __aeabi_fdiv %s a2k_fpu_aeabi_fdiv",
		    (void *)__aeabi_fadd == (void *)a2k_fpu_aeabi_fadd ? "==" : "!=",
		    (void *)__aeabi_fdiv == (void *)a2k_fpu_aeabi_fdiv ? "==" : "!=");
#else
	shell_print(sh, "AW2_FPU_AEABI off: lean = the a2k_fpu_aeabi_* leaves, not bound to __aeabi_*");
#endif
	shell_print(sh, "fpu ieee: %u full + %u normal-range random + edge set per op, a2k_fpu_aeabi_* vs libgcc copies",
		    s_job.n, s_job.n);
	for (int k = 0; k < NOPS_; k++) {
		run_op(sh, &ops[k], s_job.n);
	}
	run_cycles(sh);
	a2k_fpu_info(&inf);
	shell_print(sh, "done; total lean spin expiries %u (limit %u iterations)", inf.lean_expiries,
		    A2K_FPU_LEAN_SPIN_ITERS);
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
	/* Per input: 9 ops x (soft + lean), each op bounded (code-facts-board.md); x1.25; (2n + 2000) inputs incl. edge sets;
	 * plus 5 s of UART print time. Expiry: k_thread_join returns -EAGAIN. */
	return k_thread_join(&s_ieee_thr, K_MSEC(5000 + (uint64_t)(2 * n + 2000) * 45 / 1000));
}
