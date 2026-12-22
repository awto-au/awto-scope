#ifndef MACHXO2_PRIV_H
#define MACHXO2_PRIV_H

/* Internal to machxo2_load.c / machxo2_shell.c / machxo2_burst.c. */
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/shell/shell.h>
#include <zephyr/logging/log.h>
#include <stdint.h>

#if DT_NODE_HAS_STATUS(DT_NODELABEL(machxo2_sspi), okay) && DT_NODE_HAS_STATUS(DT_NODELABEL(fpga_spi), okay) && \
	defined(CONFIG_AW2_FPGA_LOAD)
#define MX2_LOAD_ACTIVE 1
#endif

#ifdef CONFIG_AW2_FPGA
#include "fpga_priv.h"
/* Capture traffic waits while the FPGA reconfigures (and the framing switches). */
#define PARK_ACQ()   k_mutex_lock(&fpga_lock, K_FOREVER)
#define UNPARK_ACQ() k_mutex_unlock(&fpga_lock)
#else
#define PARK_ACQ()
#define UNPARK_ACQ()
#endif

/* sh == NULL: the Diag screen loads the image, messages go to the log. */
#define SH_PRINT(sh, ...) do { if (sh) { shell_print(sh, __VA_ARGS__); } else { LOG_INF(__VA_ARGS__); } } while (0)
#define SH_ERR(sh, ...)   do { if (sh) { shell_error(sh, __VA_ARGS__); } else { LOG_ERR(__VA_ARGS__); } } while (0)

#define ST_DONE   BIT(8)
#define ST_ISC_EN BIT(9)
#define ST_BUSY   BIT(12)
#define ST_FAIL   BIT(13)

/* Burst timing split (awto-2000#257): wire time vs loader thread run time vs idle vs the rest. */
struct burst_probe {
#ifdef CONFIG_SCHED_THREAD_USAGE
	k_thread_runtime_stats_t me, all;
#endif
};

static inline void burst_probe_start(struct burst_probe *bp)
{
#ifdef CONFIG_SCHED_THREAD_USAGE
	k_thread_runtime_stats_get(k_current_get(), &bp->me);
	k_thread_runtime_stats_all_get(&bp->all);
#else
	ARG_UNUSED(bp);
#endif
}

void burst_probe_report(const struct shell *sh, const struct burst_probe *bp, uint32_t bytes,
			uint32_t burst_us);

int mx2_refresh_locked(const struct shell *sh);
void mx2_afe_resend(const struct shell *sh);
void mx2_report_ids(const struct shell *sh);
int mx2_load_sram(const struct shell *sh);

#endif
