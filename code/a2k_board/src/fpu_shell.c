/* `fpu` shell: info | nlen | op <name> <args> | bench [op]. Accelerator vs soft-float, awto-2000#284.
 * Float results print as hex bits plus a hand-formatted decimal (no float printf in the image). */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/irq.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a2k_board/fpu.h"

#define N_MAX 8
#define REPS  3  /* best of REPS per input: first run warms flash prefetch */

static void fmt_f(char *b, size_t n, float x)
{
	uint32_t u = a2k_f2u(x);
	const char *sg = (u >> 31) ? "-" : "";
	float a = fabsf(x);
	int e = 0;
	uint32_t m;

	if ((u & 0x7f800000U) == 0x7f800000U) {
		snprintf(b, n, "%s%s", sg, (u & 0x7fffffU) ? "nan" : "inf");
		return;
	}
	if (a == 0.0f) {
		snprintf(b, n, "%s0", sg);
		return;
	}
	while (a >= 10.0f) {
		a /= 10.0f;
		e++;
	}
	while (a < 1.0f) {
		a *= 10.0f;
		e--;
	}
	m = (uint32_t)(a * 1000000.0f + 0.5f);
	if (m >= 10000000U) {
		m /= 10;
		e++;
	}
	snprintf(b, n, "%s%u.%06ue%+d", sg, m / 1000000U, m % 1000000U, e);
}

static const char *rc_str(int rc)
{
	switch (rc) {
	case 0: return "ok";
	case -EDOM: return "INVALID";
	case -ERANGE: return "DIVBY0";
	case -ETIMEDOUT: return "TIMEOUT";
	case -EIO: return "ISTS stuck";
	default: return "error";
	}
}

/* ---- soft-float references ---- */

struct tc { float a, b, c; };

static struct tc rd(const struct tc *c)  /* volatile read: no constant folding of the reference */
{
	const volatile struct tc *v = c;
	struct tc t = { v->a, v->b, v->c };

	return t;
}

static uint8_t s_iter;

static uint32_t s_sin(const struct tc *t) { return a2k_f2u(sinf(t->a)); }
static uint32_t s_cos(const struct tc *t) { return a2k_f2u(cosf(t->a)); }
static uint32_t s_atan2(const struct tc *t) { return a2k_f2u(atan2f(t->a, t->b)); }
static uint32_t s_atan2_alt(const struct tc *t) { return a2k_f2u(atan2f(t->b, t->a)); }
static uint32_t s_div(const struct tc *t) { return a2k_f2u(t->a / t->b); }
static uint32_t s_inv(const struct tc *t) { return a2k_f2u(1.0f / sqrtf(t->a)); }
static uint32_t s_mac(const struct tc *t) { return a2k_f2u(t->a * t->b + t->c); }
static uint32_t s_i2f(const struct tc *t) { return a2k_f2u((float)(int32_t)t->a); }
static uint32_t s_f2i(const struct tc *t) { return (uint32_t)(int32_t)t->a; }

static int a_sin(const struct tc *t, struct a2k_fpu_res *r) { return a2k_fpu_op1(A2K_FPU_SIN, a2k_f2u(t->a), 0, r); }
static int a_cos(const struct tc *t, struct a2k_fpu_res *r) { return a2k_fpu_op1(A2K_FPU_COS, a2k_f2u(t->a), 0, r); }
static int a_atan2(const struct tc *t, struct a2k_fpu_res *r)
{
	return a2k_fpu_op2(A2K_FPU_ATAN2, a2k_f2u(t->a), a2k_f2u(t->b), r);  /* (y, x): first operand y, assumed */
}
static int a_div(const struct tc *t, struct a2k_fpu_res *r)
{
	return a2k_fpu_op2(A2K_FPU_DIV, a2k_f2u(t->a), a2k_f2u(t->b), r);
}
static int a_inv(const struct tc *t, struct a2k_fpu_res *r)
{
	return a2k_fpu_op1(A2K_FPU_INVSQRT, a2k_f2u(t->a), s_iter, r);
}
static int a_mac(const struct tc *t, struct a2k_fpu_res *r) { return a2k_fpu_mac(t->a, t->b, t->c, r); }
static int a_i2f(const struct tc *t, struct a2k_fpu_res *r)
{
	return a2k_fpu_op1(A2K_FPU_I2FP, (uint32_t)(int32_t)t->a, 0, r);
}
static int a_f2i(const struct tc *t, struct a2k_fpu_res *r) { return a2k_fpu_op1(A2K_FPU_FP2I, a2k_f2u(t->a), 0, r); }

