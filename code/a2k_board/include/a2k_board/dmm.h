#ifndef A2K_BOARD_DMM_H
#define A2K_BOARD_DMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/util.h>
#include "a2k_board/drv.h"
#include "a2k/dsp/fs9721.h"

struct dmm_stats {
	uint32_t frames_ok;
	uint32_t frames_bad_seq;  /* resync events: a byte arrived out of sequence */
};

int dmm_init(void);
/* Front end (hardware builds): 74HC595 register n (0, 1) write/shadow; DC volts setup. */
void dmm_sr_write(unsigned int n, uint8_t v);
uint8_t dmm_sr_get(unsigned int n);
void dmm_dc_volts(void);
const a2k_drv_t *dmm_status(void);

/* Newest complete frame decoded. Returns 0, -EAGAIN (no frame yet) or the decode result:
 * -EOVERFLOW for DMM_OVERLOAD, -EBADMSG for DMM_INVALID. *seq gets the frame number. */
int dmm_reading_get(struct dmm_reading *out, uint32_t *seq);
/* Raw low nibbles of the newest frame. */
int dmm_frame_get(uint8_t out[DMM_FRAME_LEN]);
void dmm_stats_get(struct dmm_stats *out);


#endif /* A2K_BOARD_DMM_H */
