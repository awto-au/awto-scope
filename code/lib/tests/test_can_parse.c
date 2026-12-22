/* Host test for lib/src/dsp/can_parse.c against records from fpga/hantek/rtl/can/can_model.py. Run: code/scripts/host_tests.py */
#include "a2k/dsp/can_parse.h"

#include <stdio.h>
#include <string.h>

#include "can_vectors.h"

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	for (unsigned int i = 0; i < sizeof(can_vecs) / sizeof(can_vecs[0]); i++) {
		const struct can_vec *v = &can_vecs[i];
		struct a2k_can_frame f;

		CHECK(a2k_can_parse(v->rec, &f), "vec %u parse", i);
		CHECK(f.ts_us == v->ts, "vec %u ts %u want %u", i, f.ts_us, v->ts);
		CHECK(f.id == v->id && f.ext == v->ext && f.rtr == v->rtr, "vec %u id %x/%d/%d want %x/%d/%d", i, f.id,
		      f.ext, f.rtr, v->id, v->ext, v->rtr);
		CHECK(f.dlc == v->dlc && !memcmp(f.data, v->data, 8), "vec %u dlc/data", i);
		CHECK((f.flags & 0x3F) == v->flags, "vec %u flags %02x want %02x", i, f.flags, v->flags);
	}
	uint8_t bad[A2K_CAN_REC_BYTES] = { 0 };
	struct a2k_can_frame f;

	CHECK(!a2k_can_parse(bad, &f), "invalid record rejected");
	puts(s_fail ? "FAIL" : "PASS test_can_parse");
	return s_fail != 0;
}
