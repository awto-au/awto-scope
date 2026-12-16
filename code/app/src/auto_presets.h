#ifndef AUTO_PRESETS_H
#define AUTO_PRESETS_H

#include <stdint.h>

#define AUTO_F_FALL (1u << 0)   /* trigger on falling edge */
#define AUTO_F_AC1  (1u << 1)   /* CH1 AC coupled */
#define AUTO_F_AC2  (1u << 2)   /* CH2 AC coupled */
#define AUTO_F_AUTO (1u << 3)   /* slow signal: wants auto/free-run trigger (WS-S sweep) */

/* V/div and trigger are as shown on screen; the real input range is /probe. */
struct auto_preset {
	const char *name;      /* <= 30 chars */
	const char *hint;      /* one line, <= 50 chars: probe / connection */
	uint32_t    tb_ns;     /* time/div */
	uint32_t    c1_mv;     /* CH1 V/div */
	uint32_t    c2_mv;     /* CH2 V/div, 0 = leave CH2 alone */
	int32_t     trig_mv;   /* CH1 trigger level */
	uint8_t     probe1, probe2;
	uint8_t     flags;
	uint8_t     hpos_pct;  /* wanted trigger position from the left */
};

struct auto_group {
	const char *name;
	uint8_t     first, count;   /* range into auto_presets[] */
};

extern const struct auto_preset auto_presets[];
extern const uint16_t           auto_preset_count;
extern const struct auto_group  auto_groups[];
extern const uint8_t            auto_group_count;

#endif /* AUTO_PRESETS_H */
