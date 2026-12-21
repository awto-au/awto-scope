/* Private to ufm_spi.c / ufm_store.c / ufm_shell.c. Public API: a2k_board/ufm.h. */
#ifndef UFM_PRIV_H
#define UFM_PRIV_H

#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include "a2k_board/ufm.h"
#include "a2k_board/machxo2_sspi.h"

#define SSPI_NODE DT_NODELABEL(machxo2_sspi)
#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && defined(CONFIG_AW2_UFM)

struct ufm_idx {
	uint32_t seq;
	uint16_t page;
	uint16_t len;
};

#define ufm_lock mx2_sspi_lock   /* UFM sessions share the SSPI owner lock */
extern struct ufm_idx ufm_idx[UFM_ID_COUNT];

/* Session helpers: call with ufm_lock held. */
int ufm_begin(void);
void ufm_end(void);
int ufm_rd_locked(unsigned int first, unsigned int n, uint8_t *out);
int ufm_prog_locked(unsigned int page, const uint8_t *d16);
int ufm_erase_locked(void);
bool ufm_zero16(const uint8_t *p);

#endif
#endif