/* vector ops: inputs live in s_p/s_q, length in s_n */
static float s_p[A2K_FPU_VEC_MAX], s_q[A2K_FPU_VEC_MAX];
static uint8_t s_n;

static uint32_t s_sumsq(const struct tc *t)
{
	const volatile float *p = s_p;
	float s = 0.0f;

	for (uint8_t i = 0; i < s_n; i++) {
		s += p[i] * p[i];
	}
	return a2k_f2u(s);
}
static uint32_t s_dot(const struct tc *t)
{
	const volatile float *p = s_p, *q = s_q;
	float s = 0.0f;

	for (uint8_t i = 0; i < s_n; i++) {
		s += p[i] * q[i];
	}
	return a2k_f2u(s);
}
static int a_sumsq(const struct tc *t, struct a2k_fpu_res *r) { return a2k_fpu_vec(A2K_FPU_SUMSQ, s_p, NULL, s_n, r); }
static int a_dot(const struct tc *t, struct a2k_fpu_res *r) { return a2k_fpu_vec(A2K_FPU_DOT, s_p, s_q, s_n, r); }

/* ---- inputs ---- */

static const struct tc c_sincos[] = {
	{ 0.001f }, { 0.1f }, { 0.5f }, { 1.0f }, { 1.5707963f }, { 2.5f }, { 3.1415927f },
	{ -0.7f }, { 5.0f }, { 10.0f }, { -12.3f }, { 100.0f },
};
static const struct tc c_atan2[] = {
	{ 1, 1 }, { 1, -1 }, { -1, 1 }, { 0.5f, 2 }, { 2, 0.5f }, { 0, 1 }, { 1, 0 }, { -3, -4 },
	{ 100, 0.01f }, { 0.01f, 100 },
};
static const struct tc c_div[] = {
	{ 1, 3 }, { 22, 7 }, { -5, 0.3f }, { 1000, 7 }, { 1, 0.001f }, { 0.1f, 0.7f }, { 123456, 0.5f }, { 7, -9 },
};
static const struct tc c_inv[] = {
	{ 1 }, { 2 }, { 0.25f }, { 10 }, { 100 }, { 0.01f }, { 3.1415927f }, { 10000 }, { 0.0001f }, { 12345.6f },
};
static const struct tc c_mac[] = {
	{ 1, 2, 3 }, { 0.1f, 0.2f, 0.3f }, { -4, 5, 6 }, { 1000, 0.001f, 1 }, { 3.5f, -2.25f, 0.125f }, { 123.456f, 7.89f, -999 },
};
static const struct tc c_i2f[] = {
	{ 0 }, { 1 }, { -1 }, { 100 }, { -12345 }, { 1000000 }, { 16777216 }, { 2000000000 },
};
static const struct tc c_f2i[] = {
	{ 0.5f }, { 1.5f }, { -1.5f }, { 100.7f }, { -12345.6f }, { 1000000.0f }, { 2.5f }, { -0.5f },
};
static const struct tc c_vec[3] = { { 0 } };  /* only the count matters; data is s_p/s_q */

struct benchop {
	const char *name;
	const struct tc *cases;
	uint8_t ncase;
	int (*acc)(const struct tc *, struct a2k_fpu_res *);
	uint32_t (*soft)(const struct tc *);
	uint32_t (*alt)(const struct tc *);  /* swapped-argument reference, ATAN2 only */
	uint8_t kind;                        /* 0 float, 1 integer result */
	uint8_t iter;                        /* INVSQRT ITERTION */
	uint8_t vec_n;                       /* vector length, 0 = scalar */
};

