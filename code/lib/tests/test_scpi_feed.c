/* scpi_feed: an ARB upload line of up to 512 samples, followed by a query in the same USB packet, is parsed and
 * answered; a line too long raises -363 and the next line is still answered (awto-2000#402). */
#include <stdlib.h>
#include <string.h>
#include "remote/scpi_feed.h"
#include "test_check.h"

size_t a2k_scpi_real_to_str(float v, char *s, size_t n) { (void)v; (void)s; (void)n; return 0; }

#define IN_LEN 1056   /* SCPI_PORT_INPUT_LEN */
#define PKT 64        /* RX chunk of the USB thread */

static size_t s_blk_len, s_blocks, s_idn;
static size_t wr(scpi_t *c, const char *d, size_t l) { (void)c; (void)d; return l; }

static scpi_result_t arb(scpi_t *c)
{
	const char *b;
	size_t l;

	if (!SCPI_ParamArbitraryBlock(c, &b, &l, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_blk_len = l;
	s_blocks++;
	return SCPI_RES_OK;
}

static scpi_result_t idn(scpi_t *c) { (void)c; s_idn++; return SCPI_RES_OK; }

static scpi_interface_t s_if = { .write = wr };
static const scpi_command_t s_cmds[] = {
	{ .pattern = "SOURce:ARB#:DATA", .callback = arb }, { .pattern = "SYSTem:ERRor?", .callback = idn }, SCPI_CMD_LIST_END
};
static char s_in[IN_LEN];
static scpi_error_t s_eq[16];
static scpi_t s_ctx;
static struct scpi_feed s_feed;

static void reset(void)
{
	SCPI_Init(&s_ctx, s_cmds, &s_if, scpi_units_def, "a", "b", "c", "d", s_in, sizeof(s_in), s_eq, 16);
	memset(&s_feed, 0, sizeof(s_feed));
	s_blk_len = s_blocks = s_idn = 0;
}

static int pop_all(int *first)
{
	scpi_error_t e;
	int n = 0;

	while (SCPI_ErrorPop(&s_ctx, &e) && e.error_code) {
		*first = n ? *first : e.error_code;
		n++;
	}
	return n;
}

/* Stream: `lead` LFs (shifts the packet alignment), the upload line, then the query the host sends next (11 B); sent in PKT-byte packets. */
static void send(size_t lead, size_t samples)
{
	static char all[4096];
	size_t n = lead;

	memset(all, '\n', lead);
	n += (size_t)snprintf(all + n, 64, ":SOUR:ARB1:DATA #4%04zu", samples * 2);
	for (size_t i = 0; i < samples * 2; i++) {
		all[n++] = (char)(i % 5 == 0 ? '\n' : i * 7 + 3);   /* LF bytes inside the block are data */
	}
	all[n++] = '\n';
	n += (size_t)snprintf(all + n, 16, ":SYST:ERR?\n");
	for (size_t p = 0; p < n; p += PKT) {
		scpi_feed(&s_ctx, &s_feed, all + p, (uint32_t)(n - p > PKT ? PKT : n - p));
	}
}

int main(void)
{
	int first = 0;

	for (size_t lead = 0; lead < PKT; lead++) {
		for (size_t samples = 500; samples <= 512; samples++) {
			reset();
			send(lead, samples);
			CHECK(s_blocks == 1 && s_blk_len == samples * 2, "lead %zu samples %zu: block %zu/%zu", lead, samples,
			      s_blocks, s_blk_len);
			CHECK(s_idn == 1, "lead %zu samples %zu: query after the block not answered", lead, samples);
			CHECK(pop_all(&first) == 0, "lead %zu samples %zu: error %d", lead, samples, first);
		}
	}
	/* too long: one error, the whole line dropped (LF bytes in its block are data), the next lines are parsed */
	for (size_t lead = 0; lead < PKT; lead += 7) {
		reset();
		send(lead, 600);
		CHECK(s_blocks == 0, "overlong line was parsed");
		CHECK(s_idn == 1, "lead %zu: query after the overlong line not answered", lead);
		const int errs = pop_all(&first);

		CHECK(errs == 1 && first == -363, "lead %zu: %d errors, first %d, want one -363", lead, errs, first);
		send(0, 512);
		CHECK(s_blocks == 1 && s_blk_len == 1024 && s_idn == 2, "lead %zu: 512-point line after the overlong one: %zu/%zu/%zu", lead,
		      s_blocks, s_blk_len, s_idn);
		CHECK(pop_all(&first) == 0, "lead %zu: error %d after recovery", lead, first);
	}
	if (s_fail) {
		return 1;
	}
	printf("test_scpi_feed: ok\n");
	return 0;
}
