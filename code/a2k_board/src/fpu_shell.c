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
#include "fpu_priv.h"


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

const char *fpu_rc_str(int rc)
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

/* ---- one-off ops ---- */

static void show_f(const struct shell *sh, const char *tag, uint32_t bits)
{
	char b[24];

	fmt_f(b, sizeof(b), a2k_u2f(bits));
	shell_print(sh, "  %s 0x%08x = %s", tag, bits, b);
}

/* Vector ops (dot takes p0 q0 p1 q1 ...): runs the accelerator and the soft reference; false if nm is not one. */
static bool vec_op(const char *nm, const float *x, int nv, struct a2k_fpu_res *r, int *rc, uint32_t *soft)
{
	enum a2k_fpu_op vop = !strcmp(nm, "sum") ? A2K_FPU_SUM : !strcmp(nm, "sumsq") ? A2K_FPU_SUMSQ :
			      !strcmp(nm, "sub") ? A2K_FPU_SUB : !strcmp(nm, "prdct") ? A2K_FPU_PRDCT :
			      !strcmp(nm, "dot") ? A2K_FPU_DOT : (enum a2k_fpu_op)99;
	float p[A2K_FPU_VEC_MAX], q[A2K_FPU_VEC_MAX];
	int n = vop == A2K_FPU_DOT ? nv / 2 : nv;
	float s = 0;

	if (vop == 99) {
		return false;
	}
	for (int i = 0; i < n && i < A2K_FPU_VEC_MAX; i++) {
		p[i] = vop == A2K_FPU_DOT ? x[2 * i] : x[i];
		q[i] = vop == A2K_FPU_DOT ? x[2 * i + 1] : 0;
		s = vop == A2K_FPU_SUMSQ ? s + p[i] * p[i] : vop == A2K_FPU_DOT ? s + p[i] * q[i] :
		    vop == A2K_FPU_SUM ? s + p[i] : vop == A2K_FPU_PRDCT ? (i ? s * p[i] : p[i]) :
		    (i ? s - p[i] : p[i]);
	}
	*rc = a2k_fpu_vec(vop, p, q, n, r);
	*soft = a2k_f2u(s);
	return true;
}

static int op_report(const struct shell *sh, const char *nm, int rc, const struct a2k_fpu_res *r, bool have_soft,
		     uint32_t soft)
{
	shell_print(sh, "  %s: %s, ists 0x%03x, poll %u cy", nm, fpu_rc_str(rc), r->ists, r->poll_cyc);
	if (rc != -ETIMEDOUT) {
		show_f(sh, "fpu ", r->raw);
	}
	if (have_soft) {
		show_f(sh, "soft", soft);
		shell_print(sh, "  diff %u ulp", fpu_ulp_diff(r->raw, soft));
	}
	return rc;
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
			    (int32_t)t.a, fpu_rc_str(rc), r.ists, r.poll_cyc);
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
			    A2K_FPU_ISTS_CMPR(r.ists), fpu_rc_str(rc), r.ists, r.poll_cyc);
		return rc;
	}
	if (nv >= 3 && !strcmp(nm, "mac")) {
		rc = a2k_fpu_mac(t.a, t.b, t.c, &r);
		soft = a2k_f2u(t.a * t.b + t.c);
		have_soft = true;
		goto done;
	}
	if (vec_op(nm, x, nv, &r, &rc, &soft)) {
		have_soft = true;
		goto done;
	}
	shell_error(sh, "unknown op or too few args: %s", nm);
	return -EINVAL;
done:
	return op_report(sh, nm, rc, &r, have_soft, soft);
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
	SHELL_CMD_ARG(bench, NULL, "[op-prefix]: accelerator vs soft-float cycles and error", fpu_cmd_bench, 1, 1),
	SHELL_COND_CMD_ARG(CONFIG_AW2_FPU_BENCH, ieee, NULL,
			   "[n]: a2k_fpu_aeabi_* leaves vs libgcc copies, bit-exact check + cycles",
			   a2k_fpu_ieee_cmd, 1, 1),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(fpu, &sub_fpu, "APM32 FPU accelerator", NULL);