static const struct benchop ops[] = {
	{ "sin", c_sincos, ARRAY_SIZE(c_sincos), a_sin, s_sin },
	{ "cos", c_sincos, ARRAY_SIZE(c_sincos), a_cos, s_cos },
	{ "atan2", c_atan2, ARRAY_SIZE(c_atan2), a_atan2, s_atan2, s_atan2_alt },
	{ "div", c_div, ARRAY_SIZE(c_div), a_div, s_div },
	{ "invsqrt0", c_inv, ARRAY_SIZE(c_inv), a_inv, s_inv, NULL, 0, 0 },
	{ "invsqrt1", c_inv, ARRAY_SIZE(c_inv), a_inv, s_inv, NULL, 0, 1 },
	{ "invsqrt2", c_inv, ARRAY_SIZE(c_inv), a_inv, s_inv, NULL, 0, 2 },
	{ "invsqrt3", c_inv, ARRAY_SIZE(c_inv), a_inv, s_inv, NULL, 0, 3 },
	{ "mac", c_mac, ARRAY_SIZE(c_mac), a_mac, s_mac },
	{ "i2fp", c_i2f, ARRAY_SIZE(c_i2f), a_i2f, s_i2f },
	{ "fp2i", c_f2i, ARRAY_SIZE(c_f2i), a_f2i, s_f2i, NULL, 1 },
	{ "sumsq4", c_vec, 1, a_sumsq, s_sumsq, NULL, 0, 0, 4 },
	{ "sumsq8", c_vec, 1, a_sumsq, s_sumsq, NULL, 0, 0, 8 },
	{ "sumsq15", c_vec, 1, a_sumsq, s_sumsq, NULL, 0, 0, 15 },
	{ "dot4", c_vec, 1, a_dot, s_dot, NULL, 0, 0, 4 },
	{ "dot8", c_vec, 1, a_dot, s_dot, NULL, 0, 0, 8 },
	{ "dot15", c_vec, 1, a_dot, s_dot, NULL, 0, 0, 15 },
};

static uint32_t s_ovh;  /* cost of one empty measurement */

static uint32_t ulp_diff(uint32_t a, uint32_t b)
{
	int64_t oa = ((int32_t)a < 0) ? -(int64_t)(a & 0x7fffffffU) : (int64_t)a;
	int64_t ob = ((int32_t)b < 0) ? -(int64_t)(b & 0x7fffffffU) : (int64_t)b;
	int64_t d = oa > ob ? oa - ob : ob - oa;

	return d > 0xffffffffLL ? 0xffffffffU : (uint32_t)d;
}

static uint32_t abs_e9(uint32_t a, uint32_t b)  /* |a - b| in 1e-9 units, saturating */
{
	float d = fabsf(a2k_u2f(a) - a2k_u2f(b)) * 1e9f;

	return (d >= 4e9f || d != d) ? 0xffffffffU : (uint32_t)d;
}

static void fill_vec(void)
{
	uint32_t x = 12345;

	for (int i = 0; i < A2K_FPU_VEC_MAX; i++) {  /* fixed LCG, values in [-2, 2) */
		x = x * 1664525U + 1013904223U;
		s_p[i] = ((int32_t)(x >> 8) / 8388608.0f) * 2.0f;
		x = x * 1664525U + 1013904223U;
		s_q[i] = ((int32_t)(x >> 8) / 8388608.0f) * 2.0f;
	}
}

