/* MachXO2 SSPI configuration port, READ-ONLY: IDs, status, config flash / UFM dump.
 * Command set: Lattice FPGA-TN-02155 (TN1204) Table 9.3. No erase/program opcode is sent. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>

#define SSPI_NODE DT_NODELABEL(machxo2_sspi)
#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && defined(CONFIG_SHELL)

static struct spi_dt_spec s_sspi = SPI_DT_SPEC_GET(
	SSPI_NODE, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

#define OP_IDCODE      0xE0
#define OP_USERCODE    0xC0
#define OP_TRACEID     0x19
#define OP_ENABLE_X    0x74   /* transparent: user design keeps running */
#define OP_CHECK_BUSY  0xF0
#define OP_READ_STATUS 0x3C
#define OP_INIT_CFG    0x46
#define OP_INIT_UFM    0x47
#define OP_READ_CFG    0x73
#define OP_READ_UFM    0xCA
#define OP_READ_FEAT   0xE7
#define OP_READ_FEABIT 0xFB
#define OP_DISABLE     0x26
#define OP_NOOP        0xFF

#define ST_DONE     BIT(8)
#define ST_ISC_EN   BIT(9)
#define ST_READ_EN  BIT(11)   /* 0 = read-protected (security bit or password) */
#define ST_BUSY     BIT(12)
#define ST_FAIL     BIT(13)

#define PAGE        16
#define CFG_PAGES   2175      /* LCMXO2-1200, TN-02155 Table 9.1 */
#define UFM_PAGES   511
#define CHUNK       32        /* pages per read command (+1 duplicate page, TN p75) */

static uint8_t s_buf[4 + (CHUNK + 1) * PAGE];

/* One CS-framed transaction: 4-byte command (opcode + 3 operands), then n bytes read */
static int xfer(const uint8_t cmd[4], uint8_t *rd, size_t n)
{
	uint8_t tx_cmd[4];

	memcpy(tx_cmd, cmd, 4);
	const struct spi_buf tb[2] = { { .buf = tx_cmd, .len = 4 }, { .buf = NULL, .len = n } };
	const struct spi_buf rb[2] = { { .buf = NULL, .len = 4 }, { .buf = rd, .len = n } };
	const struct spi_buf_set txs = { .buffers = tb, .count = n ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb, .count = n ? 2 : 1 };

	return aw2_spi1_transceive(&s_sspi, &txs, n ? &rxs : NULL);
}

static uint32_t be32(const uint8_t *b) { return sys_get_be32(b); }

static int read32(uint8_t op, uint32_t *v)
{
	uint8_t c[4] = { op, 0, 0, 0 }, r[4];
	int rc = xfer(c, r, 4);

	*v = be32(r);
	return rc;
}

static int cmd_id(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	uint32_t id, uc, st;
	uint8_t c[4] = { OP_TRACEID, 0, 0, 0 }, tr[8];

	if (read32(OP_IDCODE, &id) || read32(OP_USERCODE, &uc) || xfer(c, tr, 8) ||
	    read32(OP_READ_STATUS, &st)) {
		shell_error(sh, "sspi: spi error");
		return -EIO;
	}
	shell_print(sh, "IDCODE 0x%08x (LCMXO2-1200 = 0x012ba043)  USERCODE 0x%08x", id, uc);
	shell_print(sh, "TraceID %02x%02x%02x%02x%02x%02x%02x%02x  status 0x%08x",
		    tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7], st);
	shell_print(sh, "  DONE=%d ISC=%d READ_EN=%d BUSY=%d FAIL=%d",
		    !!(st & ST_DONE), !!(st & ST_ISC_EN), !!(st & ST_READ_EN),
		    !!(st & ST_BUSY), !!(st & ST_FAIL));
	return 0;
}

/* TN-02155: enable takes 5 us; wait that -10 %, then poll busy. 8 polls x 1 us = 1.6x the
 * enable time; expiry = error, interface disabled again. */
