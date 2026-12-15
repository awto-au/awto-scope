/* `ufm` shell: read/info/load read-only; save-test / compact-test / restore-stock need --yes. */
#include "ufm_priv.h"
#include "a2k/util/hexarg.h"

#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && defined(CONFIG_AW2_UFM) && defined(CONFIG_AW2_UFM_SHELL)

#include <zephyr/shell/shell.h>
#include <stdlib.h>

static uint8_t s_stock[UFM_STOCK_BYTES];

static void hexline(const struct shell *sh, const char *tag, unsigned int p, const uint8_t *d, size_t n)
{
	char hex[UFM_PAGE_BYTES * 2 + 1];

	for (size_t k = 0; k < n; k++) {
		snprintf(&hex[k * 2], 3, "%02x", d[k]);
	}
	shell_print(sh, "%s%04u: %s", tag, p, hex);
}

static bool yes(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[argc - 1], "--yes")) {
		return true;
	}
	shell_error(sh, "refused: this erases/programs the UFM; add --yes");
	return false;
}

static int cmd_read(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t p, n = 1;
	uint8_t pg[UFM_PAGE_BYTES];

	/* page = hex (0x optional), n = decimal */
	if (!a2k_parse_hex(argv[1], UFM_PAGES, &p) || (argc > 2 && !a2k_parse_num(argv[2], UFM_PAGES, &n))) {
		shell_error(sh, "ufm read: <page hex 0..%x> [n dec]", UFM_PAGES);
		return -EINVAL;
	}

	if (!n || p + n > UFM_PAGES) {
		shell_error(sh, "page %u + %u out of range (%d pages)", p, n, UFM_PAGES);
		return -EINVAL;
	}
	for (unsigned int i = 0; i < n; i++) {
		int rc = ufm_read(p + i, 1, pg);

		if (rc) {
			shell_error(sh, "ufm: read error %d at page %u", rc, p + i);
			return rc;
		}
		hexline(sh, "p", p + i, pg, UFM_PAGE_BYTES);
	}
	return 0;
}

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	struct ufm_stats st;
	int rc = ufm_store_init(&st);

	if (rc) {
		shell_error(sh, "ufm: scan error %d", rc);
		return rc;
	}
	shell_print(sh, "stock pages 0..47: %s, MCU backup: %s", st.stock_blank ? "BLANK" : "present",
		    st.backup_valid ? "valid" : "none/invalid");
	shell_print(sh, "region p%d..p%d, free from p%u (%u pages left), %u records, next seq %u",
		    UFM_AW2_FIRST, UFM_PAGES - 1, st.free_page, UFM_PAGES - st.free_page,
		    st.records, st.next_seq);
	for (int id = 1; id < UFM_ID_COUNT; id++) {
		if (ufm_idx[id].len) {
			shell_print(sh, "  id %d: seq %u page %u len %u", id, ufm_idx[id].seq,
				    ufm_idx[id].page, ufm_idx[id].len);
		}
	}
	return 0;
}

static int cmd_load(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t *b = s_stock;   /* shared scratch; keeps the shell stack small */
	size_t len;
	int rc = ufm_store_load(strtoul(argv[1], NULL, 0), b, UFM_MAX_BLOB, &len);

	if (rc) {
		shell_error(sh, "ufm: load error %d", rc);
		return rc;
	}
	for (size_t o = 0; o < len; o += UFM_PAGE_BYTES) {
		hexline(sh, "o", o, &b[o], MIN(len - o, (size_t)UFM_PAGE_BYTES));
	}
	return 0;
}

/* Test record: 32 B counter pattern, id UFM_ID_TEST. Appends only; no erase. */
static int cmd_save_test(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t w[32], r[32];
	size_t len;
	uint32_t t0;
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	for (int i = 0; i < 32; i++) {
		w[i] = (uint8_t)(i * 7 + k_cycle_get_32());
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	t0 = k_cycle_get_32();
	rc = ufm_store_save(UFM_ID_TEST, w, sizeof(w));
	t0 = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
	ufm_arm_writes(was);
	if (!rc) {
		rc = ufm_store_load(UFM_ID_TEST, r, sizeof(r), &len);
	}
	if (!rc && (len != sizeof(w) || memcmp(r, w, sizeof(w)))) {
		rc = -EIO;
	}
	shell_print(sh, "ufm save-test: %s (%d), %u us for save + verify", rc ? "FAIL" : "ok", rc, t0);
	return rc;
}

/* Erases the whole UFM including the stock image, then restores it from RAM. */
static int cmd_compact_test(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t w[32];
	struct ufm_blob live = { .id = UFM_ID_TEST, .data = w, .len = sizeof(w) };
	size_t len;
	uint32_t t0;
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	rc = ufm_store_load(UFM_ID_TEST, w, sizeof(w), &len);
	if (rc || len != sizeof(w)) {
		shell_error(sh, "ufm: run save-test first (load %d)", rc);
		return rc ? rc : -EINVAL;
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	t0 = k_cycle_get_32();
	rc = ufm_store_compact(&live, 1, s_stock);
	t0 = k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
	ufm_arm_writes(was);
	shell_print(sh, "ufm compact-test: %s (%d), erase %u us, %u us total", rc ? "FAIL" : "ok", rc,
		    ufm_last_erase_us(), t0);
	return rc;
}

static int cmd_restore_stock(const struct shell *sh, size_t argc, char **argv)
{
	int rc;

	if (!yes(sh, argc, argv)) {
		return -EPERM;
	}
	bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	rc = ufm_restore_stock(s_stock);
	ufm_arm_writes(was);
	shell_print(sh, "ufm restore-stock: %s (%d)", rc ? "FAIL" : "ok", rc);
	return rc;
}

uint8_t *ufm_shell_scratch(void)
{
	return s_stock;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_ufm,
	SHELL_CMD_ARG(read, NULL, "read <page hex> [n dec]: hex pages (read-only)", cmd_read, 2, 1),
	SHELL_CMD(info, NULL, "scan the aw2 region (read-only)", cmd_info),
	SHELL_CMD_ARG(load, NULL, "load <id>: latest blob (read-only)", cmd_load, 2, 0),
	SHELL_CMD_ARG(save-test, NULL, "save-test --yes: append a 32 B record (programs UFM)",
		      cmd_save_test, 2, 0),
	SHELL_CMD_ARG(compact-test, NULL, "compact-test --yes: ERASE whole UFM, restore stock + test",
		      cmd_compact_test, 2, 0),
	SHELL_CMD_ARG(restore-stock, NULL,
		      "restore-stock --yes: MCU backup -> blank UFM stock pages (programs UFM)",
		      cmd_restore_stock, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(ufm, &sub_ufm, "MachXO2 UFM storage (aw2 region p64..)", NULL);

#endif
