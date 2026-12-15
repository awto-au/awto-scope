#ifndef A2K_BOARD_BATTERY_H
#define A2K_BOARD_BATTERY_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/drv.h"

struct battery_info {
	int32_t bat_mv, vdda_mv;
	int16_t temp_c10;   /* die temp, 0.1 C */
	bool vbus, charging;   /* PC1 high = USB VBUS; PB7 low with VBUS = charging (awto-2000#238) */
	uint16_t raw_bat, raw_vref, raw_temp;
};

int              battery_init(void);
const a2k_drv_t *battery_status(void);
int              battery_sample(struct battery_info *bi);   /* vbus/charging valid even on error */
int              battery_read_mv(uint32_t *mv);

#endif /* A2K_BOARD_BATTERY_H */
