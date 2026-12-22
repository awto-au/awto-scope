/* `td` shell: Test & Diag gateware (fpga/hantek/rtl/testdiag, docs/hantek/testdiag.md).
 * Load the image first: `fpga load` (build with -DAW2_FPGA_IMAGE_PATH=<td .bit>). Acquisition must be :STOPped.
 * The FPGA only captures and plays samples; meter, waveform maths and checks run here.
 */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA) && defined(CONFIG_SHELL)

#include <errno.h>
#include <math.h>
#include <string.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/fpga.h"
#include "a2k/util/hexarg.h"
#include "a2k_board/td.h"

#define TD_RD       0x1F00u   /* read window */
#define TD_CTRL     0x1C80u
#define TD_CAPCFG   0x1C81u
#define TD_CAP_MEM  0x4000u
#define TD_AWG_MEM  0x6000u
#define TD_AWG_CTRL 0x1E20u
#define TD_AWG_DC   0x1E22u
#define TD_AWG_LAST 0x1E24u
#define TD_AWG_DIV  0x1E26u
#define RD_STATUS   0x00u
#define RD_WP       0x01u
#define CAP_WORDS   512u
#define AWG_MAX     2048u
#define AWG_CHUNK   128u      /* samples per write burst: the FPGA address auto-increments within a 256-byte page */
#define ST_CAP_FULL BIT(1)
#define CTRL_CAP_START BIT(0)
#define CTRL_CAP_STOP  BIT(1)
#define CTRL_AWG_START BIT(2)
#define CTRL_AWG_STOP  BIT(3)

static K_MUTEX_DEFINE(s_td_lock);   /* one capture / AWG sequence at a time: shell and Diag screen */
static uint8_t s_buf[2 * AWG_CHUNK];   /* one 256 B page: capture read or AWG burst */
static uint8_t s_awg_ctrl;    /* shadow of 0x1E20: bit0 dc_en, bit3 mute, bits5:4 pin 61 */

static int wr8(uint16_t addr, uint8_t v)
{
	return fpga_write(addr, &v, 1);
}

static int wr16(uint16_t addr, uint16_t v)
{
	const uint8_t b[2] = { v & 0xFF, v >> 8 };

	return fpga_write(addr, b, 2);
}

static int rd(uint16_t off, uint8_t *b, size_t n)
{
	return fpga_read(TD_RD + off, b, n);
}

