/* Host-streamed Diag / CAN FPGA image (awto-2000#391): the SCPI thread feeds DATA blocks straight into the SSPI
 * LSC_BITSTREAM_BURST (aw2_spi1_stream_*); the mode's open routine (UI thread) owns the bus and waits. No image is held in RAM. */
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include "a2k/util/img_upload.h"
#include "a2k_board/fpga_can.h"
#include "a2k_board/fpga_diag.h"
#include "a2k_board/fpga_image.h"
#include "a2k_board/machxo2_sspi.h"
#include "a2k_board/spi1.h"
#include "mx2_load_priv.h"

LOG_MODULE_REGISTER(a2k_xo2stream, LOG_LEVEL_INF);

enum { ST_NONE, ST_PENDING, ST_STREAMING };

static struct a2k_img s_im = { .max = CONFIG_AW2_FPGA_IMG_MAX };
static K_MUTEX_DEFINE(s_m);   /* s_state, s_im */
static K_SEM_DEFINE(s_started, 0, 1);   /* owner -> BEGIN: stream open (or failed) */
static K_SEM_DEFINE(s_loaded, 0, 1);    /* owner -> END: load finished */
static int s_state, s_start_rc, s_load_rc;
static uint8_t s_cur_kind;   /* image the active mode was loaded from */
static uint32_t s_cur_len, s_cur_crc;

int fpga_img_begin(uint8_t kind, uint32_t len, uint32_t crc)
{
	int rc;

	k_mutex_lock(&s_m, K_FOREVER);
	if (s_state != ST_NONE || fpga_can_active() || fpga_diag_active()) {
		rc = -EBUSY;
	} else {
		rc = a2k_img_begin(&s_im, kind, len, crc);
		if (!rc) {
			k_sem_reset(&s_started);
			k_sem_reset(&s_loaded);
			s_state = ST_PENDING;
		}
	}
	k_mutex_unlock(&s_m);
	return rc;
}

int fpga_img_wait_stream(uint32_t timeout_ms)
{
	if (k_sem_take(&s_started, K_MSEC(timeout_ms)) == 0) {
		return s_start_rc;
	}
	k_mutex_lock(&s_m, K_FOREVER);
	const bool late = s_state != ST_PENDING;   /* the open routine started in the same instant */

	if (!late) {
		s_state = ST_NONE;
	}
	k_mutex_unlock(&s_m);
	return late ? s_start_rc : -ETIMEDOUT;
}

int fpga_img_put(const uint8_t *d, size_t n)
{
	int rc;

	k_mutex_lock(&s_m, K_FOREVER);
	rc = s_state == ST_STREAMING ? a2k_img_put(&s_im, d, n, crc32_ieee_update) : -EPROTO;
	k_mutex_unlock(&s_m);
	if (!rc) {
		rc = aw2_spi1_stream_put(d, n);
	}
	if (rc && rc != -EPROTO) {
		aw2_spi1_stream_finish(rc);
	}
	return rc;
}

int fpga_img_end(void)
{
	int rc;

	k_mutex_lock(&s_m, K_FOREVER);
	rc = s_state == ST_STREAMING ? a2k_img_end(&s_im) : -EPROTO;
	k_mutex_unlock(&s_m);
	if (rc == -EPROTO) {
		return rc;
	}
	aw2_spi1_stream_finish(rc);
	if (k_sem_take(&s_loaded, K_MSEC(CONFIG_AW2_FPGA_IMG_LOAD_MS)) != 0) {
		LOG_ERR("end: load not finished in %u ms", CONFIG_AW2_FPGA_IMG_LOAD_MS);
		return -ETIMEDOUT;
	}
	return rc ?: s_load_rc;
}

bool fpga_img_info(uint8_t kind, uint32_t *len, uint32_t *crc)
{
	const bool on = kind == FPGA_IMG_CAN ? fpga_can_active() : kind == FPGA_IMG_DIAG && fpga_diag_active();

	if (!on || s_cur_kind != kind) {
		return false;
	}
	if (len) {
		*len = s_cur_len;
	}
	if (crc) {
		*crc = s_cur_crc;
	}
	return true;
}

/* Runs in the open routine's thread, holding mx2_sspi_lock with acquisition parked. */
int mx2_stream_load(uint8_t kind, bool *active)
{
	const uint32_t t_all = k_cycle_get_32();
	size_t hl;
	const uint8_t *hdr = mx2_burst_cmd(&hl);
	int rc;

	k_mutex_lock(&s_m, K_FOREVER);
	rc = s_state == ST_PENDING && s_im.kind == kind ? 0 : -ENOEXEC;
	k_mutex_unlock(&s_m);
	if (rc) {
		return rc;
	}
	rc = mx2_load_prep(NULL);
	if (!rc) {
		aw2_spi1_stream_begin(mx2_sspi_spec(), CONFIG_AW2_FPGA_IMG_IDLE_MS);
		rc = aw2_spi1_stream_put(hdr, hl);
		if (rc) {
			aw2_spi1_stream_release();
		}
	}
	k_mutex_lock(&s_m, K_FOREVER);
	s_state = rc ? ST_NONE : ST_STREAMING;
	s_start_rc = rc;
	k_mutex_unlock(&s_m);
	k_sem_give(&s_started);
	if (!rc) {
		const uint32_t t_burst = k_cycle_get_32();

		rc = aw2_spi1_stream_wait();
		const uint32_t gap = aw2_spi1_stream_release();
		const uint32_t burst_us = k_cyc_to_us_ceil32(k_cycle_get_32() - t_burst);

		k_mutex_lock(&s_m, K_FOREVER);
		s_state = ST_NONE;
		k_mutex_unlock(&s_m);
		LOG_INF("stream: %u B, rc %d, %u us, longest gap between blocks %u ms", s_im.got, rc, burst_us, gap);
		rc = rc ?: mx2_load_post(NULL, s_im.len, burst_us, t_all);
	}
	if (rc) {
		mx2_load_recover();
	} else {
		s_cur_kind = kind;
		s_cur_len = s_im.len;
		s_cur_crc = s_im.want;
	}
	*active = rc == 0;
	s_load_rc = rc;
	k_sem_give(&s_loaded);
	return rc;
}
