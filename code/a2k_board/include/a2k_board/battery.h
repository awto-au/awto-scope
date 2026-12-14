#ifndef A2K_BOARD_BATTERY_H
#define A2K_BOARD_BATTERY_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/drv.h"

struct battery_info {
	int32_t bat_mv, vdda_mv;
	int16_t temp_c10;   /* die temp, 0.1 C */
	bool pc2, pb7;      /* raw levels; stock reads them as VBUS / charge-full, unverified (awto-2000#239) */
	uint16_t raw_bat, raw_vref, raw_temp;
};

int              battery_init(void);
const a2k_drv_t *battery_status(void);
int              battery_sample(struct battery_info *bi);   /* pc2/pb7 valid even on error */
int              battery_read_mv(uint32_t *mv);

#endif /* A2K_BOARD_BATTERY_H */