static void bench_one(const struct shell *sh, const struct benchop *o)
{
	uint32_t amin = UINT32_MAX, amax = 0, smin = UINT32_MAX, smax = 0, ulp_max = 0, abs_max = 0, alt_max = 0;
	uint64_t asum = 0, ssum = 0;
	uint32_t poll_max = 0, flags = 0, errs = 0, mism = 0;
	int last_rc = 0;

	s_iter = o->iter;
	s_n = o->vec_n;
	for (uint8_t i = 0; i < o->ncase; i++) {
		struct tc t = rd(&o->cases[i]);
		struct a2k_fpu_res r = { 0 };
		uint32_t ab = UINT32_MAX, sb = UINT32_MAX, ref = 0;
		int rc = 0;

		for (int k = 0; k < REPS + 1; k++) {  /* k = 0 is the warm-up */
			unsigned int key = irq_lock();
			uint32_t c0 = a2k_fpu_cycles();

			rc = o->acc(&t, &r);
			uint32_t c1 = a2k_fpu_cycles();

			irq_unlock(key);
			if (k && c1 - c0 - s_ovh < ab) {
				ab = c1 - c0 - s_ovh;
			}
			key = irq_lock();
			c0 = a2k_fpu_cycles();
			ref = o->soft(&t);
			c1 = a2k_fpu_cycles();
			irq_unlock(key);
			if (k && c1 - c0 - s_ovh < sb) {
				sb = c1 - c0 - s_ovh;
			}
		}
		if (rc == -ETIMEDOUT || rc == -EIO || rc == -ENODEV) {
			errs++;
			last_rc = rc;
			continue;
		}
		if (rc) {
			last_rc = rc;
		}
		flags |= r.ists & 0xff0U & ~(A2K_FPU_ISTS_ZERO | A2K_FPU_ISTS_INEXACT);
		poll_max = MAX(poll_max, r.poll_cyc);
		amin = MIN(amin, ab); amax = MAX(amax, ab); asum += ab;
		smin = MIN(smin, sb); smax = MAX(smax, sb); ssum += sb;
		if (o->kind) {
			uint32_t d = (int32_t)r.raw > (int32_t)ref ? r.raw - ref : ref - r.raw;

			mism += (r.raw != ref);
			ulp_max = MAX(ulp_max, d);
		} else {
			ulp_max = MAX(ulp_max, ulp_diff(r.raw, ref));
			abs_max = MAX(abs_max, abs_e9(r.raw, ref));
			if (o->alt) {
				alt_max = MAX(alt_max, ulp_diff(r.raw, o->alt(&t)));
			}
		}
	}
	uint32_t n = o->ncase - errs;

	if (!n) {
		shell_print(sh, "%-9s FAILED %u/%u inputs (%s)", o->name, errs, o->ncase, rc_str(last_rc));
		return;
	}
	uint32_t aa = (uint32_t)(asum / n), sa = (uint32_t)(ssum / n);
	uint32_t x10 = aa ? (uint32_t)((uint64_t)sa * 10 / aa) : 0;

	shell_print(sh, "%-9s acc %u/%u/%u  soft %u/%u/%u  x%u.%u  poll<=%u", o->name, amin, aa, amax, smin, sa,
		    smax, x10 / 10, x10 % 10, poll_max);
	if (o->kind) {
		shell_print(sh, "          int result: %u/%u differ from (int32)x, max diff %u; flags 0x%03x errs %u",
			    mism, n, ulp_max, flags, errs);
	} else if (o->alt) {
		shell_print(sh, "          err max %u ulp, %u e-9 abs; swapped-arg ref %u ulp; flags 0x%03x errs %u",
			    ulp_max, abs_max, alt_max, flags, errs);
	} else {
		shell_print(sh, "          err max %u ulp, %u e-9 abs; flags 0x%03x errs %u", ulp_max, abs_max, flags, errs);
	}
}

static struct {
	const struct shell *sh;
	const char *which;
} s_job;

static void bench_thread(void *a, void *b, void *c)
{
	const struct shell *sh = s_job.sh;
	uint32_t m = UINT32_MAX;
	struct a2k_fpu_info inf;
	int found = 0;

	if (a2k_fpu_info(&inf)) {
		shell_error(sh, "fpu: init failed");
		return;
	}
	for (int i = 0; i < 16; i++) {  /* empty-measurement cost: the minimum of back-to-back reads */
		uint32_t c0 = a2k_fpu_cycles();
		uint32_t c1 = a2k_fpu_cycles();

		m = MIN(m, c1 - c0);
	}
	s_ovh = m;
	fill_vec();
	shell_print(sh, "fpu bench: cycles min/avg/max over inputs, best of %d, irqs off; timer=%s ovh=%u clk psc=%s",
		    REPS, inf.dwt ? "DWT" : "kernel", s_ovh, inf.psc_div2 ? "/2" : "/1");
	for (size_t i = 0; i < ARRAY_SIZE(ops); i++) {
		if (!s_job.which || !strncmp(s_job.which, ops[i].name, strlen(s_job.which))) {
			bench_one(sh, &ops[i]);
			found++;
		}
	}
	if (!found) {
		shell_error(sh, "no op matches '%s'", s_job.which);
	}
	a2k_fpu_info(&inf);
	shell_print(sh, "done; timeouts since boot %u, limit %u cycles", inf.timeouts, inf.timeout_cyc);
}

K_THREAD_STACK_DEFINE(s_bench_stack, 1536);
static struct k_thread s_bench_thr;

