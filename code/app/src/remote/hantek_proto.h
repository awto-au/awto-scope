/* Stock Hantek PC protocol (CONFIG_AW2_USB_HANTEK): maps the 4 banks onto the app APIs.
 * Wire format: docs/hantek/usb-protocol.md; packing in lib a2k/proto/hantek.h. */
#ifndef REMOTE_HANTEK_PROTO_H
#define REMOTE_HANTEK_PROTO_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k/proto/hantek.h"

/* Remote keys: while the host has remote control on, the keypad hands each stock key code here
 * instead of the UI. True = consumed, queued for bank 3 read 6 (8 deep, newest dropped). */
bool hantek_proto_key(uint8_t code);

#endif /* REMOTE_HANTEK_PROTO_H */
