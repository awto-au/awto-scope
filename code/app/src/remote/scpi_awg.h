#ifndef REMOTE_SCPI_AWG_H
#define REMOTE_SCPI_AWG_H

#include <scpi/scpi.h>

#ifndef SCPI_ERROR_DATA_OUT_OF_RANGE
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#endif
#ifndef SCPI_ERROR_HARDWARE_ERROR
#define SCPI_ERROR_HARDWARE_ERROR (-240)
#endif

scpi_result_t scpi_awg_volt(scpi_t *ctx);
scpi_result_t scpi_awg_volt_q(scpi_t *ctx);
scpi_result_t scpi_awg_offs(scpi_t *ctx);
scpi_result_t scpi_awg_offs_q(scpi_t *ctx);
scpi_result_t scpi_awg_output(scpi_t *ctx);
scpi_result_t scpi_awg_output_q(scpi_t *ctx);
scpi_result_t scpi_awg_freq(scpi_t *ctx);
scpi_result_t scpi_awg_freq_q(scpi_t *ctx);
scpi_result_t scpi_awg_dcycle(scpi_t *ctx);
scpi_result_t scpi_awg_dcycle_q(scpi_t *ctx);
scpi_result_t scpi_awg_symm(scpi_t *ctx);
scpi_result_t scpi_awg_symm_q(scpi_t *ctx);
scpi_result_t scpi_awg_trap_rise(scpi_t *ctx);
scpi_result_t scpi_awg_trap_rise_q(scpi_t *ctx);
scpi_result_t scpi_awg_trap_high(scpi_t *ctx);
scpi_result_t scpi_awg_trap_high_q(scpi_t *ctx);
scpi_result_t scpi_awg_trap_fall(scpi_t *ctx);
scpi_result_t scpi_awg_trap_fall_q(scpi_t *ctx);
scpi_result_t scpi_awg_arb_data(scpi_t *ctx);
scpi_result_t scpi_awg_func(scpi_t *ctx);
scpi_result_t scpi_awg_func_q(scpi_t *ctx);
scpi_result_t scpi_pcomp(scpi_t *ctx);
scpi_result_t scpi_pcomp_q(scpi_t *ctx);

#endif
