#ifndef AW2_UI_OVERLAY_H
#define AW2_UI_OVERLAY_H

/* Always-on layer above every screen (LVGL top layer): 5-level battery gauge in the top-right
 * corner, and the "Power off in N s" dialog. Screens keep the right 30 px of their top bar clear. */
#include <stdbool.h>

#define UI_OVERLAY_W 30

void ui_overlay_init(void);
/* Show/hide the battery gauge (hidden on the boot splash). The power-off dialog is unaffected. */
void ui_overlay_gauge_show(bool show);

#endif