static int cmd_bench(const struct shell *sh, size_t argc, char **argv)
{
	s_job.sh = sh;
	s_job.which = argc > 1 ? argv[1] : NULL;
	k_thread_create(&s_bench_thr, s_bench_stack, K_THREAD_STACK_SIZEOF(s_bench_stack), bench_thread, NULL,
			NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(&s_bench_thr, "fpu_bench");
	return k_thread_join(&s_bench_thr, K_SECONDS(30));  /* 17 ops x ~12 inputs x 4 runs of at most ~50 ms soft: well under 30 s */
}

/* ---- one-off ops ---- */

static void show_f(const struct shell *sh, const char *tag, uint32_t bits)
{
	char b[24];

	fmt_f(b, sizeof(b), a2k_u2f(bits));
	shell_print(sh, "  %s 0x%08x = %s", tag, bits, b);
}

static int cmd_op(const struct shell *sh, size_t argc, char **argv)
{
	const char *nm = argv[1];
	struct a2k_fpu_res r = { 0 };
	struct tc t = { 0 };
	float x[2 * A2K_FPU_VEC_MAX];
	int rc, nv = 0;
	uint32_t soft = 0;
	bool have_soft = false;

	if (argc < 3) {
		shell_error(sh, "fpu op <name> <args>; see `fpu` help");
		return -EINVAL;
	}
	for (int i = 2; i < argc && nv < ARRAY_SIZE(x); i++) {
		x[nv++] = strtof(argv[i], NULL);
	}
	t.a = x[0];
	t.b = nv > 1 ? x[1] : 0;
	t.c = nv > 2 ? x[2] : 0;

#define SIMPLE1(nm_, opc, ref) \
	if (!strcmp(nm, nm_)) { rc = a2k_fpu_op1(opc, a2k_f2u(t.a), 0, &r); soft = ref; have_soft = true; goto done; }
	SIMPLE1("sin", A2K_FPU_SIN, a2k_f2u(sinf(t.a)))
	SIMPLE1("cos", A2K_FPU_COS, a2k_f2u(cosf(t.a)))
	SIMPLE1("tan", A2K_FPU_TAN, a2k_f2u(tanf(t.a)))
	SIMPLE1("asin", A2K_FPU_ASIN, a2k_f2u(asinf(t.a)))
	SIMPLE1("acos", A2K_FPU_ACOS, a2k_f2u(acosf(t.a)))
	SIMPLE1("atan", A2K_FPU_ATAN, a2k_f2u(atanf(t.a)))
	if (!strcmp(nm, "invsqrt")) {
		rc = a2k_fpu_op1(A2K_FPU_INVSQRT, a2k_f2u(t.a), nv > 1 ? (uint8_t)t.b : 2, &r);   /* ITERTION 2: 1 ulp, no extra cycles (#284) */
		soft = a2k_f2u(1.0f / sqrtf(t.a));
		have_soft = true;
		goto done;
	}
	if (!strcmp(nm, "i2fp")) {
		rc = a2k_fpu_op1(A2K_FPU_I2FP, (uint32_t)strtol(argv[2], NULL, 0), 0, &r);
		soft = a2k_f2u((float)strtol(argv[2], NULL, 0));
		have_soft = true;
		goto done;
	}
	if (!strcmp(nm, "fp2i")) {
		rc = a2k_fpu_op1(A2K_FPU_FP2I, a2k_f2u(t.a), 0, &r);
		shell_print(sh, "  fp2i %d (soft (int32)x = %d), %s ists 0x%03x poll %u cy", (int32_t)r.raw,
			    (int32_t)t.a, rc_str(rc), r.ists, r.poll_cyc);
		return rc;
	}
	if (nv >= 2 && !strcmp(nm, "atan2")) {
		rc = a2k_fpu_op2(A2K_FPU_ATAN2, a2k_f2u(t.a), a2k_f2u(t.b), &r);
		soft = a2k_f2u(atan2f(t.a, t.b));
		have_soft = true;
		goto done;
	}
	if (nv >= 2 && !strcmp(nm, "div")) {
		rc = a2k_fpu_op2(A2K_FPU_DIV, a2k_f2u(t.a), a2k_f2u(t.b), &r);
		soft = a2k_f2u(t.a / t.b);
		have_soft = true;
		goto done;
	}
	if (nv >= 2 && !strcmp(nm, "cmp")) {
		rc = a2k_fpu_op2(A2K_FPU_CMP, a2k_f2u(t.a), a2k_f2u(t.b), &r);
		shell_print(sh, "  cmp CMPR=%u (0 =, 1 <, 2 >, 3 unordered), %s ists 0x%03x poll %u cy",
			    A2K_FPU_ISTS_CMPR(r.ists), rc_str(rc), r.ists, r.poll_cyc);
		return rc;
	}
	if (nv >= 3 && !strcmp(nm, "mac")) {
		rc = a2k_fpu_mac(t.a, t.b, t.c, &r);
		soft = a2k_f2u(t.a * t.b + t.c);
		have_soft = true;
		goto done;
	}
	{
		enum a2k_fpu_op vop = !strcmp(nm, "sum") ? A2K_FPU_SUM : !strcmp(nm, "sumsq") ? A2K_FPU_SUMSQ :
				      !strcmp(nm, "sub") ? A2K_FPU_SUB : !strcmp(nm, "prdct") ? A2K_FPU_PRDCT :
				      !strcmp(nm, "dot") ? A2K_FPU_DOT : (enum a2k_fpu_op)99;

		if (vop != 99) {  /* dot takes p0 q0 p1 q1 ... */
			float p[A2K_FPU_VEC_MAX], q[A2K_FPU_VEC_MAX];
			int n = vop == A2K_FPU_DOT ? nv / 2 : nv;
			float s = 0;

			for (int i = 0; i < n && i < A2K_FPU_VEC_MAX; i++) {
				p[i] = vop == A2K_FPU_DOT ? x[2 * i] : x[i];
				q[i] = vop == A2K_FPU_DOT ? x[2 * i + 1] : 0;
				s = vop == A2K_FPU_SUMSQ ? s + p[i] * p[i] : vop == A2K_FPU_DOT ? s + p[i] * q[i] :
				    vop == A2K_FPU_SUM ? s + p[i] : vop == A2K_FPU_PRDCT ? (i ? s * p[i] : p[i]) :
				    (i ? s - p[i] : p[i]);
			}
			rc = a2k_fpu_vec(vop, p, q, n, &r);
			soft = a2k_f2u(s);
			have_soft = true;
			goto done;
		}
	}
	shell_error(sh, "unknown op or too few args: %s", nm);
	return -EINVAL;
done:
	shell_print(sh, "  %s: %s, ists 0x%03x, poll %u cy", nm, rc_str(rc), r.ists, r.poll_cyc);
	if (rc != -ETIMEDOUT) {
		show_f(sh, "fpu ", r.raw);
	}
	if (have_soft) {
		show_f(sh, "soft", soft);
		shell_print(sh, "  diff %u ulp", ulp_diff(r.raw, soft));
	}
	return rc;
}

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	struct a2k_fpu_info i;
	int rc = a2k_fpu_info(&i);

	if (rc) {
		shell_error(sh, "fpu: init failed %d", rc);
		return rc;
	}
	shell_print(sh, "FPUEN %u, FPUPSC %s, timer %s, timeout %u cy (expiries %u)", i.clk_on, i.psc_div2 ? "/2" : "/1",
		    i.dwt ? "DWT" : "kernel", i.timeout_cyc, i.timeouts);
	shell_print(sh, "lean poll expiries %u", i.lean_expiries);
	shell_print(sh, "ISTS clear mode %d (0 untried, 1 write-0, 2 write-1, -1 stuck), nLEN adj %d", i.ists_clear_mode,
		    i.nlen_adj);
	return 0;
}

