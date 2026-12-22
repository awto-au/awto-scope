#ifndef REMOTE_HANTEK_PRIV_H
#define REMOTE_HANTEK_PRIV_H

/* Shared between hantek_proto.c (packet dispatch, DMM/AWG/system banks) and hantek_scope.c (scope bank). */
#include <stddef.h>
#include <stdint.h>
#include "a2k/proto/hantek.h"

struct hantek_stats {
	uint16_t cmds, ignored, refused, waves, unanswered;
};

extern struct hantek_stats hantek_st;
extern uint8_t hantek_tx[HT_PKT];

/* Send the first len bytes of hantek_tx as the reply */
void hantek_send(size_t len);
void hantek_scope_init(void);
void hantek_scope_set(const struct ht_req *r);
void hantek_scope_read(const struct ht_req *r);

#endif
