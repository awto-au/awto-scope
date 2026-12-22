/* MachXO2 SSPI configuration port: shared transfer code (xfer, ID reads, enable/disable) and the
 * READ-ONLY `sspi` shell (IDs, status, config flash / UFM dump). No erase/program opcode is sent here.
 * Command set: Lattice FPGA-TN-02155 (TN1204) Table 9.3. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>
#include "a2k_board/machxo2_sspi.h"

#define SSPI_NODE DT_NODELABEL(machxo2_sspi)
#if DT_NODE_HAS_STATUS(SSPI_NODE, okay)

static struct spi_dt_spec s_sspi = SPI_DT_SPEC_GET(
	SSPI_NODE, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

const struct spi_dt_spec *mx2_sspi_spec(void)
{
	return &s_sspi;
}

int mx2_sspi_xfer(const uint8_t *cmd, size_t ncmd, uint8_t *rd, size_t n)
{
	uint8_t tx_cmd[4];

	__ASSERT_NO_MSG(ncmd <= sizeof(tx_cmd));
	memcpy(tx_cmd, cmd, ncmd);
	const struct spi_buf tb[2] = { { .buf = tx_cmd, .len = ncmd }, { .buf = NULL, .len = n } };
	const struct spi_buf rb[2] = { { .buf = NULL, .len = ncmd }, { .buf = rd, .len = n } };
	const struct spi_buf_set txs = { .buffers = tb, .count = n ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb, .count = n ? 2 : 1 };

	return aw2_spi1_transceive(&s_sspi, &txs, n ? &rxs : NULL);
}

int mx2_sspi_read32(const uint8_t *cmd, size_t ncmd, uint32_t *v)
{
	uint8_t r[4];
	int rc = mx2_sspi_xfer(cmd, ncmd, r, 4);

	*v = sys_get_be32(r);
	return rc;
}

K_MUTEX_DEFINE(mx2_sspi_lock);

int mx2_sspi_op32(uint8_t op, uint32_t *v)
{
	const uint8_t c[4] = { op, 0, 0, 0 };

	return mx2_sspi_read32(c, sizeof(c), v);
}

/* TN-02155: wait the ISC_ENABLE time less the delay margin, then 8 busy polls. Expiry: -ETIMEDOUT. */
int mx2_sspi_enable_x(void)
{
	const uint8_t c[4] = { MX2_OP_ENABLE_X, 0x08, 0x00, 0x00 };
	const uint8_t b[4] = { MX2_OP_CHECK_BUSY, 0, 0, 0 };
	uint8_t busy = 0x80;

	if (mx2_sspi_xfer(c, sizeof(c), NULL, 0)) {
		return -EIO;
	}
	k_busy_wait(4);
	for (int i = 0; i < 8 && (busy & 0x80); i++) {
		mx2_sspi_xfer(b, sizeof(b), &busy, 1);
		k_busy_wait(1);
	}
	return (busy & 0x80) ? -ETIMEDOUT : 0;
}

uint8_t mx2_sspi_page_buf[MX2_SSPI_PAGE_BUF_LEN];

void mx2_sspi_disable(void)
{
	const uint8_t d[4] = { MX2_OP_DISABLE, 0, 0, 0 }, n[4] = { MX2_OP_NOOP, 0xFF, 0xFF, 0xFF };

	mx2_sspi_xfer(d, sizeof(d), NULL, 0);
	mx2_sspi_xfer(n, sizeof(n), NULL, 0);
}

#if defined(CONFIG_AW2_SSPI) || defined(CONFIG_AW2_FPGA_LOAD)
#include <zephyr/shell/shell.h>

int mx2_sspi_read_ids(struct mx2_ids *i)
{
	const uint8_t c[4] = { MX2_OP_TRACEID, 0, 0, 0 };

	k_mutex_lock(&mx2_sspi_lock, K_FOREVER);
	int rc = mx2_sspi_op32(MX2_OP_IDCODE, &i->id) || mx2_sspi_op32(MX2_OP_USERCODE, &i->uc) ||
		 mx2_sspi_xfer(c, sizeof(c), i->tr, 8) || mx2_sspi_op32(MX2_OP_READ_STATUS, &i->st);

	k_mutex_unlock(&mx2_sspi_lock);
	return rc;
}

