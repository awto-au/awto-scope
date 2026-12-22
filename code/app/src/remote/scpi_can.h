#ifndef REMOTE_SCPI_CAN_H
#define REMOTE_SCPI_CAN_H

#include <scpi/scpi.h>

/* CAN decoder mode (awto-2000#391). */
scpi_result_t scpi_can_open(scpi_t *ctx);
scpi_result_t scpi_can_close(scpi_t *ctx);
scpi_result_t scpi_can_stat_q(scpi_t *ctx);
scpi_result_t scpi_can_rate(scpi_t *ctx);
scpi_result_t scpi_can_input(scpi_t *ctx);
scpi_result_t scpi_can_frame_q(scpi_t *ctx);
scpi_result_t scpi_can_health_q(scpi_t *ctx);
scpi_result_t scpi_can_find_q(scpi_t *ctx);

#ifdef CONFIG_AW2_CAN_MODE
#define SCPI_CAN_COMMANDS \
	{ .pattern = "CAN:OPEN", .callback = scpi_can_open }, \
	{ .pattern = "CAN:CLOSe", .callback = scpi_can_close }, \
	{ .pattern = "CAN:STATus?", .callback = scpi_can_stat_q }, \
	{ .pattern = "CAN:RATe", .callback = scpi_can_rate }, \
	{ .pattern = "CAN:INPut", .callback = scpi_can_input }, \
	{ .pattern = "CAN:FRAMe?", .callback = scpi_can_frame_q }, \
	{ .pattern = "CAN:HEALth?", .callback = scpi_can_health_q }, \
	{ .pattern = "CAN:FIND?", .callback = scpi_can_find_q },
#else
#define SCPI_CAN_COMMANDS
#endif

#endif
