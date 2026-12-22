#ifndef SCPI_PORT_H
#define SCPI_PORT_H

#include <stddef.h>
#include "scpi/scpi.h"
#include "scope_acq.h"
#include "a2k_board/usb_cdc_stats.h"

/* Longest line: ":SOURce:ARB4:DATA #41024" (24) + 512 int16 samples + LF + NUL. */
#define SCPI_PORT_INPUT_LEN 1056
#define SCPI_PORT_ERRQ_LEN  16    /* SYST:ERR? queue depth */

/* One SCPI session: parser state, error queue and output sink. One per transport. */
struct scpi_port {
	scpi_t ctx;
	scpi_error_t errq[SCPI_PORT_ERRQ_LEN];
	void (*out)(void *arg, const char *data, size_t len);
	void *arg;
	struct scope_frame frame;   /* scratch for :WAV:DATA? and :MEAS */
	uint8_t src;                /* :WAV:SOUR channel, 0 = CH1 */
	bool raw;                   /* :WAV:MODE RAW: :WAV:DATA? streams the aw2 ring */
	uint8_t raw_first;          /* converter of the last RAW block's first sample: 0 = ADC A, 1 = ADC B */
};

extern const scpi_command_t scpi_cmds[];

/* in/in_len: the line buffer (USB takes SCPI_PORT_INPUT_LEN, the shell only its command line). */
void scpi_port_init(struct scpi_port *p, void (*out)(void *arg, const char *data, size_t len), char *in,
		    size_t in_len);
/* The shell port's scratch frame, for shell commands (shell thread only). */
struct scope_frame *scpi_shell_frame(void);
/* Start the USB CDC ACM transport; the `scpi` shell command needs no start. */
int scpi_usb_init(void);
const struct usb_cdc_stats *scpi_usb_stats(void);

#endif /* SCPI_PORT_H */
