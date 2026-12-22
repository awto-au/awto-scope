#ifndef SCREEN_DIAG_H
#define SCREEN_DIAG_H

#include <stdbool.h>
#include "a2k/ui/screen_mgr.h"

struct shell;
/* Push the Diag screen: stops acquisition and loads the Test & Diag image (no-op when already open). */
void screen_diag_open(void);
/* The Diag image is loaded and identified (the screen is live). */
bool screen_diag_loaded(void);
/* Bench shell `ui diag <open|close|wave|rate|status>`. */
int screen_diag_shell(const struct shell *sh, int argc, char **argv);

extern const a2k_screen_ops_t screen_diag_ops;

#endif