static int cmd_nlen(const struct shell *sh, size_t argc, char **argv)
{
	a2k_fpu_set_nlen_adj((int)strtol(argv[1], NULL, 0));
	shell_print(sh, "nLEN = n - 1 + %d", (int)strtol(argv[1], NULL, 0));
	return 0;
}

int a2k_fpu_ieee_cmd(const struct shell *sh, size_t argc, char **argv);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpu,
	SHELL_CMD_ARG(info, NULL, "clock, timer, flag-clear mode", cmd_info, 1, 0),
	SHELL_CMD_ARG(nlen, NULL, "<adj>: vector nLEN = n - 1 + adj (default 0)", cmd_nlen, 2, 0),
	SHELL_CMD_ARG(op, NULL,
		"<sin|cos|tan|asin|acos|atan|invsqrt|div|atan2|cmp|mac|i2fp|fp2i|sum|sumsq|sub|prdct|dot> <args>",
		cmd_op, 3, 30),
	SHELL_CMD_ARG(bench, NULL, "[op-prefix]: accelerator vs soft-float cycles and error", cmd_bench, 1, 1),
	SHELL_COND_CMD_ARG(CONFIG_AW2_FPU_BENCH, ieee, NULL,
			   "[n]: a2k_fpu_aeabi_* leaves vs libgcc copies, bit-exact check + cycles",
			   a2k_fpu_ieee_cmd, 1, 1),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(fpu, &sub_fpu, "APM32 FPU accelerator", NULL);
