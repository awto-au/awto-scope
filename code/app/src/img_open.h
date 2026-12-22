#ifndef IMG_OPEN_H
#define IMG_OPEN_H

#include <stddef.h>
#include <stdint.h>

#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE)
/* Host stream that IS the open of the Diag / CAN mode (awto-2000#391, a2k_board/fpga_image.h). */
/* BEGIN: starts the mode's open (UI thread: stops acquisition, loading screen) and waits until it streams. */
int img_open_begin(uint8_t kind, uint32_t len, uint32_t crc);
int img_open_put(const uint8_t *d, size_t n);
/* END: checks the stream, waits for the load and for the mode to finish opening. */
int img_open_end(void);
#endif

#endif
