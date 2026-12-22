#include "a2k/util/hexarg.h"

#include <errno.h>
#include <stdlib.h>

static bool parse(const char *s, int base, uint32_t max, uint32_t *out)
{
	char *end;
	unsigned long v;

	if (!s || !*s || *s == '-') {
		return false;
	}
	errno = 0;
	v = strtoul(s, &end, base);
	if (errno || *end || v > max) {
		return false;
	}
	*out = (uint32_t)v;
	return true;
}

bool a2k_parse_hex(const char *s, uint32_t max, uint32_t *out)
{
	return parse(s, 16, max, out);
}

bool a2k_parse_num(const char *s, uint32_t max, uint32_t *out)
{
	return parse(s, 0, max, out);
}

int a2k_probe_marker(const uint8_t *rx, size_t max_dummy)
{
	for (size_t m = 2; m < 2 + max_dummy; m++) {
		if (rx[m] == 0x00) {
			return (int)m;
		}
	}
	return -1;
}

size_t a2k_afe_relay_seq(uint8_t cfg, struct a2k_afe_step steps[2])
{
	steps[0] = (struct a2k_afe_step){ .value = cfg };
	if (!(cfg & A2K_AFE_COILS)) {
		return 1;
	}
	steps[0].wait_pulse = true;
	steps[1] = (struct a2k_afe_step){ .value = cfg & (uint8_t)~A2K_AFE_COILS, .wait_settle = true };
	return 2;
}

enum a2k_afe_act a2k_afe_plan(bool known, uint8_t last_cfg, uint8_t cfg)
{
	if (!known) {
		return A2K_AFE_PULSE;
	}
	if (last_cfg == cfg) {
		return A2K_AFE_SKIP;
	}
	return (last_cfg & A2K_AFE_COILS) == (cfg & A2K_AFE_COILS) ? A2K_AFE_HOLD : A2K_AFE_PULSE;
}

bool a2k_use_dma(uint32_t n, uint32_t min_n)
{
	return n >= min_n;
}
