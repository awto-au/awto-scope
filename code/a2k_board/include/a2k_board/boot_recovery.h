#pragma once

/* Reboot into MCUboot's USB serial recovery (mcumgr over CDC ACM), awto-2000#231.
 * Sets the retained boot-mode flag and resets; returns only on failure. */
int a2k_recovery_enter(void);
