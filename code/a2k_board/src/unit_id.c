/* Unit identity: Hantek serial (MachXO2 UFM, read-only), MCU UID, AWG-present flag. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "a2k_board/unit_id.h"
#include "a2k_board/stock_fpga.h"

LOG_MODULE_REGISTER(unit_id, LOG_LEVEL_INF);

#define SSPI_NODE DT_NODELABEL(machxo2_sspi)
#define HAVE_SSPI DT_NODE_HAS_STATUS(SSPI_NODE, okay)   /* IDCODE check gates the read (Renode fails it) */

#define IDCODE_LCMXO2_1200 0x012ba043u

#define UFM_SERIAL_OFF  0x2B0
#define PAGE            16
#define SERIAL_PAGE0    (UFM_SERIAL_OFF / PAGE)
#define SERIAL_PAGES    (UNIT_SERIAL_LEN / PAGE)
#define CHUNK_PAGES     4   /* pages per read command: 5 x 16 B on the stack, first page repeats */

static char s_hantek[UNIT_ID_STR_LEN];
static char s_id[UNIT_ID_STR_LEN];
static char s_model[] = "2D82AUTO";
static uint8_t s_uid[UNIT_UID_LEN];
static int8_t s_awg = -1;
static bool s_serial_ok;

#if HAVE_SSPI
static const struct spi_dt_spec s_sspi = SPI_DT_SPEC_GET(
	SSPI_NODE, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

#define OP_IDCODE     0xE0
#define OP_USERCODE   0xC0
#define OP_TRACEID    0x19
#define OP_ENABLE_X   0x74
#define OP_CHECK_BUSY 0xF0
#define OP_READ_STATUS 0x3C
#define OP_INIT_UFM   0x47
#define OP_READ_UFM   0xCA
#define OP_DISABLE    0x26
#define OP_NOOP       0xFF
#define ST_READ_EN    BIT(11)

static int xfer(const uint8_t cmd[4], uint8_t *rd, size_t n)
{
	uint8_t c[4];

	memcpy(c, cmd, 4);
	const struct spi_buf tb[2] = { { .buf = c, .len = 4 }, { .buf = NULL, .len = n } };
	const struct spi_buf rb[2] = { { .buf = NULL, .len = 4 }, { .buf = rd, .len = n } };
	const struct spi_buf_set txs = { .buffers = tb, .count = n ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb, .count = n ? 2 : 1 };

	return aw2_spi1_transceive(&s_sspi, &txs, n ? &rxs : NULL);
}

static int read32(uint8_t op, uint32_t *v)
{
	uint8_t c[4] = { op, 0, 0, 0 }, r[4];
	int rc = xfer(c, r, 4);

	*v = sys_get_be32(r);
	return rc;
}

/* TN-02155: enable takes 5 us; wait that -10 %, then 8 busy polls of 1 us = 1.6x. Expiry: error. */
static int enable_x(void)
{
	uint8_t c[4] = { OP_ENABLE_X, 0x08, 0, 0 }, b[4] = { OP_CHECK_BUSY, 0, 0, 0 };
	uint8_t busy = 0x80;

	if (xfer(c, NULL, 0)) {
		return -EIO;
	}
	k_busy_wait(4);
	for (int i = 0; i < 8 && (busy & 0x80); i++) {
		xfer(b, &busy, 1);
		k_busy_wait(1);
	}
	if (busy & 0x80) {
		LOG_WRN("sspi busy 12 us after ISC_ENABLE_X (limit 8 polls), FPGA absent?");
		return -ETIMEDOUT;
	}
	return 0;
}

static void disable_x(void)
{
	uint8_t d[4] = { OP_DISABLE, 0, 0, 0 }, n[4] = { OP_NOOP, 0xFF, 0xFF, 0xFF };

	xfer(d, NULL, 0);
	xfer(n, NULL, 0);
}

/* UFM pages SERIAL_PAGE0.. via sequential LSC_READ_UFM (first page of each command repeats). */
static int read_ufm_serial(uint8_t out[UNIT_SERIAL_LEN])
{
	uint8_t buf[(CHUNK_PAGES + 1) * PAGE], init[4] = { OP_INIT_UFM, 0, 0, 0 };
	uint32_t st;
	int rc = enable_x();

	if (rc) {
		disable_x();
		return rc;
	}
	read32(OP_READ_STATUS, &st);
	if (!(st & ST_READ_EN)) {
		disable_x();
		return -EACCES;
	}
	xfer(init, NULL, 0);
	for (int p = 0; p < SERIAL_PAGE0 + SERIAL_PAGES; p += CHUNK_PAGES) {
		uint8_t c[4] = { OP_READ_UFM, 0x10, 0, CHUNK_PAGES + 1 };

		if (xfer(c, buf, sizeof(buf))) {
			disable_x();
			return -EIO;
		}
		for (int i = 0; i < CHUNK_PAGES; i++) {
			int page = p + i - SERIAL_PAGE0;

			if (page >= 0 && page < SERIAL_PAGES) {
				memcpy(&out[page * PAGE], &buf[(i + 1) * PAGE], PAGE);
			}
		}
	}
	disable_x();
	return 0;
}
#endif /* HAVE_SSPI */

static bool serial_ok(const uint8_t *s)
{
	size_t n = strnlen((const char *)s, UNIT_SERIAL_LEN);

	if (n < 3 || n == UNIT_SERIAL_LEN || !memchr(s, '-', n)) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		if (!isprint(s[i]) || s[i] == ' ') {
			return false;
		}
	}
	return true;
}

