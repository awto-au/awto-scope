#ifndef REMOTE_SCPI_SCOPE_H
#define REMOTE_SCPI_SCOPE_H

#include <stdbool.h>
#include <stdint.h>
#include <scpi/scpi.h>

/* Helpers shared with scpi_cmds.c (waveform commands). */
scpi_result_t scpi_qfail(scpi_t *ctx);
bool scpi_frame(scpi_t *ctx);
bool scpi_source(scpi_t *ctx, scpi_bool_t mandatory, uint8_t *ch);
bool scpi_chan_data(scpi_t *ctx, uint8_t ch, const uint8_t **s, uint16_t *mv);

scpi_result_t scpi_chan_scale(scpi_t *ctx);
scpi_result_t scpi_chan_scale_q(scpi_t *ctx);
scpi_result_t scpi_chan_coupling(scpi_t *ctx);
scpi_result_t scpi_chan_coupling_q(scpi_t *ctx);
scpi_result_t scpi_chan_bwlimit(scpi_t *ctx);
scpi_result_t scpi_chan_bwlimit_q(scpi_t *ctx);
scpi_result_t scpi_chan_display(scpi_t *ctx);
scpi_result_t scpi_chan_display_q(scpi_t *ctx);
scpi_result_t scpi_chan_invert(scpi_t *ctx);
scpi_result_t scpi_chan_invert_q(scpi_t *ctx);
scpi_result_t scpi_chan_probe(scpi_t *ctx);
scpi_result_t scpi_chan_probe_q(scpi_t *ctx);
scpi_result_t scpi_chan_offset(scpi_t *ctx);
scpi_result_t scpi_chan_offset_q(scpi_t *ctx);
scpi_result_t scpi_trig_sweep(scpi_t *ctx);
scpi_result_t scpi_trig_sweep_q(scpi_t *ctx);
scpi_result_t scpi_trig_source(scpi_t *ctx);
scpi_result_t scpi_trig_source_q(scpi_t *ctx);
scpi_result_t scpi_trig_status_q(scpi_t *ctx);
scpi_result_t scpi_trig_force(scpi_t *ctx);
scpi_result_t scpi_trig_half(scpi_t *ctx);
scpi_result_t scpi_single(scpi_t *ctx);
scpi_result_t scpi_autoscale(scpi_t *ctx);
scpi_result_t scpi_tim_offset(scpi_t *ctx);
scpi_result_t scpi_tim_offset_q(scpi_t *ctx);
scpi_result_t scpi_tim_mode(scpi_t *ctx);
scpi_result_t scpi_tim_mode_q(scpi_t *ctx);
scpi_result_t scpi_meas_item_q(scpi_t *ctx);

#define SCPI_SCOPE_COMMANDS \
	{ .pattern = "CHANnel#:SCALe", .callback = scpi_chan_scale }, \
	{ .pattern = "CHANnel#:SCALe?", .callback = scpi_chan_scale_q }, \
	{ .pattern = "CHANnel#:COUPling", .callback = scpi_chan_coupling }, \
	{ .pattern = "CHANnel#:COUPling?", .callback = scpi_chan_coupling_q }, \
	{ .pattern = "CHANnel#:BWLimit", .callback = scpi_chan_bwlimit }, \
	{ .pattern = "CHANnel#:BWLimit?", .callback = scpi_chan_bwlimit_q }, \
	{ .pattern = "CHANnel#:DISPlay", .callback = scpi_chan_display }, \
	{ .pattern = "CHANnel#:DISPlay?", .callback = scpi_chan_display_q }, \
	{ .pattern = "CHANnel#:INVert", .callback = scpi_chan_invert }, \
	{ .pattern = "CHANnel#:INVert?", .callback = scpi_chan_invert_q }, \
	{ .pattern = "CHANnel#:PROBe", .callback = scpi_chan_probe }, \
	{ .pattern = "CHANnel#:PROBe?", .callback = scpi_chan_probe_q }, \
	{ .pattern = "CHANnel#:OFFSet", .callback = scpi_chan_offset }, \
	{ .pattern = "CHANnel#:OFFSet?", .callback = scpi_chan_offset_q }, \
	{ .pattern = "TRIGger:SWEep", .callback = scpi_trig_sweep }, \
	{ .pattern = "TRIGger:SWEep?", .callback = scpi_trig_sweep_q }, \
	{ .pattern = "TRIGger:EDGe:SOURce", .callback = scpi_trig_source }, \
	{ .pattern = "TRIGger:EDGe:SOURce?", .callback = scpi_trig_source_q }, \
	{ .pattern = "TRIGger:STATus?", .callback = scpi_trig_status_q }, \
	{ .pattern = "TFORce", .callback = scpi_trig_force }, \
	{ .pattern = "TRIGger:HALF", .callback = scpi_trig_half }, \
	{ .pattern = "SINGle", .callback = scpi_single }, \
	{ .pattern = "AUToscale", .callback = scpi_autoscale }, \
	{ .pattern = "TIMebase[:MAIN]:OFFSet", .callback = scpi_tim_offset }, \
	{ .pattern = "TIMebase[:MAIN]:OFFSet?", .callback = scpi_tim_offset_q }, \
	{ .pattern = "TIMebase:MODE", .callback = scpi_tim_mode }, \
	{ .pattern = "TIMebase:MODE?", .callback = scpi_tim_mode_q }, \
	{ .pattern = "MEASure:ITEM?", .callback = scpi_meas_item_q },

#endif
