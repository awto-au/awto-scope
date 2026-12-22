/* Unit identity: Hantek serial (UFM log record UFM_ID_SERIAL, awto-2000#253), MCU UID, AWG-present flag. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "a2k_board/unit_id.h"
#include "a2k_board/machxo2_sspi.h"
#include "a2k_board/ufm.h"
#include "a2k_board/fpga.h"

LOG_MODULE_REGISTER(unit_id, LOG_LEVEL_INF);

#define SSPI_NODE DT_NODELABEL(machxo2_sspi)
#define HAVE_SSPI DT_NODE_HAS_STATUS(SSPI_NODE, okay)

#define IDCODE_LCMXO2_1200 0x012ba043u


static char s_hantek[UNIT_ID_STR_LEN];
static char s_id[UNIT_ID_STR_LEN];
/* USB iSerial: fixed length, space padded, as the descriptor length is set before unit_id_init() */
char unit_id_usb_sn[UNIT_SERIAL_LEN + 1] = "                                ";
static char s_model[] = "2?82AUTO";   /* ? = AWG fitted or not not determined */
static uint8_t s_uid[UNIT_UID_LEN];
static int8_t s_awg = -1;
static bool s_serial_ok;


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

static void refresh_id(void)
{
	memset(s_id, 0, sizeof(s_id));
	if (s_serial_ok) {
		strcpy(s_id, s_hantek);
	} else {
		for (int i = 0; i < UNIT_UID_LEN; i++) {
			snprintf(&s_id[i * 2], 3, "%02X", s_uid[i]);
		}
	}
	memset(unit_id_usb_sn, ' ', UNIT_SERIAL_LEN);
	for (size_t i = 0; i < MIN(strlen(s_id), (size_t)UNIT_SERIAL_LEN); i++) {
		unit_id_usb_sn[i] = s_id[i];   /* no NUL: padded descriptor */
	}
}

void unit_id_init(void)
{
	hwinfo_get_device_id(s_uid, sizeof(s_uid));
#if HAVE_SSPI && defined(CONFIG_AW2_UFM)
	uint8_t rec[UNIT_SERIAL_LEN];
	size_t len = 0;

	if (ufm_store_load(UFM_ID_SERIAL, rec, sizeof(rec), &len) == 0 && len < sizeof(rec)) {
		rec[len] = 0;
		if (serial_ok(rec)) {
			snprintf(s_hantek, sizeof(s_hantek), "%s", (char *)rec);
			s_serial_ok = true;
		}
	}
#endif
	refresh_id();
#if defined(CONFIG_AW2_FPGA)
	if (fpga_has_awg_pd()) {
		uint8_t st;

		/* AWG stopped so the pad is not driven; stock waits 10 ms (fw_fpga_awg_enable caller) before the read */
		if (fpga_awg_set(0, true, 0) == 0) {
			k_msleep(10);
			if (fpga_read(FPGA_REG_STATUS, &st, 1) == 0) {
				s_awg = (st & FPGA_STATUS_AWG_PD) ? 1 : 0;
			}
		}
	}
#endif
	s_model[1] = s_awg < 0 ? '?' : s_awg ? 'D' : 'C';
	LOG_INF("unit id: serial %s, awg %d", s_serial_ok ? "ok" : "none", s_awg);
}

int unit_id_serial_set(const char *sn)
{
#if HAVE_SSPI && defined(CONFIG_AW2_UFM)
	size_t n = sn ? strlen(sn) : 0;

	if (n >= UNIT_SERIAL_LEN || !serial_ok((const uint8_t *)sn)) {
		return -EINVAL;
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	int rc = ufm_store_save(UFM_ID_SERIAL, (const uint8_t *)sn, n);

	ufm_arm_writes(was);
	if (!rc) {
		snprintf(s_hantek, sizeof(s_hantek), "%s", sn);
		s_serial_ok = true;
		refresh_id();   /* USB iSerial changes at the next enumeration */
	}
	return rc;
#else
	ARG_UNUSED(sn);
	return -ENOTSUP;
#endif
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
	uint8_t c[4] = { MX2_OP_TRACEID, 0, 0, 0 }, tr[8];

	k_mutex_lock(&mx2_sspi_lock, K_FOREVER);
	int bad = mx2_sspi_op32(MX2_OP_IDCODE, &id) || mx2_sspi_op32(MX2_OP_USERCODE, &uc) ||
		  mx2_sspi_xfer(c, 4, tr, 8);

	k_mutex_unlock(&mx2_sspi_lock);
	if (bad) {
		shell_error(sh, "fpga   sspi error");
		return -EIO;
	}
	shell_print(sh, "fpga    IDCODE %08x USERCODE %08x TraceID %02x%02x%02x%02x%02x%02x%02x%02x",
		    id, uc, tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7]);
#endif
	return 0;
}
SHELL_CMD_REGISTER(id, NULL, "unit identity: serial, UID, FPGA IDs, AWG", cmd_id);

static int cmd_serial(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "%s", s_serial_ok ? s_hantek : "(none)");
		return 0;
	}
	int rc = unit_id_serial_set(argv[1]);

	shell_print(sh, "serial set: %s (%d)", rc ? "FAIL" : "ok", rc);
	return rc;
}
SHELL_CMD_ARG_REGISTER(serial, NULL, "serial [<text>]: show, or store as UFM record", cmd_serial, 1, 1);
#endif