static uint32_t isqrt64(uint64_t x)
{
	uint64_t r = 0, bit = 1ULL << 62;

	while (bit > x) {
		bit >>= 2;
	}
	while (bit) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

static int cmd_ident(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t b[10];
	int rc = rd(0x03, b, sizeof(b));

	if (rc) {
		shell_error(sh, "read rc %d", rc);
		return rc;
	}
	shell_print(sh, "td: version %u pll %u ident %c%c%c%c%s", b[0], b[1], b[2], b[3], b[4], b[5],
		    memcmp(&b[2], "TDG1", 4) ? "  (not the Test & Diag image)" : "");
	return 0;
}

/* Per-channel statistics over raw codes: the MCU-side meter. */
struct chan {
	uint64_t sum, sumsq;
	uint32_t n, cross, clip;
	uint8_t min, max;
	bool hi;     /* Schmitt state */
};

static void chan_init(struct chan *c)
{
	memset(c, 0, sizeof(*c));
	c->min = 255;
}

static void chan_add(struct chan *c, uint8_t x, uint8_t lo, uint8_t hi)
{
	c->n++;
	c->sum += x;
	c->sumsq += (uint64_t)x * x;
	c->min = MIN(c->min, x);
	c->max = MAX(c->max, x);
	c->clip += x == 0 || x == 255;
	if (!c->hi && x >= hi) {
		c->hi = true;
		c->cross++;
	} else if (c->hi && x <= lo) {
		c->hi = false;
	}
}

/* One raw capture (2048 samples), all 512 words read and fed to chan_add. */
static int cap_run(const struct shell *sh, bool once, uint32_t dump, struct chan ch[2], uint32_t *ev, uint8_t *st_out,
		   uint16_t *wp_out, uint8_t lo, uint8_t hi)
{
	uint8_t st = 0, wp[2];
	int rc = wr8(TD_CAPCFG, once);

	rc = rc ?: wr8(TD_CTRL, CTRL_CAP_START);
	/* A capture is far shorter than the shell/SPI round trip; the limit is 1.25 x a slow poll */
	for (int i = 0; i < 5 && !rc && !(st & ST_CAP_FULL); i++) {
		k_msleep(1);
		rc = rd(RD_STATUS, &st, 1);
	}
	rc = rc ?: wr8(TD_CTRL, CTRL_CAP_STOP);
	rc = rc ?: rd(RD_WP, wp, 2);
	uint32_t words = 0;

	for (unsigned int p = 0; p < CAP_WORDS * 16 / 256 && !rc; p++) {
		rc = fpga_read(TD_CAP_MEM + p * 256, s_buf, 256);
		for (unsigned int w = 0; w < 16 && !rc; w++, words++) {
			const uint8_t *b = &s_buf[w * 16];
			uint32_t lane[4];
			uint64_t v = 0;

			for (unsigned int i = 0; i < 8; i++) {
				v |= (uint64_t)b[i] << (8 * i);
			}
			for (unsigned int k = 0; k < 4; k++) {
				lane[k] = k < 3 ? (v >> (18 * k)) & 0x3FFFF : (v >> 54) | ((uint32_t)b[8] << 10);
				chan_add(&ch[0], lane[k] & 0xFF, lo, hi);
				chan_add(&ch[1], (lane[k] >> 8) & 0xFF, lo, hi);
				*ev += (lane[k] >> 17) & 1;
			}
			if (words < dump) {
				shell_print(sh, "w%03u %05x %05x %05x %05x", words, lane[0], lane[1], lane[2], lane[3]);
			}
		}
	}
	*st_out = st;
	*wp_out = wp[0] | (wp[1] << 8);
	return rc;
}

/* td cap [once|ring] [dump <words>]: start, wait, read all 512 words (4 x 18 bit), summarise */
static int cmd_cap_locked(const struct shell *sh, size_t argc, char **argv)
{
	bool once = !(argc > 1 && !strcmp(argv[1], "ring"));
	uint32_t dump = 0, ev = 0;
	uint8_t st;
	uint16_t wp;
	struct chan ch[2];

	if (argc > 3 && !a2k_parse_num(argv[3], CAP_WORDS, &dump)) {
		return -EINVAL;
	}
	chan_init(&ch[0]);
	chan_init(&ch[1]);
	int rc = cap_run(sh, once, dump, ch, &ev, &st, &wp, 0, 255);

	shell_print(sh, "td cap %s: status 0x%02x wp %u samples %u; A %u..%u B %u..%u clip %u/%u ev %u rc %d",
		    once ? "once" : "ring", st, wp, ch[0].n, ch[0].min, ch[0].max, ch[1].min, ch[1].max,
		    ch[0].clip, ch[1].clip, ev, rc);
	return rc;
}

static void print_chan(const struct shell *sh, const char *name, const struct chan *c)
{
	if (!c->n) {
		return;
	}
	const uint64_t n = c->n;
	const uint32_t mean_m = (uint32_t)(c->sum * 1000U / n);                     /* codes x 1000 */
	const uint32_t rms_c = isqrt64(c->sumsq * 10000U / n);                       /* codes x 100 */
	const uint64_t var = (n * c->sumsq - c->sum * c->sum) * 10000U / (n * n);    /* codes^2 x 10000 */
	const uint32_t ac_c = isqrt64(var);                                          /* codes x 100 */

	shell_print(sh, "  %s: mean %u.%03u rms %u.%02u ac-rms %u.%02u min %u max %u pk-pk %u cross %u clip %u", name,
		    mean_m / 1000, mean_m % 1000, rms_c / 100, rms_c % 100, ac_c / 100, ac_c % 100, c->min, c->max,
		    c->max - c->min, c->cross, c->clip);
}

/* td meter [captures 1..32] [lo hi]: raw captures, mean / RMS / min / max / rising Schmitt crossings per channel (codes) */
static int cmd_meter_locked(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t caps = 1, lo = 112, hi = 144;

	if ((argc > 1 && (!a2k_parse_num(argv[1], 32, &caps) || caps < 1)) ||
	    (argc > 2 && !a2k_parse_num(argv[2], 255, &lo)) || (argc > 3 && !a2k_parse_num(argv[3], 255, &hi))) {
		return -EINVAL;
	}
	struct chan ch[2];
	uint32_t ev = 0;
	uint8_t st;
	uint16_t wp;
	int rc = 0;

	chan_init(&ch[0]);
	chan_init(&ch[1]);
	for (uint32_t i = 0; i < caps && !rc; i++) {
		rc = cap_run(sh, true, 0, ch, &ev, &st, &wp, lo, hi);
	}
	shell_print(sh, "td meter: %u capture(s), %u samples per channel, Schmitt %u/%u, rc %d", caps, ch[0].n, lo, hi, rc);
	print_chan(sh, "A", &ch[0]);
	print_chan(sh, "B", &ch[1]);
	return rc;
}

#define LOCKED(fn)                                                                                   \
	static int fn(const struct shell *sh, size_t argc, char **argv)                              \
	{                                                                                            \
		k_mutex_lock(&s_td_lock, K_FOREVER);                                                 \
		int rc = fn##_locked(sh, argc, argv);                                                \
		k_mutex_unlock(&s_td_lock);                                                          \
		return rc;                                                                           \
	}

/* Sample generators: value 0..4095 around the 0x800 midpoint, amplitude amp (codes, peak). */
static uint16_t shape_val(char kind, uint32_t i, uint32_t n, int32_t amp)
{
	int32_t v;

	switch (kind) {
	case 's':
		v = (int32_t)lroundf((float)amp * sinf(6.2831853f * (float)i / (float)n));
		break;
	case 'q':
		v = i < n / 2 ? amp : -amp;
		break;
	case 't': {
		const int32_t h = (int32_t)(n / 2) ? (int32_t)(n / 2) : 1;
		const int32_t k = i < n / 2 ? (int32_t)i : (int32_t)(n - i);

		v = -amp + (int32_t)((int64_t)2 * amp * k / h);
		break;
	}
	default:   /* ramp */
		v = -amp + (int32_t)((int64_t)2 * amp * i / (n > 1 ? n - 1 : 1));
		break;
	}
	v += 0x800;
	return CLAMP(v, 0, 4095);
}

/* Write n samples (from gen or list) in 256-byte bursts, set length and divider, start. */
static int awg_play(const struct shell *sh, uint32_t n, uint32_t div, char kind, int32_t amp, const uint16_t *list)
{
	int rc = wr8(TD_CTRL, CTRL_AWG_STOP);

	for (uint32_t base = 0; base < n && !rc; base += AWG_CHUNK) {
		const uint32_t m = MIN(AWG_CHUNK, n - base);

		for (uint32_t i = 0; i < m; i++) {
			const uint16_t v = list ? list[base + i] : shape_val(kind, base + i, n, amp);

			s_buf[2 * i] = v & 0xFF;
			s_buf[2 * i + 1] = v >> 8;
		}
		rc = fpga_write(TD_AWG_MEM + 2 * base, s_buf, 2 * m);
	}
	s_awg_ctrl &= ~BIT(0);
	rc = rc ?: wr16(TD_AWG_LAST, n - 1);
	rc = rc ?: wr16(TD_AWG_DIV, div - 1);   /* register = period - 1 */
	rc = rc ?: wr8(TD_AWG_CTRL, s_awg_ctrl);
	rc = rc ?: wr8(TD_CTRL, CTRL_AWG_START);
	if (!rc && sh) {
		/* sample period = div bus clocks */
		shell_print(sh, "td awg: %u samples, div %u: %u S/s, loop %u Hz", n, div, 62500000U / div,
			    62500000U / div / n);
	}
	return rc;
}

/* td awg <sine|square|tri|ramp> [len 2..2048] [div 2..65536] [amp 0..2047] | list <div> <v0> [v1..] | dc <hex12> | mute <0|1> | p61 <0..3> | stop */
static int cmd_awg_locked(const struct shell *sh, size_t argc, char **argv)
{
	const char *c = argv[1];
	uint32_t len = 256, div = 62, amp = 2047, v;
	int rc;

	if (!strcmp(c, "stop")) {
		rc = wr8(TD_CTRL, CTRL_AWG_STOP);
	} else if (!strcmp(c, "dc")) {
		if (argc < 3 || !a2k_parse_hex(argv[2], 0xFFF, &v)) {
			return -EINVAL;
		}
		rc = wr8(TD_CTRL, CTRL_AWG_STOP);
		rc = rc ?: wr16(TD_AWG_DC, v);
		s_awg_ctrl |= BIT(0);
		rc = rc ?: wr8(TD_AWG_CTRL, s_awg_ctrl);
	} else if (!strcmp(c, "mute") || !strcmp(c, "p61")) {
		const bool mute = c[0] == 'm';

		if (argc < 3 || !a2k_parse_num(argv[2], mute ? 1 : 3, &v)) {
			return -EINVAL;
		}
		s_awg_ctrl = mute ? (s_awg_ctrl & ~BIT(3)) | (v << 3) : (s_awg_ctrl & ~(3U << 4)) | (v << 4);
		rc = wr8(TD_AWG_CTRL, s_awg_ctrl);
	} else if (!strcmp(c, "list")) {
		static uint16_t vals[8];

		if (argc < 4 || argc - 3 > ARRAY_SIZE(vals) || !a2k_parse_num(argv[2], 65536, &div) || div < 2) {
			return -EINVAL;
		}
		for (size_t i = 3; i < argc; i++) {
			if (!a2k_parse_num(argv[i], 4095, &v)) {
				return -EINVAL;
			}
			vals[i - 3] = v;
		}
		rc = awg_play(sh, argc - 3, div, 0, 0, vals);
	} else {
		const char kind = !strcmp(c, "sine") ? 's' : !strcmp(c, "square") ? 'q' : !strcmp(c, "tri") ? 't' :
				  !strcmp(c, "ramp") ? 'r' : 0;

		if (!kind || (argc > 2 && (!a2k_parse_num(argv[2], AWG_MAX, &len) || len < 2)) ||
		    (argc > 3 && (!a2k_parse_num(argv[3], 65536, &div) || div < 2)) ||
		    (argc > 4 && !a2k_parse_num(argv[4], 2047, &amp))) {
			return -EINVAL;
		}
		rc = awg_play(sh, len, div, kind, amp, NULL);
	}
	shell_print(sh, "td awg %s: rc %d", c, rc);
	return rc;
}

LOCKED(cmd_cap)
LOCKED(cmd_meter)
LOCKED(cmd_awg)

SHELL_STATIC_SUBCMD_SET_CREATE(sub_td,
	SHELL_CMD_ARG(ident, NULL, "td ident: version, ident of the loaded image", cmd_ident, 1, 0),
	SHELL_CMD_ARG(cap, NULL, "td cap [once|ring] [dump <words>]: raw capture, read all 512 words", cmd_cap, 1, 3),
	SHELL_CMD_ARG(awg, NULL,
		      "td awg <sine|square|tri|ramp> [len] [div] [amp] | list <div> <v..> | dc <hex> | mute <0|1> | p61 <0..3> | stop",
		      cmd_awg, 2, 10),
	SHELL_CMD_ARG(meter, NULL, "td meter [captures] [lo hi]: raw capture, mean/rms/min/max/crossings in the MCU",
		      cmd_meter, 1, 3),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(td, &sub_td, "Test & Diag gateware", NULL);

/* Diag screen entry points (same code as the shell, no shell handle). */
int td_ident(uint8_t *ver, bool *is_td)
{
	uint8_t b[10];
	int rc = rd(0x03, b, sizeof(b));

	if (!rc) {
		*ver = b[0];
		*is_td = memcmp(&b[2], "TDG1", 4) == 0;
	}
	return rc;
}

static void stat_of(const struct chan *c, struct td_stat *o)
{
	const uint64_t n = c->n;

	memset(o, 0, sizeof(*o));
	if (!n) {
		return;
	}
	o->n = c->n;
	o->min = c->min;
	o->max = c->max;
	o->clip = c->clip;
	o->cross = c->cross;
	o->mean_m = (uint32_t)(c->sum * 1000U / n);
	o->rms_c = isqrt64(c->sumsq * 10000U / n);
	o->ac_c = isqrt64((n * c->sumsq - c->sum * c->sum) * 10000U / (n * n));
}

int td_measure(struct td_stat out[2])
{
	struct chan ch[2];
	uint32_t ev = 0;
	uint8_t st;
	uint16_t wp;

	chan_init(&ch[0]);
	chan_init(&ch[1]);
	k_mutex_lock(&s_td_lock, K_FOREVER);
	int rc = cap_run(NULL, true, 0, ch, &ev, &st, &wp, 112, 144);

	k_mutex_unlock(&s_td_lock);
	stat_of(&ch[0], &out[0]);
	stat_of(&ch[1], &out[1]);
	return rc;
}

int td_awg(char kind, uint32_t len, uint32_t div, int32_t amp)
{
	if (kind && (len < 2 || len > AWG_MAX || div < 2 || div > 65536 || amp < 0 || amp > 2047)) {
		return -EINVAL;
	}
	k_mutex_lock(&s_td_lock, K_FOREVER);
	int rc = kind ? awg_play(NULL, len, div, kind, amp, NULL) : wr8(TD_CTRL, CTRL_AWG_STOP);

	k_mutex_unlock(&s_td_lock);
	return rc;
}

#endif