void mx2_sspi_print_ids(const struct shell *sh, const struct mx2_ids *i)
{
	shell_print(sh, "IDCODE 0x%08x (LCMXO2-1200 = 0x012ba043)  USERCODE 0x%08x", i->id, i->uc);
	shell_print(sh, "TraceID %02x%02x%02x%02x%02x%02x%02x%02x  status 0x%08x", i->tr[0], i->tr[1],
		    i->tr[2], i->tr[3], i->tr[4], i->tr[5], i->tr[6], i->tr[7], i->st);
}
#endif

#if defined(CONFIG_AW2_SSPI)

#include <stdlib.h>

#define OP_INIT_CFG    0x46
#define OP_READ_CFG    0x73
#define OP_READ_FEAT   0xE7
#define OP_READ_FEABIT 0xFB

#define ST_DONE     BIT(8)
#define ST_ISC_EN   BIT(9)
#define ST_BUSY     BIT(12)
#define ST_FAIL     BIT(13)

#define PAGE        16
#define CFG_PAGES   2175      /* LCMXO2-1200, TN-02155 Table 9.1 */
#define UFM_PAGES   511
#define CHUNK       32        /* pages per read command (+1 duplicate page, TN p75) */

#define s_buf mx2_sspi_page_buf

static int xfer(const uint8_t cmd[4], uint8_t *rd, size_t n)
{
	return mx2_sspi_xfer(cmd, 4, rd, n);
}

static int read32(uint8_t op, uint32_t *v)
{
	return mx2_sspi_op32(op, v);
}

static void disable(void)
{
	mx2_sspi_disable();
}

/* Enable with a shell error on timeout. */
static int enable_x(const struct shell *sh)
{
	int rc = mx2_sspi_enable_x();

	if (rc == -ETIMEDOUT) {
		shell_error(sh, "sspi: still busy 12 us after ISC_ENABLE_X");
	}
	return rc;
}

static int cmd_id(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	struct mx2_ids i;

	if (mx2_sspi_read_ids(&i)) {
		shell_error(sh, "sspi: spi error");
		return -EIO;
	}
	mx2_sspi_print_ids(sh, &i);
	shell_print(sh, "  DONE=%d ISC=%d READ_EN=%d BUSY=%d FAIL=%d",
		    !!(i.st & ST_DONE), !!(i.st & ST_ISC_EN), !!(i.st & MX2_ST_READ_EN),
		    !!(i.st & ST_BUSY), !!(i.st & ST_FAIL));
	return 0;
}

/* `sspi dump cfg|ufm|feature`: hex dump, one 16-byte page per line "pNNNN: <32 hex>" */
static int dump_locked(const struct shell *sh, size_t argc, char **argv)
{
	bool ufm = strcmp(argv[1], "ufm") == 0, feat = strcmp(argv[1], "feature") == 0;
	uint32_t st;
	int rc = enable_x(sh);

	if (rc) {
		disable();
		return rc;
	}
	read32(MX2_OP_READ_STATUS, &st);
	shell_print(sh, "status 0x%08x READ_EN=%d", st, !!(st & MX2_ST_READ_EN));
	if (!(st & MX2_ST_READ_EN)) {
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
	uint8_t init[4] = { ufm ? MX2_OP_INIT_UFM : OP_INIT_CFG, 0, 0, 0 };
	int total = ufm ? UFM_PAGES : CFG_PAGES;

	xfer(init, NULL, 0);
	for (int p = 0; p < total; p += CHUNK) {
		int n = MIN(CHUNK, total - p);
		uint16_t cnt = n + 1;   /* first page comes twice */
		uint8_t c[4] = { ufm ? MX2_OP_READ_UFM : OP_READ_CFG, 0x10, cnt >> 8, cnt & 0xFF };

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
static int cmd_dump(const struct shell *sh, size_t argc, char **argv)
{
	k_mutex_lock(&mx2_sspi_lock, K_FOREVER);
	int rc = dump_locked(sh, argc, argv);

	k_mutex_unlock(&mx2_sspi_lock);
	return rc;
}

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

#endif /* CONFIG_AW2_SSPI */

#endif
