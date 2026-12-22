#ifndef CAN_MODE_H
#define CAN_MODE_H

/* CAN decoder mode (awto-2000#391, docs/hantek/fpga-can.md): FPGA framer image + MCU field parse, bus health, auto-find. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "a2k/dsp/can_parse.h"

enum can_input { CAN_IN_DIFF, CAN_IN_CH1, CAN_IN_CH2, CAN_IN_N };   /* DIFF = CH1 CAN-H, CH2 CAN-L */
#define CAN_RATE_AUTO 4u   /* rate index 0..3 = 1M, 500k, 250k, 125k */
#define CAN_VDIV_MV 1000u  /* fixed range: +-5 V about the 2.5 V recessive level */

struct can_stats {
	uint32_t frames, ok, err;      /* parsed from the FIFO */
	uint32_t fpga_drop;            /* frames the FPGA could not store (FIFO full) */
	uint32_t ring_lost;            /* frames overwritten before dump/screen consumed them */
	uint8_t rate;                  /* index in use; locked = decoded a good frame at it */
	bool locked, open;
};

/* One check against a limit; lo/hi in mV, INT32_MIN / INT32_MAX = unbounded. res: 0 not measurable, 1 pass, 2 fail. */
struct can_check {
	const char *name;
	int32_t val, lo, hi;
	uint8_t res;
};
#define CAN_NCHK 9

struct can_health {
	int rc;                                  /* 0 ok, -ENODATA no bus activity */
	uint8_t input;
	int32_t h_rec[3], h_dom[3], l_rec[3], l_dom[3];   /* min, mean, max in mV; diff mode: CAN-H / CAN-L, else the used line in h_ */
	int32_t vd_rec, vd_dom, cm_rec, cm_dom;           /* mV */
	int32_t rise_ns, fall_ns, skew_ns, over_h_mv, under_l_mv, bit_ns;   /* -1 = not in the window */
	uint8_t nchk;
	struct can_check chk[CAN_NCHK];
};

int  can_open(void);                     /* park acquisition, load the image, set the front end; 0 or -errno */
void can_close(void);                    /* back to the scope image */
bool can_is_open(void);
int  can_set_input(enum can_input in);
int  can_set_rate(unsigned int r);       /* 0..3 or CAN_RATE_AUTO */
enum can_input can_input(void);
void can_stats(struct can_stats *s);
size_t can_frame_line(char *buf, size_t n, const struct a2k_can_frame *f);
/* Newest-first: idx 0 = last frame. Returns false past the stored count. */
bool can_frame_at(unsigned int idx, struct a2k_can_frame *f);
/* Next frame not yet streamed (shell/SCPI); counts a ring overrun in ring_lost. */
bool can_frame_next(struct a2k_can_frame *f);
int  can_health(struct can_health *h);
/* Search inputs, polarity, rate and levels for a decodable signal; text result in msg. 0 = frames decoding. */
int  can_find(char *msg, size_t n);
/* Bench: play a CAN frame (pre-stuffed on-wire bits, 1 = recessive) from the FPGA test source: levels in mV, oversampling 4. */
#ifdef CONFIG_AW2_CAN_TEST
int  can_test_play(const uint8_t *bits, unsigned int nbits, unsigned int rate, int rec_mv, int dom_mv);
int  can_test_stop(void);
int  can_test_thr(int hi_mv, int lo_mv);   /* decoder thresholds in mV (the AWG reaches only +-2.5 V) */
#endif

#endif
