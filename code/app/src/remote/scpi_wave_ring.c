/* :WAVeform:DATA? in RAW mode: the capture ring streamed to the client. */
#include "remote/scpi_wave_ring.h"

#include <errno.h>
#include <scpi/scpi.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/ring_reduce.h"
#include "a2k_board/fpga.h"
#include "scope_acq.h"

#define A2K_SCPI_HARDWARE_ERROR (-240)   /* scpi/error.h; omitted by the minimal list */

/* RAW: block header, then each ring chunk as it arrives (no copy of the ring); a short stream is zero padded.
 * Analog dual: only the source channel's bytes (stride 2, parity par). */
struct ring_out {
	scpi_t *ctx;
	size_t sent, total;
	uint32_t pos;           /* ring index of the next chunk's first byte */
	unsigned int stride, par, first;   /* first: ring address parity of the block's first byte */
};

static void ring_emit(const uint8_t *d, size_t n, void *arg)
{
	struct ring_out *o = arg;

	if (o->sent == 0 && o->pos == 0) {
		o->first = scope_acq_ring_first_par();
	}

	if (o->stride == 2) {
		uint8_t pick[128];   /* >= half of a ring chunk (256 B) */

		for (size_t i = 0; i < n; i += sizeof(pick) * 2) {
			const size_t m = MIN(n - i, sizeof(pick) * 2);
			size_t k = a2k_ring_pick(d + i, m, o->pos + (uint32_t)i + o->first, o->par, pick);   /* ring address parity */

			k = MIN(k, o->total - o->sent);
			SCPI_ResultArbitraryBlockData(o->ctx, pick, k);
			o->sent += k;
		}
		o->pos += (uint32_t)n;
		return;
	}
	n = MIN(n, o->total - o->sent);
	SCPI_ResultArbitraryBlockData(o->ctx, d, n);
	o->sent += n;
}

scpi_result_t scpi_wav_ring_data(scpi_t *ctx, unsigned int stride, unsigned int par, unsigned int *first_conv)
{
	static const uint8_t zeros[16];
	struct ring_out o = { .ctx = ctx, .total = fpga_ring_depth() / stride, .stride = stride, .par = par };

	SCPI_ResultArbitraryBlockHeader(ctx, o.total);
	int rc = scope_acq_ring(ring_emit, &o);

	if (first_conv) {
		*first_conv = o.stride == 2 ? 0u : o.first;   /* dual: one ADC per channel, no interleave */
	}

	while (o.sent < o.total) {
		const size_t n = MIN(sizeof(zeros), o.total - o.sent);

		SCPI_ResultArbitraryBlockData(ctx, zeros, n);
		o.sent += n;
	}
	if (rc < 0) {
		SCPI_ErrorPush(ctx, rc == -ETIMEDOUT ? SCPI_ERROR_EXECUTION_ERROR : A2K_SCPI_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}