void unit_id_init(void)
{
	uint8_t ufm[UNIT_SERIAL_LEN];

	hwinfo_get_device_id(s_uid, sizeof(s_uid));
#if HAVE_SSPI
	uint32_t id;

	if (read32(OP_IDCODE, &id) || id != IDCODE_LCMXO2_1200) {
		LOG_WRN("sspi IDCODE 0x%08x, UFM serial skipped", id);
	} else if (read_ufm_serial(ufm) == 0 && serial_ok(ufm)) {
		memcpy(s_hantek, ufm, UNIT_SERIAL_LEN);
		s_serial_ok = true;
	}
#else
	ARG_UNUSED(ufm);
#endif
#if defined(CONFIG_AW2_STOCK_FPGA)
	s_awg = stock_fpga_awg_present();
#endif
	for (int i = 0; i < UNIT_UID_LEN; i++) {
		snprintf(&s_id[i * 2], 3, "%02X", s_uid[i]);
	}
	if (s_serial_ok) {
		strcpy(s_id, s_hantek);
	}
	s_model[1] = (s_awg == 0) ? 'C' : 'D';
	LOG_INF("unit id: serial %s, awg %d", s_serial_ok ? "ok" : "none", s_awg);
}

bool unit_id_serial_valid(void) { return s_serial_ok; }
const char *unit_id_serial(void) { return s_id; }
const char *unit_id_hantek_serial(void) { return s_hantek; }
const uint8_t *unit_id_uid(void) { return s_uid; }
int unit_id_awg_present(void) { return s_awg; }
const char *unit_id_model(void) { return s_model; }

#if defined(CONFIG_SHELL)
static int cmd_id(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	const char *sfx = strchr(s_hantek, '-');

	shell_print(sh, "serial  %s", s_serial_ok ? s_hantek : "(none)");
	shell_print(sh, "suffix  %.2s", (s_serial_ok && sfx) ? sfx + 1 : "-");
	shell_print(sh, "uid     %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
		    s_uid[0], s_uid[1], s_uid[2], s_uid[3], s_uid[4], s_uid[5], s_uid[6],
		    s_uid[7], s_uid[8], s_uid[9], s_uid[10], s_uid[11]);
	shell_print(sh, "awg     %s", s_awg < 0 ? "unknown" : s_awg ? "present" : "absent");
	shell_print(sh, "model   %s", s_model);
#if HAVE_SSPI
	uint32_t id, uc;
	uint8_t c[4] = { OP_TRACEID, 0, 0, 0 }, tr[8];

	if (read32(OP_IDCODE, &id) || read32(OP_USERCODE, &uc) || xfer(c, tr, 8)) {
		shell_error(sh, "fpga   sspi error");
		return -EIO;
	}
	shell_print(sh, "fpga    IDCODE %08x USERCODE %08x TraceID %02x%02x%02x%02x%02x%02x%02x%02x",
		    id, uc, tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7]);
#endif
	return 0;
}
SHELL_CMD_REGISTER(id, NULL, "unit identity: serial, UID, FPGA IDs, AWG", cmd_id);
#endif

/* Overrides Zephyr's weak USB serial-number hook; text is padded to CONFIG_USB_DEVICE_SN. */
uint8_t *usb_update_sn_string_descriptor(void)
{
	static uint8_t sn[UNIT_SERIAL_LEN + 1];

	memset(sn, ' ', UNIT_SERIAL_LEN);
	sn[UNIT_SERIAL_LEN] = 0;
	memcpy(sn, s_id, MIN(strlen(s_id), (size_t)UNIT_SERIAL_LEN));
	return sn;
}
