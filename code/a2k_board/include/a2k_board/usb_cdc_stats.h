#ifndef A2K_BOARD_USB_CDC_STATS_H
#define A2K_BOARD_USB_CDC_STATS_H

#include <stdint.h>

/* Per CDC ACM port counters, shown by the `usb stats` shell command. Bytes unless noted. */
struct usb_cdc_stats {
	uint32_t rx_bytes;
	uint32_t tx_bytes;
	uint32_t tx_drop_full;   /* TX ring full or host stalled */
	uint32_t tx_drop_closed; /* host has the port closed (console only) */
	uint32_t tx_hwm;         /* peak TX bytes queued (console only) */
	uint32_t rx_throttled;   /* times RX was held back by NAK, not dropped (SCPI only) */
};

#endif /* A2K_BOARD_USB_CDC_STATS_H */
