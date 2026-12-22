#ifndef A2K_DSP_CAN_PARSE_H
#define A2K_DSP_CAN_PARSE_H

#include <stdbool.h>
#include <stdint.h>

/* CAN frame record from the FPGA framer (docs/hantek/fpga-can.md): 11 little-endian words = 22 bytes.
 * Field parse + CRC-15 of the destuffed bits (ISO 11898-1). Reference: fpga/hantek/rtl/can/can_model.py parse_bits. */
#define A2K_CAN_REC_BYTES 22

enum {
	A2K_CAN_CRC = 1, A2K_CAN_FORM = 2, A2K_CAN_ACK = 4, A2K_CAN_STUFF = 8, A2K_CAN_SHORT = 16, A2K_CAN_FD = 32,
	A2K_CAN_OVERLONG = 64,
};

struct a2k_can_frame {
	uint32_t ts_us;     /* 24-bit FPGA timestamp, unwrapped by the caller */
	uint32_t id;
	uint8_t data[8];
	uint8_t dlc, rate;
	uint8_t flags;      /* A2K_CAN_* errors */
	bool ext, rtr, ok;
};

/* Returns false when the record is not valid (header valid bit clear). */
bool a2k_can_parse(const uint8_t rec[A2K_CAN_REC_BYTES], struct a2k_can_frame *f);

#endif