static int enable_x(const struct shell *sh)
{
	uint8_t c[4] = { OP_ENABLE_X, 0x08, 0x00, 0x00 };
	uint8_t b[4] = { OP_CHECK_BUSY, 0, 0, 0 }, busy = 0x80;

	if (xfer(c, NULL, 0)) {
		return -EIO;
	}
	k_busy_wait(4);
	for (int i = 0; i < 8 && (busy & 0x80); i++) {
		xfer(b, &busy, 1);
		k_busy_wait(1);
	}
	if (busy & 0x80) {
		shell_error(sh, "sspi: still busy 12 us after ISC_ENABLE_X");
		return -ETIMEDOUT;
	}
	return 0;
}

static void disable(void)
{
	uint8_t d[4] = { OP_DISABLE, 0, 0, 0 }, n[4] = { OP_NOOP, 0xFF, 0xFF, 0xFF };

	xfer(d, NULL, 0);
	xfer(n, NULL, 0);
}

/* `sspi dump cfg|ufm|feature`: hex dump, one 16-byte page per line "pNNNN: <32 hex>" */
static int cmd_dump(const struct shell *sh, size_t argc, char **argv)
{
	bool ufm = strcmp(argv[1], "ufm") == 0, feat = strcmp(argv[1], "feature") == 0;
	uint32_t st;
	int rc = enable_x(sh);

	if (rc) {
		disable();
		return rc;
	}
	read32(OP_READ_STATUS, &st);
	shell_print(sh, "status 0x%08x READ_EN=%d", st, !!(st & ST_READ_EN));
	if (!(st & ST_READ_EN)) {
		shell_error(sh, "sspi: read-protected (security bit or password); no dump");
		disable();
		return -EACCES;
	}
	if (feat) {
		uint8_t c[4] = { OP_READ_FEAT, 0, 0, 0 }, f[8];
		uint8_t c2[4] = { OP_READ_FEABIT, 0, 0, 0 }, fb[2];

		xfer(c, f, 8);
		xfer(c2, fb, 2);
		shell_print(sh, "feature row %02x%02x%02x%02x%02x%02x%02x%02x  feabits %02x%02x",
			    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], fb[0], fb[1]);
		disable();
		return 0;
	}
	uint8_t init[4] = { ufm ? OP_INIT_UFM : OP_INIT_CFG, 0, 0, 0 };
	int total = ufm ? UFM_PAGES : CFG_PAGES;

	xfer(init, NULL, 0);
	for (int p = 0; p < total; p += CHUNK) {
		int n = MIN(CHUNK, total - p);
		uint16_t cnt = n + 1;   /* first page comes twice */
		uint8_t c[4] = { ufm ? OP_READ_UFM : OP_READ_CFG, 0x10, cnt >> 8, cnt & 0xFF };

		if (xfer(c, s_buf, (size_t)cnt * PAGE)) {
			shell_error(sh, "sspi: spi error at page %d", p);
			disable();
			return -EIO;
		}
		for (int i = 0; i < n; i++) {
			const uint8_t *d = &s_buf[(i + 1) * PAGE];
			char hex[PAGE * 2 + 1];

			for (int k = 0; k < PAGE; k++) {
				snprintf(&hex[k * 2], 3, "%02x", d[k]);
			}
			shell_print(sh, "p%04d: %s", p + i, hex);
		}
	}
	disable();
	shell_print(sh, "sspi: %s dump done, %d pages", ufm ? "ufm" : "cfg", total);
	return 0;
}

/* `sspi hz <n>`: SPI clock for this port (bring-up: find where MISO reads change) */
static int cmd_hz(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	s_sspi.config.frequency = strtoul(argv[1], NULL, 0);
	shell_print(sh, "sspi: %u Hz requested", s_sspi.config.frequency);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_sspi,
	SHELL_CMD_ARG(hz, NULL, "hz <n>: SPI clock request", cmd_hz, 2, 0),
	SHELL_CMD(id, NULL, "IDCODE, USERCODE, TraceID, status (no enable)", cmd_id),
	SHELL_CMD_ARG(dump, NULL, "dump cfg|ufm|feature (transparent, read-only)", cmd_dump, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(sspi, &sub_sspi, "MachXO2 SSPI config port, read-only", NULL);

#endif
