#ifndef METER_H
#define METER_H

#include <stdbool.h>
#include <stdint.h>
#include "scope_acq.h"
#include "a2k/dsp/meter.h"

#define METER_FRAMES_DEFAULT 32u

struct meter_reading {
	uint16_t mv;          /* V/div the reading was taken at */
	bool     valid;
	bool     whole;       /* whole-period windows only */
	uint32_t frames;
	uint32_t n_eff;       /* effective sample count */
	int32_t  dc_uv;
	uint32_t acrms_uv;
	uint32_t rms_uv;      /* AC+DC */
	float    freq_hz;     /* 0 = none */
};

/* Rolling accumulator for a caller that already receives frames (the scope screen). */
struct meter_stream {
	a2k_meter_acc_t acc;
	uint16_t mv;
	float    ts;
	uint32_t seq;
	struct meter_reading last;
};

/* Add ch of frame f (0 CH1, 1 CH2); false if the frame has no such channel.
 * Restarts on a V/div or timebase change, and after `frames` frames. */
bool meter_stream_feed(struct meter_stream *st, const struct scope_frame *f, unsigned ch, unsigned frames);

/* scratch: caller-owned frame buffer (a port's, no static copy here).
 * Blocking: `frames` fresh captures (1 if acquisition is stopped). 0, or -ENODATA / -ENODEV. */
int meter_read(unsigned ch, unsigned frames, struct meter_reading *out, struct scope_frame *scratch);

/* Input at 0 V: store the residual DC as this channel and V/div's zero trim. Needs the
 * acquisition running. 0 or -errno. */
int meter_zero(unsigned ch, unsigned frames, struct scope_frame *scratch);

#endif /* METER_H */
