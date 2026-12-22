#ifndef REMOTE_SCPI_WAVE_RING_H
#define REMOTE_SCPI_WAVE_RING_H

#include <scpi/scpi.h>

/* Block of the ring; stride 2 keeps only the ring bytes of parity par (analog dual: one channel). */
scpi_result_t scpi_wav_ring_data(scpi_t *ctx, unsigned int stride, unsigned int par);

#endif
