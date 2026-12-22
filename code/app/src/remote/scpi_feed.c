#include "remote/scpi_feed.h"

#include <string.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

/* Bytes of the definite-length block (#<n><len digits><data>) of the line in the parser buffer that are still to come,
 * given `extra` more bytes of it are being dropped now; 0 when the line has no complete block header. */
static uint32_t block_remaining(const scpi_buffer_t *b, uint32_t extra)
{
	const char *end = b->data + b->position;
	const char *h = memchr(b->data, '#', b->position);

	if (!h || h + 2 > end || h[1] < '1' || h[1] > '9' || h + 2 + (h[1] - '0') > end) {
		return 0;
	}
	uint32_t len = 0;

	for (int i = 0; i < h[1] - '0'; i++) {
		if (h[2 + i] < '0' || h[2 + i] > '9') {
			return 0;
		}
		len = len * 10 + (uint32_t)(h[2 + i] - '0');
	}
	const uint32_t total = 2 + (uint32_t)(h[1] - '0') + len;
	const uint32_t have = (uint32_t)(end - h) + extra;

	return have < total ? total - have : 0;
}

/* A line that does not fit pushes -363 (queue) and is dropped whole, block data included; the next line is parsed normally. */
void scpi_feed(scpi_t *ctx, struct scpi_feed *f, const char *buf, uint32_t n)
{
	const scpi_buffer_t *b = &ctx->buffer;

	while (n > 0) {
		if (f->skip > 0) {
			const uint32_t t = MIN(f->skip, n);

			buf += t;
			n -= t;
			f->skip -= t;
			continue;
		}
		const char *lf = memchr(buf, '\n', n);
		const uint32_t m = lf ? (uint32_t)(lf + 1 - buf) : n;

		if (!f->discard) {
			const bool over = m > b->length - b->position - 1;   /* SCPI_Input pushes -363 and resets */

			if (over) {
				f->skip = block_remaining(b, m);
			}
			SCPI_Input(ctx, buf, (int)m);
			f->discard = over && (f->skip > 0 || !lf);
		} else if (lf) {
			f->discard = false;
		}
		buf += m;
		n -= m;
	}
}
