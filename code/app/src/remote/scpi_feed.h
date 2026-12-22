#ifndef SCPI_FEED_H
#define SCPI_FEED_H

#include <stdbool.h>
#include <stdint.h>
#include "scpi/scpi.h"

/* Line-framed input to the SCPI parser. Data is handed over in pieces that end at an LF, so one call never holds
 * the end of a line plus the start of the next (the parser rejects a whole call that does not fit its buffer). */
struct scpi_feed {
	bool discard;    /* dropping the rest of a line that overran the parser buffer, up to its LF */
	uint32_t skip;   /* bytes of its definite-length block still to drop first (LF bytes inside are data) */
};

void scpi_feed(scpi_t *ctx, struct scpi_feed *f, const char *buf, uint32_t n);

#endif
