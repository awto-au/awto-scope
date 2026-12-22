#ifndef MX2_LOAD_PRIV_H
#define MX2_LOAD_PRIV_H

/* Pieces of the SRAM load shared by machxo2_load.c (embedded image) and machxo2_stream.c (host stream). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct shell;

/* Caller holds mx2_sspi_lock and parks acquisition. */
int mx2_load_prep(const struct shell *sh);
int mx2_load_post(const struct shell *sh, uint32_t img_len, uint32_t burst_us, uint32_t t_all);
const uint8_t *mx2_burst_cmd(size_t *len);
void mx2_load_recover(void);
/* Streams the host-uploaded image of this kind into SRAM; sets *active before it returns. */
int mx2_stream_load(uint8_t kind, bool *active);

#endif
