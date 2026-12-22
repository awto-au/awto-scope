#ifndef REMOTE_SCPI_MISC_H
#define REMOTE_SCPI_MISC_H

/* System, save / recall, cursor and preset commands (V07 parity, awto-2000#280). */
#include <scpi/scpi.h>

scpi_result_t scpi_sav(scpi_t *ctx);
scpi_result_t scpi_rcl(scpi_t *ctx);
scpi_result_t scpi_acq_mdepth(scpi_t *ctx);
scpi_result_t scpi_acq_mdepth_q(scpi_t *ctx);
scpi_result_t scpi_acq_digital(scpi_t *ctx);
scpi_result_t scpi_acq_digital_q(scpi_t *ctx);
scpi_result_t scpi_acq_dig_family(scpi_t *ctx);
scpi_result_t scpi_acq_dig_family_q(scpi_t *ctx);
scpi_result_t scpi_acq_dig_low(scpi_t *ctx);
scpi_result_t scpi_acq_dig_low_q(scpi_t *ctx);
scpi_result_t scpi_acq_dig_high(scpi_t *ctx);
scpi_result_t scpi_acq_dig_high_q(scpi_t *ctx);
scpi_result_t scpi_auto_preset(scpi_t *ctx);
scpi_result_t scpi_cal_start(scpi_t *ctx);
scpi_result_t scpi_cal_status_q(scpi_t *ctx);
scpi_result_t scpi_cal_abort(scpi_t *ctx);
scpi_result_t scpi_cal_verify_start(scpi_t *ctx);
scpi_result_t scpi_cal_verify_q(scpi_t *ctx);
scpi_result_t scpi_cal_times_q(scpi_t *ctx);
scpi_result_t scpi_cal_show_q(scpi_t *ctx);
scpi_result_t scpi_cal_diff_q(scpi_t *ctx);
scpi_result_t scpi_save_wave(scpi_t *ctx);
scpi_result_t scpi_load_wave(scpi_t *ctx);
scpi_result_t scpi_sys_back(scpi_t *ctx);
scpi_result_t scpi_sys_build_q(scpi_t *ctx);
scpi_result_t scpi_sys_back_q(scpi_t *ctx);
scpi_result_t scpi_sys_back_tim(scpi_t *ctx);
scpi_result_t scpi_sys_back_tim_q(scpi_t *ctx);
scpi_result_t scpi_sys_pow_auto(scpi_t *ctx);
scpi_result_t scpi_sys_pow_auto_q(scpi_t *ctx);
scpi_result_t scpi_sys_beep(scpi_t *ctx);
scpi_result_t scpi_sys_beep_q(scpi_t *ctx);
scpi_result_t scpi_sys_info_q(scpi_t *ctx);
scpi_result_t scpi_sys_serial(scpi_t *ctx);
scpi_result_t scpi_sys_serial_q(scpi_t *ctx);
scpi_result_t scpi_sys_batt_q(scpi_t *ctx);
scpi_result_t scpi_sys_persist_q(scpi_t *ctx);
scpi_result_t scpi_cal_valid_q(scpi_t *ctx);
scpi_result_t scpi_sys_usbmode(scpi_t *ctx);
scpi_result_t scpi_sys_usbmode_q(scpi_t *ctx);
scpi_result_t scpi_sys_uid_q(scpi_t *ctx);
scpi_result_t scpi_sys_stacks_q(scpi_t *ctx);
scpi_result_t scpi_curs_mode(scpi_t *ctx);
scpi_result_t scpi_curs_mode_q(scpi_t *ctx);
scpi_result_t scpi_curs_source(scpi_t *ctx);
scpi_result_t scpi_curs_source_q(scpi_t *ctx);
scpi_result_t scpi_curs_type(scpi_t *ctx);
scpi_result_t scpi_curs_type_q(scpi_t *ctx);
scpi_result_t scpi_curs_cax(scpi_t *ctx);
scpi_result_t scpi_curs_cax_q(scpi_t *ctx);
scpi_result_t scpi_curs_cbx(scpi_t *ctx);
scpi_result_t scpi_curs_cbx_q(scpi_t *ctx);
scpi_result_t scpi_curs_cay(scpi_t *ctx);
scpi_result_t scpi_curs_cay_q(scpi_t *ctx);
scpi_result_t scpi_curs_cby(scpi_t *ctx);
scpi_result_t scpi_curs_cby_q(scpi_t *ctx);
scpi_result_t scpi_curs_xdel_q(scpi_t *ctx);
scpi_result_t scpi_curs_ydel_q(scpi_t *ctx);
scpi_result_t scpi_curs_ixdel_q(scpi_t *ctx);

