/* Stock Hantek PC protocol (CONFIG_AW2_USB_HANTEK): maps the 4 banks onto the app APIs.
 * Wire format: docs/hantek/usb-protocol.md; packing in lib a2k/proto/hantek.h. */
#ifndef REMOTE_HANTEK_PROTO_H
#define REMOTE_HANTEK_PROTO_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k/proto/hantek.h"

/* Remote keys: while the host has remote control on, the keypad hands each stock key code here
 * instead of the UI. True = consumed, queued for bank 3 read 6 (16 deep, newest dropped). */
bool hantek_proto_key(uint8_t code);

/* Weak hooks, default no-op. The owner of the setting overrides them.
 * cmd = bank 0 selector (channel params 0..0x0b, hpos 0x0f, source 0x10, sweep 0x12, autoset 0x13);
 * the new value is in s. */
void hantek_hook_scope(uint8_t cmd, const struct ht_scope *s);
/* Bank 3 write 0: 0 scope, 1 DMM, 2 AWG. */
void hantek_hook_function(uint8_t fn);
/* Bank 2 shape params with no AWG backend yet (type != sine, duty, trapezoid): the stored set. */
void hantek_hook_awg(const struct ht_awg *a);

#endif /* REMOTE_HANTEK_PROTO_H */
