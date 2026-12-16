#ifndef SCREEN_AUTO_H
#define SCREEN_AUTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "a2k/ui/screen_mgr.h"
#include "auto_presets.h"

extern const a2k_screen_ops_t screen_auto_ops;

/* What apply could not do exactly (WS-S setters pending, see screen_auto_apply.c). */
struct auto_result {
	uint32_t tb_ns;        /* time/div actually set */
	bool     tb_clamped;   /* wanted slower than the timebase table allows */
	bool     range_clipped;/* wanted V/div above the largest input range */
	int      rc;           /* first front-end error, 0 = ok */
};

/* Set front end, timebase and trigger for preset id; no UI. 0 or -EINVAL / front-end error. */
int screen_auto_apply(uint16_t id, struct auto_result *r);
/* Text for the on-screen hint after applying (adds a note when approximated). */
void screen_auto_hint_text(uint16_t id, const struct auto_result *r, char *buf, size_t n);

#endif /* SCREEN_AUTO_H */