#define SCPI_MISC_COMMANDS \
	{ .pattern = "*SAV", .callback = scpi_sav }, \
	{ .pattern = "*RCL", .callback = scpi_rcl }, \
	{ .pattern = "ACQuire:MDEPth", .callback = scpi_acq_mdepth }, \
	{ .pattern = "ACQuire:MDEPth?", .callback = scpi_acq_mdepth_q }, \
	{ .pattern = "ACQuire:DIGital", .callback = scpi_acq_digital }, \
	{ .pattern = "ACQuire:DIGital?", .callback = scpi_acq_digital_q }, \
	{ .pattern = "ACQuire:DIGital:FAMily", .callback = scpi_acq_dig_family }, \
	{ .pattern = "ACQuire:DIGital:FAMily?", .callback = scpi_acq_dig_family_q }, \
	{ .pattern = "ACQuire:DIGital:THReshold:LOW", .callback = scpi_acq_dig_low }, \
	{ .pattern = "ACQuire:DIGital:THReshold:LOW?", .callback = scpi_acq_dig_low_q }, \
	{ .pattern = "ACQuire:DIGital:THReshold:HIGH", .callback = scpi_acq_dig_high }, \
	{ .pattern = "ACQuire:DIGital:THReshold:HIGH?", .callback = scpi_acq_dig_high_q }, \
	{ .pattern = "AUTomotive:PRESet", .callback = scpi_auto_preset }, \
	{ .pattern = "CALibrate:STARt", .callback = scpi_cal_start }, \
	{ .pattern = "CALibrate:STATus?", .callback = scpi_cal_status_q }, \
	{ .pattern = "CALibrate:ABORt", .callback = scpi_cal_abort }, \
	{ .pattern = "CALibrate:VERify:STARt", .callback = scpi_cal_verify_start }, \
	{ .pattern = "CALibrate:VERify?", .callback = scpi_cal_verify_q }, \
	{ .pattern = "CALibrate:TIMes?", .callback = scpi_cal_times_q }, \
	{ .pattern = "CALibrate:SHOW?", .callback = scpi_cal_show_q }, \
	{ .pattern = "CALibrate:VALid?", .callback = scpi_cal_valid_q }, \
	{ .pattern = "SYSTem:SETTings:ERRor?", .callback = scpi_sys_persist_q }, \
	{ .pattern = "CALibrate:DIFF?", .callback = scpi_cal_diff_q }, \
	{ .pattern = "SAVE:WAVeform", .callback = scpi_save_wave }, \
	{ .pattern = "LOAD:WAVeform", .callback = scpi_load_wave }, \
	{ .pattern = "SYSTem:BACKlight", .callback = scpi_sys_back }, \
	{ .pattern = "SYSTem:BACKlight?", .callback = scpi_sys_back_q }, \
	{ .pattern = "SYSTem:BACKlight:TIMeout", .callback = scpi_sys_back_tim }, \
	{ .pattern = "SYSTem:BACKlight:TIMeout?", .callback = scpi_sys_back_tim_q }, \
	{ .pattern = "SYSTem:POWer:AUTOoff", .callback = scpi_sys_pow_auto }, \
	{ .pattern = "SYSTem:POWer:AUTOoff?", .callback = scpi_sys_pow_auto_q }, \
	{ .pattern = "SYSTem:BEEPer", .callback = scpi_sys_beep }, \
	{ .pattern = "SYSTem:BEEPer?", .callback = scpi_sys_beep_q }, \
	{ .pattern = "SYSTem:INFO?", .callback = scpi_sys_info_q }, \
	{ .pattern = "SYSTem:SERial", .callback = scpi_sys_serial }, \
	{ .pattern = "SYSTem:SERial?", .callback = scpi_sys_serial_q }, \
	{ .pattern = "SYSTem:BATTery?", .callback = scpi_sys_batt_q }, \
	{ .pattern = "SYSTem:UID?", .callback = scpi_sys_uid_q }, \
	{ .pattern = "SYSTem:STACks?", .callback = scpi_sys_stacks_q }, \
	{ .pattern = "SYSTem:USBMode", .callback = scpi_sys_usbmode }, \
	{ .pattern = "SYSTem:USBMode?", .callback = scpi_sys_usbmode_q }, \
	{ .pattern = "CURSor:MODE", .callback = scpi_curs_mode }, \
	{ .pattern = "CURSor:MODE?", .callback = scpi_curs_mode_q }, \
	{ .pattern = "CURSor:MANual:SOURce", .callback = scpi_curs_source }, \
	{ .pattern = "CURSor:MANual:SOURce?", .callback = scpi_curs_source_q }, \
	{ .pattern = "CURSor:MANual:TYPE", .callback = scpi_curs_type }, \
	{ .pattern = "CURSor:MANual:TYPE?", .callback = scpi_curs_type_q }, \
	{ .pattern = "CURSor:MANual:CAX", .callback = scpi_curs_cax }, \
	{ .pattern = "CURSor:MANual:CAX?", .callback = scpi_curs_cax_q }, \
	{ .pattern = "CURSor:MANual:CBX", .callback = scpi_curs_cbx }, \
	{ .pattern = "CURSor:MANual:CBX?", .callback = scpi_curs_cbx_q }, \
	{ .pattern = "CURSor:MANual:CAY", .callback = scpi_curs_cay }, \
	{ .pattern = "CURSor:MANual:CAY?", .callback = scpi_curs_cay_q }, \
	{ .pattern = "CURSor:MANual:CBY", .callback = scpi_curs_cby }, \
	{ .pattern = "CURSor:MANual:CBY?", .callback = scpi_curs_cby_q }, \
	{ .pattern = "CURSor:MANual:XDELta?", .callback = scpi_curs_xdel_q }, \
	{ .pattern = "CURSor:MANual:YDELta?", .callback = scpi_curs_ydel_q }, \
	{ .pattern = "CURSor:MANual:IXDELta?", .callback = scpi_curs_ixdel_q }, \
	{ .pattern = "CURSor:MANual:IXDelta?", .callback = scpi_curs_ixdel_q },

#endif
